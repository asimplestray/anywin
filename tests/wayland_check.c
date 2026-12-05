/* Wayland backend harness: drives the public plat_* API against whatever compositor WAYLAND_DISPLAY
 * names.  tests/wayland.sh starts tests/mock_wayland.c (a scripted compositor) and feeds this program
 * input events, then checks what the backend reported.
 *
 * Prints machine-readable lines:
 *   BACKEND <name>            which backend plat.c chose
 *   SCREEN <w> <h>            plat_screen_size
 *   READY <win>               first expose: the window is up and painted
 *   EV ...                    one line per interesting event
 *   COUNTS ...                event tallies
 *   CLIP_OWN [..]             clipboard round trip through our own selection
 *   POS <x> <y>               plat_window_get_pos
 *   CURSOR <x> <y>            plat_cursor_pos
 *   RESULT PASS|FAIL
 *
 * It deliberately does not decide PASS on its own: the shell test owns the expectations, because the
 * exact key codes and cursor shapes depend on the compositor it runs against.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gui.h"

int aw_debug;
void aw_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* start.c owns itrace; the harness links tests/itrace_stub.c for it, so traces stay off here */

#define W 300
#define H 200
/* The first paint uses a surface deliberately larger than the window, so clipping is exercised. */
#define SW 1000
#define SH 400
#define PAINT_STRIDE 4096
static uint32_t px[PAINT_STRIDE * 480];
static int win_w = W, win_h = H;

/* One painting routine for every frame, in *window* coordinates: the test recomputes this exact
 * formula to check that the pixels the compositor received are the ones that were drawn. */
static void paint_into(aw_surface *s, int w, int h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > PAINT_STRIDE) w = PAINT_STRIDE;
    if (h > 480) h = 480;
    for (int y = 0; y < h; y++) {
        uint32_t *row = px + (size_t)y * PAINT_STRIDE;
        for (int x = 0; x < w; x++) row[x] = ((uint32_t)(x & 0xff) << 16) | ((uint32_t)(y & 0xff) << 8) | 0x80;
    }
    /* a green square at (10,10)-(30,30) and a red one at (110,110)-(130,130) */
    for (int y = 10; y < 30 && y < h; y++)
        for (int x = 10; x < 30 && x < w; x++) px[(size_t)y * PAINT_STRIDE + x] = 0x0000ff00;
    for (int y = 110; y < 130 && y < h; y++)
        for (int x = 110; x < 130 && x < w; x++) px[(size_t)y * PAINT_STRIDE + x] = 0x00ff0000;
    s->px = px;
    s->w = w;
    s->h = h;
    s->stride = PAINT_STRIDE;
}

/* The first frame: a 1000x400 surface handed to a 300x200 window, which must be clipped. */
static void paint(aw_surface *s) {
    paint_into(s, SW, SH);
}

static const char *evname(int t) {
    switch (t) {
    case PEV_EXPOSE: return "EXPOSE";
    case PEV_CONFIGURE: return "CONFIGURE";
    case PEV_CLOSE: return "CLOSE";
    case PEV_KEYDOWN: return "KEYDOWN";
    case PEV_KEYUP: return "KEYUP";
    case PEV_BUTTONDOWN: return "BUTTONDOWN";
    case PEV_BUTTONUP: return "BUTTONUP";
    case PEV_MOTION: return "MOTION";
    case PEV_WHEEL: return "WHEEL";
    case PEV_ENTER: return "ENTER";
    case PEV_LEAVE: return "LEAVE";
    case PEV_FOCUSIN: return "FOCUSIN";
    case PEV_FOCUSOUT: return "FOCUSOUT";
    default: return "?";
    }
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    int run_ms = argc > 1 ? atoi(argv[1]) : 8000; /* how long to keep reading events */
    if (!plat_init()) {
        printf("BACKEND %s\n", plat_backend_name());
        printf("RESULT FAIL no display\n");
        return 1;
    }
    printf("BACKEND %s\n", plat_backend_name());
    fflush(stdout);

    int sw = 0, sh = 0;
    plat_screen_size(&sw, &sh);
    printf("SCREEN %d %d\n", sw, sh);

    uint32_t win = plat_window_create(60, 60, W, H, PLAT_WIN_NORMAL, 0);
    if (!win) {
        printf("RESULT FAIL no window\n");
        return 1;
    }
    plat_window_set_title(win, "anywin wayland test");
    plat_window_set_resizable(win, 1);
    plat_window_show(win, 1);
    aw_surface s;
    paint(&s);
    plat_flush();
    /* Switch to the hand cursor early, while the window is definitely alive: the compositor records
     * the named shape it receives, which proves plat_set_cursor reaches the protocol rather than being
     * a no-op.  Doing it last would race the client's teardown against the test's query. */
    plat_set_cursor(win, 32649 /* IDC_HAND */);
    plat_flush();
    fflush(stdout);

    int exposed = 0, keys = 0, buttons = 0, motions = 0, wheels = 0, configs = 0, enters = 0;
    int repeats = 0;
    int announced = 0, quit = 0;
    int64_t deadline = now_ms() + run_ms;
    aw_plat_event ev;
    while (!quit && now_ms() < deadline) {
        if (!plat_poll(&ev, 100)) continue;
        switch (ev.type) {
        case PEV_EXPOSE:
            printf("EV EXPOSE x=%d y=%d w=%d h=%d\n", ev.x, ev.y, ev.w, ev.h);
            /* First the whole window (startup), then a small partial repaint: user32 only ever passes
             * the dirty rectangle, and a backend that copies just that rectangle leaves the rest of a
             * freshly attached Wayland buffer black. */
            {
                /* Always a partial repaint, exactly like user32 (aw_flush_all passes &surf->dirty).
                 * The very first one goes into a freshly allocated buffer, so a backend that copies
                 * only the dirty rectangle leaves the rest of the window black. */
                RECT part = {20, 20, 60, 50};
                paint_into(&s, win_w, win_h);
                plat_put(win, &s, &part);
            }
            plat_flush();
            if (!announced) {
                printf("READY %u\n", win);
                fflush(stdout);
                announced = 1;
            }
            exposed = 1;
            break;
        case PEV_CONFIGURE:
            printf("EV CONFIGURE x=%d y=%d w=%d h=%d\n", ev.x, ev.y, ev.w, ev.h);
            configs++;
            /* user32 reallocates its back buffer on WM_SIZE and then paints only the area in its
             * update region, not the whole window.  Reproduce exactly that: a *partial* repaint into
             * a buffer that has just been allocated for the new size.  A backend that copies only the
             * dirty rectangle leaves the rest of the fresh buffer zeroed -- a black window. */
            win_w = ev.w > 0 ? ev.w : win_w;
            win_h = ev.h > 0 ? ev.h : win_h;
            {
                RECT part = {20, 20, 60, 50};
                paint_into(&s, win_w, win_h);
                plat_put(win, &s, &part);
            }
            plat_flush();
            break;
        case PEV_KEYDOWN:
        case PEV_KEYUP:
            printf("EV %s vk=0x%x scan=0x%x text=[%s] mods=0x%x repeat=%d\n", evname(ev.type), ev.vk,
                   ev.scancode, ev.text, ev.mods, ev.is_repeat);
            if (ev.type == PEV_KEYDOWN) {
                keys++;
                if (ev.is_repeat) repeats++;
            }
            break;
        case PEV_BUTTONDOWN:
        case PEV_BUTTONUP:
            printf("EV %s button=%d win=%u x=%d y=%d root=%d,%d\n", evname(ev.type), ev.button, ev.win, ev.x,
                   ev.y, ev.root_x, ev.root_y);
            if (ev.type == PEV_BUTTONDOWN) buttons++;
            break;
        case PEV_MOTION:
            motions++;
            break;
        case PEV_WHEEL:
            printf("EV WHEEL delta=%d horizontal=%d\n", ev.wheel_delta, ev.wheel_horizontal);
            wheels++;
            break;
        case PEV_ENTER:
            enters++;
            break;
        case PEV_CLOSE:
            printf("EV CLOSE\n");
            fflush(stdout);
            quit = 1;
            break;
        case PEV_FOCUSIN:
        case PEV_FOCUSOUT:
            printf("EV %s\n", evname(ev.type));
            break;
        default:
            break;
        }
        fflush(stdout);
    }

    printf("COUNTS exposed=%d configs=%d enters=%d keys=%d buttons=%d motions=%d wheels=%d repeats=%d\n",
           exposed, configs, enters, keys, buttons, motions, wheels, repeats);

    /* clipboard: set our own text and read it back through the backend */
    plat_clipboard_set("anywin wayland clip \xc3\xa9");
    char *got = plat_clipboard_get();
    printf("CLIP_OWN [%s]\n", got ? got : "");
    free(got);

    /* Repaint a few times: the compositor releases the previous buffer on each attach, so this makes
     * the client recycle its buffers (and would catch it destroying a buffer still in use). */
    for (int i = 0; i < 6; i++) {
        paint_into(&s, win_w, win_h);
        plat_put(win, &s, NULL);
        plat_flush();
        for (int k = 0; k < 5; k++) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
    }

    int cx = 0, cy = 0;
    plat_cursor_pos(&cx, &cy);
    printf("CURSOR %d %d\n", cx, cy);
    plat_window_get_pos(win, &cx, &cy);
    printf("POS %d %d\n", cx, cy);

    /* plat_window_set_frame(win, decorated, fullscreen): a program that goes fullscreen must actually
     * tell the compositor.  xdg_toplevel has set_fullscreen/unset_fullscreen and the mock records which
     * one arrived, so this checks the request reached the wire (user32 calls it for fullscreen
     * windows and for the frameless-window path). */
    {
        uint32_t fw = plat_window_create(30, 30, 300, 200, PLAT_WIN_NORMAL, 0);
        aw_plat_event drain;
        if (fw) {
            plat_window_show(fw, 1);
            paint_into(&s, 300, 200);
            plat_put(fw, &s, NULL);
            plat_flush();
            for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
            plat_window_set_frame(fw, 0, 1);
            plat_flush();
            printf("FRAME_SET\n");
            fflush(stdout);
            /* give the test time to ask the compositor what it received, then go back */
            int64_t fend = now_ms() + 800;
            while (now_ms() < fend) plat_poll(&drain, 20);
            plat_window_set_frame(fw, 1, 0);
            plat_flush();
            printf("FRAME_CLEARED\n");
            fflush(stdout);
            fend = now_ms() + 400;
            while (now_ms() < fend) plat_poll(&drain, 20);
            plat_window_destroy(fw);
            plat_flush();
        } else {
            printf("FRAME none\n");
        }
    }

    /* A popup (menu / drop list) must work.  Before the popup listener existed, libwayland aborted the
     * whole connection with "implementation of resource ... is NULL" as soon as the compositor sent the
     * first popup event, so this would die here instead of printing POPUP_ALIVE. */
    {
        uint32_t parent = plat_window_create(70, 70, 200, 150, PLAT_WIN_NORMAL, 0);
        plat_window_set_title(parent, "anywin popup parent");
        plat_window_show(parent, 1);
        paint_into(&s, 200, 150);
        plat_put(parent, &s, NULL);
        plat_flush();
        aw_plat_event drain;
        for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
        uint32_t pop = plat_window_create(20, 30, 160, 120, PLAT_WIN_POPUP, parent);
        if (pop) {
            printf("POPUP %u parent=%u\n", pop, parent);
            fflush(stdout);
            plat_window_show(pop, 1);
            paint_into(&s, 160, 120);
            plat_put(pop, &s, NULL);
            plat_flush();
            /* the popup exists now; tell the test so it can dismiss it */
            printf("POPUP_READY\n");
            fflush(stdout);
            /* keep pumping: this is where the missing listener used to kill the connection.  Wait on
             * a wall-clock deadline so the test's popup_done always finds the popup alive. */
            int closed = 0;
            int64_t pop_end = now_ms() + 2500;
            while (now_ms() < pop_end) {
                if (plat_poll(&drain, 50) && drain.type == PEV_CLOSE && drain.win == pop) {
                    closed = 1;
                    break;
                }
            }
            printf("POPUP_ALIVE closed=%d\n", closed);
            plat_window_destroy(pop);
            plat_flush();
        } else {
            printf("POPUP none\n");
        }
        plat_window_destroy(parent);
        plat_flush();
    }

    /* Window ids must never be recycled: user32 stores one in aw_win.xwin and finds windows by it, so a
     * reused number makes two different windows indistinguishable.  Create/destroy a few and compare. */
    uint32_t seen[8];
    int nseen = 0, dup = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t id = plat_window_create(i, i, 40, 30, PLAT_WIN_NORMAL, 0);
        if (!id) break;
        for (int k = 0; k < nseen; k++)
            if (seen[k] == id) dup = 1;
        seen[nseen++] = id;
        plat_window_destroy(id);
        plat_flush();
    }
    printf("IDS unique=%d n=%d\n", dup ? 0 : 1, nseen);
    fflush(stdout);

    /* A hide followed by a show must repeat the xdg-shell handshake: unmap resets the surface to
     * "not configured", and attaching a buffer before the new configure is a protocol error on a strict
     * compositor.  The mock counts handshake rounds per surface, so REPAINT_READY here plus a handshake
     * count of two in the shell test is what proves the backend did it. */
    {
        uint32_t hw = plat_window_create(90, 90, 180, 140, PLAT_WIN_NORMAL, 0);
        aw_plat_event drain;
        if (hw) {
            plat_window_set_title(hw, "anywin hide/show");
            plat_window_show(hw, 1);
            paint_into(&s, 180, 140);
            plat_put(hw, &s, NULL);
            plat_flush();
            for (int k = 0; k < 15; k++) plat_poll(&drain, 20);
            plat_window_show(hw, 0); /* hide: attach NULL, the surface is unmapped */
            plat_flush();
            for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
            plat_window_show(hw, 1); /* show again: needs a fresh configure first */
            plat_flush();
            printf("REMAP_READY\n");
            fflush(stdout);
            int64_t rend = now_ms() + 1200;
            while (now_ms() < rend) plat_poll(&drain, 20);
            paint_into(&s, 180, 140);
            plat_put(hw, &s, NULL);
            plat_flush();
            rend = now_ms() + 400;
            while (now_ms() < rend) plat_poll(&drain, 20);
            plat_window_destroy(hw);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
        } else {
            printf("REMAP none\n");
        }
    }

    /* A dialog whose owner is gone must not be parented to an unrelated window: the parent is freed
     * when it is destroyed, so a stale pointer is read the next time the dialog position is asked for.
     * CWIN_ORPHAN asks for one with an id that never existed, then destroys the only window there is
     * and queries the dialog again.  Under AddressSanitizer (tests/wayland_asan.sh) a dangling parent
     * is a use-after-free here. */
    {
        printf("ORPHAN_DIALOG_READY\n");
        fflush(stdout);
        uint32_t only = plat_window_create(10, 10, 120, 100, PLAT_WIN_NORMAL, 0);
        aw_plat_event drain;
        if (only) {
            plat_window_show(only, 1);
            paint_into(&s, 120, 100);
            plat_put(only, &s, NULL);
            plat_flush();
            for (int k = 0; k < 8; k++) plat_poll(&drain, 20);
        }
        uint32_t dlg = plat_window_create(20, 20, 100, 80, PLAT_WIN_DIALOG, 0xdeadbeef);
        printf("DIALOG %u\n", dlg);
        if (dlg) {
            plat_window_show(dlg, 1);
            paint_into(&s, 100, 80);
            plat_put(dlg, &s, NULL);
            plat_flush();
            for (int k = 0; k < 8; k++) plat_poll(&drain, 20);
        }
        plat_window_destroy(only);
        plat_flush();
        for (int k = 0; k < 8; k++) plat_poll(&drain, 20);
        /* reading the dialog's position walks its parent chain */
        int dx = -1, dy = -1;
        plat_window_get_pos(dlg, &dx, &dy);
        printf("DIALOG_POS %d %d\n", dx, dy);
        fflush(stdout);
        if (dlg) {
            plat_window_destroy(dlg);
            plat_flush();
        }
        for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
    }

    /* Clipboard: two copies in a row.  A wl_data_source may be submitted to set_selection exactly once
     * ("Attempting to reuse a previously-used source may send a used_source error"), so the second copy
     * must use a *new* source.  The mock counts the sources the client created and fails the connection
     * if one is reused, so CLIP_TWICE reaching this line already proves it; SOURCES in the shell test
     * reports the count. */
    {
        plat_clipboard_set("first copy");
        plat_flush();
        for (int k = 0; k < 5; k++) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
        plat_clipboard_set("second copy");
        plat_flush();
        for (int k = 0; k < 5; k++) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
        char *tw = plat_clipboard_get();
        printf("CLIP_TWICE [%s]\n", tw ? tw : "");
        free(tw);
        fflush(stdout);
        /* Let the shell test ask the compositor how many sources we created, while we are alive. */
        int64_t cend = now_ms() + 700;
        while (now_ms() < cend) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
        /* Somebody else takes the clipboard.  A compositor cancels our source, and from then on a get
         * must report what the compositor announces (the other client's text) instead of the text we
         * used to own.  The shell test sends the foreign selection when it sees CLIP_FOREIGN_READY. */
        printf("CLIP_FOREIGN_READY\n");
        fflush(stdout);
        cend = now_ms() + 2000;
        while (now_ms() < cend) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
        char *fg = plat_clipboard_get();
        printf("CLIP_FOREIGN [%s]\n", fg ? fg : "");
        free(fg);
        fflush(stdout);
        cend = now_ms() + 300;
        while (now_ms() < cend) {
            aw_plat_event drain;
            plat_poll(&drain, 20);
        }
    }

    /* Moving a popup means a new xdg_popup on a new surface, and the old pixels are copied into the
     * new buffer afterwards.  When the popup is moved *and* resized, the size match fails and the old
     * front slot becomes a candidate for reuse -- which munmaps the memory the copy reads from.  The
     * harness moves and resizes a popup twice and paints it; a use-after-free here is caught by
     * tests/wayland_asan.sh, and the shell test checks the popup stays alive. */
    {
        uint32_t parent = plat_window_create(50, 50, 220, 160, PLAT_WIN_NORMAL, 0);
        aw_plat_event drain;
        if (parent) {
            plat_window_show(parent, 1);
            paint_into(&s, 220, 160);
            plat_put(parent, &s, NULL);
            plat_flush();
            for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
            uint32_t pop = plat_window_create(10, 10, 180, 120, PLAT_WIN_POPUP, parent);
            if (pop) {
                plat_window_show(pop, 1);
                paint_into(&s, 180, 120);
                plat_put(pop, &s, NULL);
                plat_flush();
                for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
                /* move and resize together, which is what edge flipping does to a menu */
                plat_window_move(pop, 30, 40, 160, 100);
                plat_flush();
                for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
                paint_into(&s, 160, 100);
                plat_put(pop, &s, NULL);
                plat_flush();
                for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
                /* and again, growing */
                plat_window_move(pop, 5, 5, 200, 140);
                plat_flush();
                for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
                printf("POPUP_MOVED\n");
                fflush(stdout);
                int64_t mend = now_ms() + 500;
                while (now_ms() < mend) plat_poll(&drain, 20);
                plat_window_destroy(pop);
                plat_flush();
                for (int k = 0; k < 8; k++) plat_poll(&drain, 20);
            } else {
                printf("POPUP_MOVED none\n");
            }
            plat_window_destroy(parent);
            plat_flush();
            for (int k = 0; k < 8; k++) plat_poll(&drain, 20);
        }
    }

    /* ClipCursor becomes confine_pointer on Wayland.  Three things are checked here, each of which a
     * plausible implementation gets wrong:
     *  - the request is confine_pointer, not lock_pointer (a lock stops wl_pointer.motion and there is
     *    no wp_relative_pointer in this backend, so a locked pointer cannot be read at all);
     *  - it names the window's own surface and the seat's pointer, so it confines the window the
     *    caller asked for;
     *  - asking for a *different* window while one is confined moves the confinement, instead of
     *    reporting success for something attached to the other window;
     *  - a oneshot confinement the compositor drops is destroyed, not kept as a defunct proxy.
     * The mock records each of these; the shell test reads them back through "constraint". */
    {
        uint32_t cw1 = plat_window_create(30, 30, 160, 120, PLAT_WIN_NORMAL, 0);
        aw_plat_event drain;
        if (cw1) {
            plat_window_show(cw1, 1);
            paint_into(&s, 160, 120);
            plat_put(cw1, &s, NULL);
            plat_flush();
            for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
            int ok = plat_confine_pointer(cw1, 1);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
            printf("CONFINE %d\n", ok);
            fflush(stdout);
            /* let the shell read the compositor's records while the object is still around */
            int64_t cend = now_ms() + 800;
            while (now_ms() < cend) plat_poll(&drain, 20);

            /* now ask for a second window: the confinement must move to it */
            uint32_t cw2 = plat_window_create(200, 30, 160, 120, PLAT_WIN_NORMAL, 0);
            if (cw2) {
                plat_window_show(cw2, 1);
                paint_into(&s, 160, 120);
                plat_put(cw2, &s, NULL);
                plat_flush();
                for (int k = 0; k < 10; k++) plat_poll(&drain, 20);
                int ok2 = plat_confine_pointer(cw2, 1);
                plat_flush();
                for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
                printf("CONFINE_MOVED %d\n", ok2);
                fflush(stdout);
                cend = now_ms() + 700;
                while (now_ms() < cend) plat_poll(&drain, 20);
                plat_window_destroy(cw2);
                plat_flush();
                for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
            }
            /* the compositor drops the confinement; the backend must destroy the defunct oneshot
             * object and report the next request as a fresh one */
            printf("CONFINE_DROP_READY\n");
            fflush(stdout);
            cend = now_ms() + 1200;
            while (now_ms() < cend) plat_poll(&drain, 20);
            int ok3 = plat_confine_pointer(cw1, 1);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
            printf("CONFINE_AGAIN %d\n", ok3);
            fflush(stdout);
            cend = now_ms() + 700;
            while (now_ms() < cend) plat_poll(&drain, 20);
            /* and off */
            plat_confine_pointer(cw1, 0);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
            plat_window_destroy(cw1);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&drain, 20);
        } else {
            printf("CONFINE none\n");
        }
    }

    /* A receiver that stops reading must not wedge the program.  wl_data_source.send runs inside display
     * dispatch, so a blocking write to a peer that never drains its pipe fills the pipe and blocks for
     * ever: no input, no repaint, no way out.  The text here is much larger than a pipe buffer, and the
     * compositor asks for it without reading.  The backend must give up on the transfer (and close the
     * fd) instead of waiting, so the marker below is printed on time and the window still works. */
    {
        /* Larger than any pipe can hold: the kernel caps a pipe buffer at 1 MB, so a blocking write
         * cannot finish and has to wait for a reader that never reads. */
        size_t big = 4u << 20;
        char *buf = malloc(big + 1);
        aw_plat_event dev;
        if (buf) {
            memset(buf, 'x', big);
            buf[big] = 0;
            plat_clipboard_set(buf);
            plat_flush();
            for (int k = 0; k < 8; k++) plat_poll(&dev, 20);
            printf("PASTE_READY\n");
            fflush(stdout);
            /* The shell asks for the selection now and does not read the pipe it was given.  The
             * compositor sends one more event right after the send request; a client that blocks in
             * the write never reaches it, while one that abandons the transfer does.  Waiting for that
             * event is the check, and it needs no timing assumption: the socket is read in order. */
            int64_t pend = now_ms() + 8000;
            int unblocked = 0;
            while (now_ms() < pend) {
                if (plat_poll(&dev, 20) && (dev.type == PEV_ENTER || dev.type == PEV_MOTION)) {
                    unblocked = 1;
                    break;
                }
            }
            printf("PASTE_UNBLOCKED %d\n", unblocked);
            fflush(stdout);
            /* still alive and still able to paint: the send gave up instead of blocking */
            paint_into(&s, 200, 150);
            plat_put(win, &s, NULL);
            plat_flush();
            for (int k = 0; k < 5; k++) plat_poll(&dev, 20);
            printf("PASTE_SURVIVED\n");
            fflush(stdout);
            free(buf);
        } else {
            printf("PASTE none\n");
        }
    }

    plat_window_destroy(win);
    plat_flush();
    printf("RESULT DONE\n");
    return 0;
}
