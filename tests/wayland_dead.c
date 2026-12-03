/* Wayland backend harness: what happens when the compositor goes away mid-run.
 *
 * tests/wayland.sh starts this against the scripted compositor, waits for READY, then kills the
 * compositor.  A client that keeps calling plat_poll() must notice the closed connection and exit;
 * libwayland leaves the dead socket readable (POLLHUP), so a backend that only looks for POLLIN spins
 * at 100% CPU forever and the program never terminates.  x11.c exits with a message when its server
 * dies, and this backend must do the same.
 *
 * Prints READY once the window is up, then only ever leaves through exit() in the backend (or the
 * test's own timeout).  Nothing here is application specific.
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

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static uint32_t px[300 * 200];

int main(int argc, char **argv) {
    /* How long to keep polling before giving up.  The shell test kills the compositor long before
     * this, so reaching the deadline means the backend never noticed the connection was gone. */
    int run_ms = argc > 1 ? atoi(argv[1]) : 15000;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!plat_init()) {
        printf("BACKEND %s\nRESULT FAIL no display\n", plat_backend_name());
        return 1;
    }
    aw_surface s = {0};
    s.px = px;
    s.w = 300;
    s.h = 200;
    s.stride = 300;
    for (int i = 0; i < 300 * 200; i++) px[i] = 0x00336600;
    uint32_t win = plat_window_create(40, 40, 300, 200, PLAT_WIN_NORMAL, 0);
    if (!win) {
        printf("RESULT FAIL no window\n");
        return 1;
    }
    plat_window_show(win, 1);
    plat_put(win, &s, NULL);
    plat_flush();
    printf("READY %u\n", win);

    /* The test kills the compositor once it has seen READY.  Keep pumping: the backend must exit on
     * its own when the connection dies, so this loop should never reach its deadline. */
    aw_plat_event ev;
    int64_t deadline = now_ms() + run_ms;
    while (now_ms() < deadline) plat_poll(&ev, 100);

    printf("RESULT STILL-ALIVE\n");
    return 0;
}
