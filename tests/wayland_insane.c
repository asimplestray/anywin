/* Wayland backend harness: the requests user32 can legitimately send with odd arguments.
 *
 * A GUI stack passes user input straight through, so the backend sees zero sizes, negative and absurd
 * coordinates, a popup without an owner, a surface bigger than its window, repeated destroys, and
 * operations on an id that is already gone.  None of these may crash the client or, worse, make
 * libwayland abort the connection: that would take down the whole program for a stray call, whereas
 * the X11 backend simply ignores a request for a window it does not know.
 *
 * Prints one line per case and INSANE_OK at the end; the shell test checks both the exit status and
 * that no connection error was printed.  Nothing here is application specific.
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

static uint32_t px[64 * 64];
static uint32_t big[800 * 600];

static void drain(int n) {
    aw_plat_event e;
    for (int i = 0; i < n; i++) plat_poll(&e, 10);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!plat_init()) {
        printf("BACKEND %s\nINSANE_FAIL no display\n", plat_backend_name());
        return 1;
    }
    aw_surface s = {0};
    s.px = px;
    s.w = 32;
    s.h = 32;
    s.stride = 32;
    for (int i = 0; i < 32 * 32; i++) px[i] = 0x00808080;

    /* A zero-sized window: a program that creates its window before computing its size does this. */
    uint32_t z = plat_window_create(0, 0, 0, 0, PLAT_WIN_NORMAL, 0);
    printf("ZERO %u\n", z);
    if (z) {
        plat_window_show(z, 1);
        plat_put(z, &s, NULL);
        plat_flush();
        drain(5);
        plat_window_destroy(z);
        plat_flush();
    }

    /* A popup with no owner: the backend has nothing to anchor it to, so it must refuse rather than
     * create an xdg_popup with a NULL parent (a protocol error). */
    uint32_t orphan = plat_window_create(0, 0, 100, 80, PLAT_WIN_POPUP, 0);
    printf("ORPHAN_POPUP %u\n", orphan);
    if (orphan) {
        plat_window_show(orphan, 1);
        plat_put(orphan, &s, NULL);
        plat_flush();
        drain(10);
        plat_window_destroy(orphan);
        plat_flush();
    }

    /* Negative and huge coordinates: a monitor to the left of the primary one is negative. */
    uint32_t n1 = plat_window_create(-5000, -9000, 400, 300, PLAT_WIN_NORMAL, 0);
    plat_window_show(n1, 1);
    plat_put(n1, &s, NULL);
    plat_flush();
    drain(5);
    plat_window_move(n1, 999999, -999999, 400, 300);
    plat_flush();
    drain(5);

    /* Destroy while shown, repeatedly, and create again immediately: menus and tooltips do this. */
    for (int i = 0; i < 20; i++) {
        uint32_t w = plat_window_create(i, i, 64, 64, PLAT_WIN_NORMAL, 0);
        plat_window_show(w, 1);
        plat_put(w, &s, NULL);
        plat_flush();
        plat_window_destroy(w);
        plat_flush();
    }
    drain(20);

    /* Titles: NULL, empty, and non-ASCII (the title is UTF-8 and must reach the compositor as such). */
    plat_window_set_title(n1, NULL);
    plat_window_set_title(n1, "");
    plat_window_set_title(n1, "\xc3\xa9\xe4\xbd\xa0\xf0\x9f\x98\x80");

    /* Clipboard with nothing to offer, then an empty selection. */
    plat_clipboard_set(NULL);
    char *cg = plat_clipboard_get();
    printf("CLIP_NULL [%s]\n", cg ? cg : "");
    free(cg);
    plat_clipboard_set("");
    cg = plat_clipboard_get();
    printf("CLIP_EMPTY [%s]\n", cg ? cg : "");
    free(cg);

    /* A surface larger than the window: user32 can hand a bigger back buffer during a resize. */
    for (int i = 0; i < 800 * 600; i++) big[i] = 0x00123456;
    aw_surface bs = {0};
    bs.px = big;
    bs.w = 800;
    bs.h = 600;
    bs.stride = 800;
    plat_put(n1, &bs, NULL);
    plat_flush();
    drain(5);

    /* Cursors a program can name: hide it (PLAT_CURSOR_HIDDEN) and an id nothing maps to. */
    plat_set_cursor(n1, PLAT_CURSOR_HIDDEN);
    plat_set_cursor(n1, -1);
    plat_set_cursor(n1, 999999);
    plat_set_cursor(n1, 0);
    plat_flush();
    drain(5);

    /* The same window destroyed twice, and id 0. */
    plat_window_destroy(n1);
    plat_window_destroy(n1);
    plat_window_destroy(0);
    plat_flush();
    drain(5);

    /* Every window call on an id that is already gone. */
    plat_window_show(n1, 1);
    plat_window_move(n1, 0, 0, 10, 10);
    plat_window_set_title(n1, "x");
    plat_window_activate(n1);
    plat_window_minimize(n1);
    plat_window_maximize(n1, 1);
    int gx = -1, gy = -1;
    plat_window_get_pos(n1, &gx, &gy);
    printf("DEAD_POS %d %d\n", gx, gy);
    plat_flush();
    drain(5);

    /* Many windows at once, then all gone. */
    uint32_t ws[200];
    int nw = 0;
    for (int i = 0; i < 200; i++) {
        uint32_t w = plat_window_create(i % 50, i % 40, 50, 40, PLAT_WIN_NORMAL, 0);
        if (!w) break;
        ws[nw++] = w;
    }
    printf("MANY %d\n", nw);
    for (int i = 0; i < nw; i++) plat_window_destroy(ws[i]);
    plat_flush();
    drain(30);

    /* still talking to the compositor?  A protocol error would have killed the connection already */
    printf("INSANE_OK\n");
    return 0;
}
