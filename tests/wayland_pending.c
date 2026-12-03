/* A paint that arrives while every buffer the window owns is held by the compositor must not be
 * lost.  tests/wayland.sh runs this against a compositor started with ANYWIN_MOCK_HOLD=1, so from the
 * very first frame nothing is ever released and the pool of shm buffers fills up.
 *
 * aw_flush_all() clears the dirty region as soon as plat_put() returns, so a backend that drops the
 * frame because no buffer is free leaves the window showing the previous one for the rest of the
 * run: nobody will ask for that rectangle again.  The backend keeps a copy instead and submits it when
 * a buffer is released, which is what the compositor's checksum is checked against here.
 *
 * Prints:
 *   PENDING_READY              the window is up and has one ordinary frame
 *   PENDING_PAINTED            the white frames have been painted (nearly all of them stashed)
 *   PENDING_RELEASED           the compositor released everything and the stashed frame went out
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

#define W 200
#define H 150
#define STRIDE 256
static uint32_t px[STRIDE * H];

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Fills the whole surface with one colour and hands it to the window. */
static void paint_solid(aw_surface *s, uint32_t colour) {
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) px[(size_t)y * STRIDE + x] = colour;
    s->px = px;
    s->w = W;
    s->h = H;
    s->stride = STRIDE;
}

static void pump(int ms) {
    aw_plat_event e;
    int64_t end = now_ms() + ms;
    while (now_ms() < end) plat_poll(&e, 20);
}

int main(void) {
    if (!plat_init()) {
        printf("PENDING_FAIL no display\n");
        return 1;
    }
    uint32_t win = plat_window_create(40, 40, W, H, PLAT_WIN_NORMAL, 0);
    if (!win) {
        printf("PENDING_FAIL no window\n");
        return 1;
    }
    plat_window_set_title(win, "anywin pending paint");
    plat_window_show(win, 1);
    aw_surface s;
    paint_solid(&s, 0x00112233);
    plat_put(win, &s, NULL);
    plat_flush();
    pump(600);
    printf("PENDING_READY\n");
    fflush(stdout);

    /* Fill the buffer pool with frames that are *not* white, so that the white frame can only reach
     * the compositor by being stashed.  A test that painted white from the start would pass even if
     * every stashed frame were dropped, because the buffers already attached would be white. */
    static const uint32_t colours[] = {0x0000ff00, 0x000000ff, 0x00ffff00, 0x0000ffff,
                                       0x00ff00ff, 0x00808080};
    for (size_t i = 0; i < sizeof colours / sizeof colours[0]; i++) {
        paint_solid(&s, colours[i]);
        plat_put(win, &s, NULL);
        plat_flush();
        pump(50);
    }
    /* Now the marker frame.  With the pool full these paints have nowhere to go: the backend must
     * keep the newest one and submit it when a buffer is released. */
    for (int i = 0; i < 8; i++) {
        paint_solid(&s, 0x00ffffff);
        plat_put(win, &s, NULL);
        plat_flush();
        pump(40);
    }
    printf("PENDING_PAINTED\n");
    fflush(stdout);

    /* The compositor releases everything now (the shell test sends "release-all").  The stashed frame
     * must be submitted without anybody calling plat_put again. */
    pump(2500);
    printf("PENDING_RELEASED\n");
    fflush(stdout);
    pump(300);

    plat_window_destroy(win);
    plat_flush();
    printf("PENDING_DONE\n");
    return 0;
}
