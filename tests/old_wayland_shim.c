/* A stand-in for a libwayland-client older than 1.23, used by tests/wayland.sh.
 *
 * wl_display_set_max_buffer_size() was added in 1.23.  A host with 1.22 (Ubuntu 24.04, for one) has a
 * perfectly usable client library, so a backend must treat that symbol as optional: if it treated it as
 * required, load_libs() would fail and every Wayland program would fall back to X11 (or refuse to run)
 * on those machines.  This shim forwards every entry point the backend loads to the real library except
 * that one, which is then genuinely absent -- so "an older libwayland" can be reproduced exactly, by
 * putting this directory first in LD_LIBRARY_PATH.
 *
 * The real library is opened by absolute path (ANYWIN_REAL_LIBWAYLAND), because this object replaces it
 * on the search path and dlsym(RTLD_NEXT) would find nothing.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct wl_display;
struct wl_proxy;

static void *g_real;
static void *real(const char *n) {
    if (!g_real) {
        const char *p = getenv("ANYWIN_REAL_LIBWAYLAND");
        g_real = dlopen(p ? p : "libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!g_real) return NULL;
    }
    return dlsym(g_real, n);
}

struct wl_display *wl_display_connect(const char *n) {
    struct wl_display *(*f)(const char *) = real("wl_display_connect");
    return f ? f(n) : NULL;
}
void wl_display_disconnect(struct wl_display *d) {
    void (*f)(struct wl_display *) = real("wl_display_disconnect");
    if (f) f(d);
}
int wl_display_get_fd(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_get_fd");
    return f ? f(d) : -1;
}
int wl_display_flush(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_flush");
    return f ? f(d) : -1;
}
int wl_display_dispatch(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_dispatch");
    return f ? f(d) : -1;
}
int wl_display_dispatch_pending(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_dispatch_pending");
    return f ? f(d) : -1;
}
int wl_display_prepare_read(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_prepare_read");
    return f ? f(d) : -1;
}
int wl_display_read_events(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_read_events");
    return f ? f(d) : -1;
}
void wl_display_cancel_read(struct wl_display *d)  {
    void (*f)(struct wl_display *) = real("wl_display_cancel_read");
    if (f) f(d);
}
int wl_display_roundtrip(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_roundtrip");
    return f ? f(d) : -1;
}
int wl_display_get_error(struct wl_display *d) {
    int (*f)(struct wl_display *) = real("wl_display_get_error");
    return f ? f(d) : -1;
}
uint32_t wl_proxy_get_id(struct wl_proxy *p) {
    uint32_t (*f)(struct wl_proxy *) = real("wl_proxy_get_id");
    return f ? f(p) : 0;
}
uint32_t wl_proxy_get_version(struct wl_proxy *p) {
    uint32_t (*f)(struct wl_proxy *) = real("wl_proxy_get_version");
    return f ? f(p) : 0;
}
int wl_proxy_add_listener(struct wl_proxy *p, void (**fn)(void), void *d) {
    int (*f)(struct wl_proxy *, void (**)(void), void *) = real("wl_proxy_add_listener");
    return f ? f(p, fn, d) : -1;
}
void wl_proxy_destroy(struct wl_proxy *p) {
    void (*f)(struct wl_proxy *) = real("wl_proxy_destroy");
    if (f) f(p);
}
void wl_proxy_set_user_data(struct wl_proxy *p, void *d) {
    void (*f)(struct wl_proxy *, void *) = real("wl_proxy_set_user_data");
    if (f) f(p, d);
}
void *wl_proxy_get_user_data(struct wl_proxy *p) {
    void *(*f)(struct wl_proxy *) = real("wl_proxy_get_user_data");
    return f ? f(p) : NULL;
}
void *wl_proxy_marshal_array_flags(struct wl_proxy *p, uint32_t op, const void *iface, uint32_t v,
                                   uint32_t flags, void *args) {
    void *(*f)(struct wl_proxy *, uint32_t, const void *, uint32_t, uint32_t, void *) =
        real("wl_proxy_marshal_array_flags");
    return f ? f(p, op, iface, v, flags, args) : NULL;
}
void *wl_proxy_marshal_flags(struct wl_proxy *p, uint32_t op, const void *iface, uint32_t v,
                             uint32_t flags, void *a1, void *a2, void *a3, void *a4) {
    void *(*f)(struct wl_proxy *, uint32_t, const void *, uint32_t, uint32_t,
               void *, void *, void *, void *) = real("wl_proxy_marshal_flags");
    return f ? f(p, op, iface, v, flags, a1, a2, a3, a4) : NULL;
}
