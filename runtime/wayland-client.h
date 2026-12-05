/* anywin's own Wayland client: the connection, the object table and the wire format.
 *
 * The runtime talks the Wayland protocol itself, over the compositor's unix socket, the way
 * runtime/x11.c talks the X11 protocol itself.  Nothing from libwayland is loaded or linked: the
 * request encoders and the event decoders are generated from the protocol XMLs at build time
 * (tools/gen_wayland_proto.py -> runtime/wayland_proto.[ch]), so a message is turned into bytes by
 * code that was written before the program started, not by a signature walker fed at run time.
 *
 * This header is the counterpart of <wayland-client-core.h> and <wayland-util.h>.  The names match
 * the upstream ones (wl_display_connect, wl_proxy_add_listener, wl_fixed_to_int, struct wl_array,
 * ...) because the generated protocol code and runtime/wayland.c are written against that API; what
 * is behind them is mine.  Only the subset the runtime uses is here.
 */
#ifndef ANYWIN_WAYLAND_CLIENT_H
#define ANYWIN_WAYLAND_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ======================================================================
 * Fixed point and arrays (wayland-util.h)
 * ====================================================================== */
typedef int32_t wl_fixed_t;

static inline double wl_fixed_to_double(wl_fixed_t f) { return (double)f / 256.0; }
static inline wl_fixed_t wl_fixed_from_double(double d) { return (wl_fixed_t)(d * 256.0); }
static inline int wl_fixed_to_int(wl_fixed_t f) { return f / 256; }
static inline wl_fixed_t wl_fixed_from_int(int i) { return i * 256; }

struct wl_array {
    size_t size;
    size_t alloc;
    void *data;
};

#define wl_array_for_each(pos, array)                                                              \
    for (pos = (array)->data; (const char *)(pos) < (const char *)((array)->data + (array)->size); \
         (pos)++)

/* ======================================================================
 * Objects and interfaces
 * ====================================================================== */
struct wl_display;
struct wl_proxy;
struct wl_interface;
struct aw_wl_msg;
struct aw_wl_rd;

/* One object on the connection.  The generated code only ever sees these through the opaque
 * `struct wl_surface *` / `struct xdg_toplevel *` names; the wire layer owns the fields. */
struct wl_proxy {
    uint32_t id;
    uint32_t version;
    const struct wl_interface *iface;
    struct wl_display *dpy;
    void **listener;   /* the caller's listener struct, copied: one pointer per event */
    void *user_data;
    int dead;          /* destroyed: a request on it would address a freed id */
};

/* The wire description of one interface.  `dispatch` decodes an event of this interface and calls
 * the object's listener; it is generated. */
struct wl_interface {
    const char *name;
    int version;
    int event_count;
    void (*dispatch)(struct wl_proxy *proxy, uint32_t opcode, struct aw_wl_rd *rd);
};

/* ======================================================================
 * Display (connection)
 * ====================================================================== */
struct wl_display *wl_display_connect(const char *name);
void wl_display_disconnect(struct wl_display *dpy);
int wl_display_get_fd(struct wl_display *dpy);
int wl_display_flush(struct wl_display *dpy);
int wl_display_dispatch(struct wl_display *dpy);
int wl_display_dispatch_pending(struct wl_display *dpy);
int wl_display_prepare_read(struct wl_display *dpy);
int wl_display_read_events(struct wl_display *dpy);
void wl_display_cancel_read(struct wl_display *dpy);
int wl_display_roundtrip(struct wl_display *dpy);
int wl_display_get_error(struct wl_display *dpy);

/* ======================================================================
 * Proxies
 * ====================================================================== */
int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void), void *data);
void wl_proxy_destroy(struct wl_proxy *proxy);
uint32_t wl_proxy_get_version(struct wl_proxy *proxy);
uint32_t wl_proxy_get_id(struct wl_proxy *proxy);
void *wl_proxy_get_user_data(struct wl_proxy *proxy);
void wl_proxy_set_user_data(struct wl_proxy *proxy, void *user_data);

/* ======================================================================
 * Encoding: what the generated request wrappers call.
 *
 * A wrapper opens a message, appends each argument with the appender that matches its declared type
 * (the choice was made when the wrapper was generated), and closes it.  Nothing looks at a signature
 * string here.
 * ====================================================================== */
struct aw_wl_msg {
    struct wl_display *dpy;
    struct wl_proxy *proxy;
    size_t at;      /* start of this message in the display's output buffer */
    uint32_t opcode;
    int failed;
};

void aw_wl_begin(struct aw_wl_msg *m, struct wl_proxy *proxy, uint32_t opcode);
void aw_wl_put_int(struct aw_wl_msg *m, int32_t v);
void aw_wl_put_uint(struct aw_wl_msg *m, uint32_t v);
void aw_wl_put_fixed(struct aw_wl_msg *m, wl_fixed_t v);
void aw_wl_put_string(struct aw_wl_msg *m, const char *s);
void aw_wl_put_object(struct aw_wl_msg *m, const void *obj);
void aw_wl_put_array(struct aw_wl_msg *m, const struct wl_array *a);
void aw_wl_put_fd(struct aw_wl_msg *m, int32_t fd);
/* Writes the id of a new object at an `n` argument and returns it, ready to be returned to the
 * caller.  `version` is clamped to the interface's own version. */
struct wl_proxy *aw_wl_newid(struct aw_wl_msg *m, const struct wl_interface *iface, uint32_t version);
void aw_wl_end(struct aw_wl_msg *m);
void aw_wl_end_destroy(struct aw_wl_msg *m); /* ...then wl_proxy_destroy() the object */

/* ======================================================================
 * Decoding: what the generated event dispatchers call.
 * ====================================================================== */
struct aw_wl_rd {
    const uint8_t *p;
    size_t n;
    struct wl_display *dpy;
    struct wl_proxy *proxy; /* the object this event belongs to (its version bounds a new_id) */
    const int *fds;
    int nfds;
    int fdpos;
    struct wl_array arrays[4]; /* scratch for array arguments */
    int narray;
};

int32_t aw_wl_get_int(struct aw_wl_rd *rd);
uint32_t aw_wl_get_uint(struct aw_wl_rd *rd);
wl_fixed_t aw_wl_get_fixed(struct aw_wl_rd *rd);
const char *aw_wl_get_string(struct aw_wl_rd *rd);
void *aw_wl_get_object(struct aw_wl_rd *rd);
void *aw_wl_get_newid(struct aw_wl_rd *rd, const struct wl_interface *iface);
struct wl_array *aw_wl_get_array(struct aw_wl_rd *rd);
int32_t aw_wl_get_fd(struct aw_wl_rd *rd);

#ifdef __cplusplus
}
#endif

#endif /* ANYWIN_WAYLAND_CLIENT_H */
