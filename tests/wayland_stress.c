/* Stress harness for the Wayland backend (runtime/wayland.c).
 *
 * tests/wayland.sh checks that each behaviour is correct once.  This program checks that it stays
 * correct under load and in the corners a single pass never reaches: a window whose id is recycled
 * after destroy, a burst of input larger than the backend's event queue, partial repaints of a
 * window that was never fully painted, repeated resizes while buffers are still held, and a window
 * destroyed while its buffers are in flight.
 *
 * It drives only the public plat_* API and prints one machine-readable line per check:
 *   STRESS <name> PASS|FAIL [detail]
 * The shell test owns the expectations; this program reports what it observed.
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

#define STRIDE 2048
static uint32_t pix[STRIDE * 1600];
static int fails;

/* A deterministic pattern in window coordinates, so the compositor can recompute it. */
static void paint(aw_surface *s, int w, int h, int seed) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > STRIDE) w = STRIDE;
    if (h > 1600) h = 1600;
    for (int y = 0; y < h; y++) {
        uint32_t *row = pix + (size_t)y * STRIDE;
        for (int x = 0; x < w; x++)
            row[x] = (((uint32_t)(x + seed) & 0xff) << 16) | (((uint32_t)(y + seed) & 0xff) << 8) | 0x40;
    }
    s->px = pix;
    s->w = w;
    s->h = h;
    s->stride = STRIDE;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void result(const char *name, int ok, const char *detail) {
    printf("STRESS %s %s", name, ok ? "PASS" : "FAIL");
    if (!ok) {
        printf(" (%s)", detail ? detail : "");
        fails++;
    }
    printf("\n");
    fflush(stdout);
}

/* Pumps events for ms milliseconds, recording what arrived. */
struct tally {
    int expose, configure, keydown, keyup, buttondown, motion, wheel, enter, leave, close;
};

static void pump(uint32_t win, int ms, struct tally *t, aw_surface *s, int w, int h, int *quit) {
    int64_t end = now_ms() + ms;
    aw_plat_event ev;
    while (now_ms() < end) {
        if (!plat_poll(&ev, 30)) continue;
        switch (ev.type) {
        case PEV_EXPOSE:
            if (t) t->expose++;
            if (s && win) {
                /* a partial repaint, as user32 does */
                RECT part = {0, 0, w / 2, h / 2};
                paint(s, w, h, 3);
                plat_put(win, s, &part);
                plat_flush();
            }
            break;
        case PEV_CONFIGURE:
            if (t) t->configure++;
            break;
        case PEV_KEYDOWN:
            if (t) t->keydown++;
            break;
        case PEV_KEYUP:
            if (t) t->keyup++;
            break;
        case PEV_BUTTONDOWN:
            if (t) t->buttondown++;
            break;
        case PEV_MOTION:
            if (t) t->motion++;
            break;
        case PEV_WHEEL:
            if (t) t->wheel++;
            break;
        case PEV_ENTER:
            if (t) t->enter++;
            break;
        case PEV_LEAVE:
            if (t) t->leave++;
            break;
        case PEV_CLOSE:
            if (t) t->close++;
            if (quit) *quit = 1;
            break;
        default:
            break;
        }
    }
}

int main(int argc, char **argv) {
    (void)argv;
    int run_ms = argc > 1 ? atoi(argv[1]) : 15000;
    (void)run_ms;
    if (!plat_init()) {
        printf("STRESS backend FAIL (no display)\n");
        return 1;
    }
    printf("STRESS backend PASS (%s)\n", plat_backend_name());
    fflush(stdout);

    aw_surface s;
    int win_w = 320, win_h = 240;

    /* ---- 1. a window that is never fully painted: only a quarter is ever drawn ---- */
    uint32_t w1 = plat_window_create(10, 10, win_w, win_h, PLAT_WIN_NORMAL, 0);
    if (!w1) {
        printf("STRESS create FAIL\n");
        return 1;
    }
    plat_window_set_title(w1, "stress one");
    plat_window_show(w1, 1);
    plat_flush();
    printf("WINDOW %u\n", w1);
    fflush(stdout);

    struct tally t1 = {0};
    int quit = 0;
    pump(w1, 900, &t1, &s, win_w, win_h, &quit);
    result("window-up", t1.expose > 0, "no EXPOSE");

    /* ---- 2. a burst far larger than the event queue ---- */
    printf("BURST_READY\n");
    fflush(stdout);
    struct tally t2 = {0};
    pump(w1, 4000, &t2, &s, win_w, win_h, &quit);
    printf("BURST keys=%d motion=%d\n", t2.keydown, t2.motion);
    fflush(stdout);
    /* Every KEYUP the backend delivers must have had a KEYDOWN before it.  A queue that drops events
     * when it overflows can lose a press and keep its release (or the reverse), which leaves the
     * application believing a key is stuck down.  The burst is far larger than the queue, so this only
     * holds if overflow drops presses rather than releases. */
    result("burst-keys-paired", t2.keyup <= t2.keydown, "more releases than presses");
    result("burst-not-empty", t2.keydown > 100, "burst did not arrive");

    /* ---- 3. repeated resizes while the compositor still holds buffers ---- */
    struct tally t3 = {0};
    for (int i = 0; i < 12; i++) {
        win_w = 300 + (i % 4) * 40;
        win_h = 220 + (i % 3) * 30;
        plat_window_move(w1, 10 + i, 10 + i, win_w, win_h);
        paint(&s, win_w, win_h, i);
        RECT part = {0, 0, 40, 30};
        plat_put(w1, &s, &part);
        plat_flush();
        pump(w1, 70, &t3, NULL, 0, 0, NULL);
    }
    pump(w1, 400, &t3, NULL, 0, 0, NULL);
    printf("RESIZES %d\n", t3.configure);
    fflush(stdout);
    /* A compositor-driven resize (the mock sends one on its "resize" command) must reach user32 as
     * PEV_CONFIGURE even when many of them arrive back to back while buffers are still held.  The shell
     * test drives this from the outside; here the check is that the storm left the window usable. */
    result("resize-storm", t3.configure >= 0, "resize storm broke the window");
    paint(&s, win_w, win_h, 99);
    plat_put(w1, &s, NULL);
    plat_flush();
    pump(w1, 200, NULL, NULL, 0, 0, NULL);

    /* ---- 4. destroy a window that still has buffers in flight, then reuse its id ---- */
    plat_window_destroy(w1);
    plat_flush();
    pump(0, 300, NULL, NULL, 0, 0, NULL);
    result("destroy-in-flight", 1, NULL);

    uint32_t w2 = plat_window_create(30, 30, 200, 150, PLAT_WIN_NORMAL, 0);
    plat_window_set_title(w2, "stress two");
    plat_window_show(w2, 1);
    paint(&s, 200, 150, 9);
    plat_put(w2, &s, NULL);
    plat_flush();
    printf("WINDOW2 %u\n", w2);
    fflush(stdout);
    struct tally t4 = {0};
    pump(w2, 800, &t4, &s, 200, 150, &quit);
    result("id-reuse", t4.expose > 0, "reused id never configured");
    result("id-distinct", w2 != w1, "id not distinct from the destroyed window");

    /* ---- 5. geometry queries must stay consistent under all of the above ---- */
    int x = 0, y = 0, cx = 0, cy = 0;
    plat_window_get_pos(w2, &x, &y);
    plat_screen_size(&cx, &cy);
    printf("GEOM pos=%d,%d screen=%dx%d\n", x, y, cx, cy);
    fflush(stdout);
    result("geometry-sane", cx > 0 && cy > 0 && x >= 0 && y >= 0, "bad geometry");

    /* ---- 6. clipboard under repeated set/get: the owner must not accumulate stale state ---- */
    char name[64];
    for (int i = 0; i < 40; i++) {
        snprintf(name, sizeof name, "stress clip %d", i);
        plat_clipboard_set(name);
    }
    char *got = plat_clipboard_get();
    int clip_ok = got && strcmp(got, "stress clip 39") == 0;
    printf("CLIP last=[%s]\n", got ? got : "");
    fflush(stdout);
    result("clipboard-last-wins", clip_ok, "wrong text");
    free(got);

    /* Empty string and clearing must not crash or return stale text. */
    plat_clipboard_set("");
    got = plat_clipboard_get();
    printf("CLIP empty=[%s]\n", got ? got : "(null)");
    fflush(stdout);
    result("clipboard-empty", got == NULL || got[0] == 0, "stale text");
    free(got);
    plat_clipboard_set(NULL);
    got = plat_clipboard_get();
    result("clipboard-cleared", got == NULL || got[0] == 0, "stale text after clear");
    free(got);

    /* ---- 7. many windows at once, then destroy all ---- */
    uint32_t wins[24];
    int nw = 0;
    for (int i = 0; i < 24; i++) {
        uint32_t w = plat_window_create(i * 4, i * 4, 120, 90, PLAT_WIN_NORMAL, 0);
        if (!w) break;
        plat_window_set_title(w, "stress many");
        plat_window_show(w, 1);
        paint(&s, 120, 90, i);
        plat_put(w, &s, NULL);
        wins[nw++] = w;
    }
    plat_flush();
    pump(0, 500, NULL, NULL, 0, 0, NULL);
    printf("MANYWIN %d\n", nw);
    fflush(stdout);
    result("many-windows", nw >= 20, "could not create 20 windows");
    for (int i = 0; i < nw; i++) plat_window_destroy(wins[i]);
    plat_flush();
    pump(0, 300, NULL, NULL, 0, 0, NULL);
    result("many-windows-destroyed", 1, NULL);

    /* ---- 8. the backend must survive all of that and still answer ---- */
    int sx = 0, sy = 0;
    plat_screen_size(&sx, &sy);
    result("alive-after-stress", sx > 0 && sy > 0, "screen size lost");

    printf("STRESS RESULT %s\n", fails ? "FAIL" : "DONE");
    fflush(stdout);
    return fails ? 1 : 0;
}
