/* An old compositor: wl_pointer.release and wl_keyboard.release were added in wl_seat version 3, and
 * sending a request an interface does not have is a protocol error that disconnects the client.  Older
 * compositors are still around, so the backend has to check wl_proxy_get_version() and destroy the
 * device object locally instead of releasing it.
 *
 * tests/wayland.sh starts the mock with ANYWIN_MOCK_SEAT_VERSION=2, waits for SEAT_READY, then sends
 * "caps 0 0" to withdraw the pointer and the keyboard.  That is the moment the backend decides.
 *
 * Prints:
 *   SEAT_READY     the window is up; the test may now withdraw the capabilities
 *   SEAT_SURVIVED  the client is still connected and can still paint afterwards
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

static void pump(int ms) {
    aw_plat_event e;
    int64_t end = now_ms() + ms;
    while (now_ms() < end) plat_poll(&e, 20);
}

int main(void) {
    if (!plat_init()) {
        printf("SEAT_FAIL no display\n");
        return 1;
    }
    uint32_t win = plat_window_create(40, 40, W, H, PLAT_WIN_NORMAL, 0);
    if (!win) {
        printf("SEAT_FAIL no window\n");
        return 1;
    }
    plat_window_set_title(win, "anywin old seat");
    plat_window_show(win, 1);
    aw_surface s = {0};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) px[(size_t)y * STRIDE + x] = 0x00402010;
    s.px = px;
    s.w = W;
    s.h = H;
    s.stride = STRIDE;
    plat_put(win, &s, NULL);
    plat_flush();
    pump(500);
    printf("SEAT_READY\n");
    fflush(stdout);

    /* the test withdraws the pointer and the keyboard during this window */
    pump(2000);

    /* Paint again.  If the capability change made the backend send a request the seat does not have,
     * the compositor has disconnected this client and nothing here reaches it; the shell test then
     * sees no SEAT_SURVIVED and no clean exit. */
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) px[(size_t)y * STRIDE + x] = 0x00302010;
    plat_put(win, &s, NULL);
    plat_flush();
    pump(400);
    printf("SEAT_SURVIVED\n");
    fflush(stdout);

    plat_window_destroy(win);
    plat_flush();
    pump(200);
    printf("SEAT_DONE\n");
    return 0;
}
