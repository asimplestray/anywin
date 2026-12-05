/* anywin's Wayland connection: the socket, the wire format and the object table.
 *
 * This is the half libwayland-client used to supply.  It talks the protocol over the compositor's
 * unix socket: requests are an 8-byte header (object id, size << 16 | opcode) followed by the
 * arguments, file descriptors travel as SCM_RIGHTS alongside the bytes, and events come back the same
 * way.  The encoding of each message is out of the picture -- runtime/wayland_proto.c, generated at
 * build time, appends the arguments of a request with the appender for each declared type, and decodes
 * an event the same way -- so nothing here walks a signature string.
 *
 * Only one connection per display object, and the runtime uses exactly one display.  Locking is the
 * caller's (runtime/wayland.c holds a recursive mutex around the connection, as x11.c does).
 */
#include "wayland-client.h"
#include "wayland_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define AW_WL_MAX_FDS 32      /* fds in flight in one direction */
#define AW_WL_OUT_INITIAL 4096
#define AW_WL_IN_INITIAL 4096
#define AW_WL_OUT_SOFT_MAX (1u << 20) /* flush before growing past this, at a message boundary */
#define AW_WL_MAX_SERVER_IDS 64       /* objects the compositor created (data offers) */

struct wl_display {
    struct wl_proxy base; /* the display is object 1, so every proxy can use the same path */
    int fd;
    int err;              /* 0 or an errno value: EPIPE for a closed connection, EPROTO for a bad one */
    int fatal;
    uint32_t err_object;
    uint32_t err_code;
    char err_msg[128];

    /* outgoing */
    uint8_t *out;
    size_t outn, outcap;
    int out_fds[AW_WL_MAX_FDS];
    int out_nfds;

    /* incoming */
    uint8_t *in;
    size_t inn, incap;
    int read_prepared;

    /* File descriptors that arrived with the bytes already in `in` and have not been handed to a
     * message yet.  Wayland does not put fds in the payload: they arrive in order and belong to the
     * messages in order, so they are consumed as those messages are dispatched. */
    int r_fds[AW_WL_MAX_FDS];
    int r_nfds, r_fdpos;

    struct wl_proxy **objs; /* client-allocated ids, indexed by id */
    size_t nobjs;
    uint32_t next_id;

    /* Ids the compositor allocated (>= 0xff000000) are far apart, so they live in a small list. */
    struct { uint32_t id; struct wl_proxy *p; } srv[AW_WL_MAX_SERVER_IDS];
    int nsrv;
};

/* ======================================================================
 * Little helpers
 * ====================================================================== */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int out_room(struct wl_display *d, size_t n) {
    if (n > (size_t)-1 - d->outn) return 0;
    if (d->outn + n <= d->outcap) return 1;
    size_t cap = d->outcap ? d->outcap : AW_WL_OUT_INITIAL;
    while (cap < d->outn + n) {
        if (cap > ((size_t)-1) / 2) return 0;
        cap *= 2;
    }
    uint8_t *p = realloc(d->out, cap);
    if (!p) return 0;
    d->out = p;
    d->outcap = cap;
    return 1;
}

static void out32(struct wl_display *d, uint32_t v) {
    wr32(d->out + d->outn, v);
    d->outn += 4;
}

static int in_room(struct wl_display *d, size_t n) {
    if (d->incap - d->inn >= n) return 1;
    size_t cap = d->incap ? d->incap : AW_WL_IN_INITIAL;
    while (cap - d->inn < n) {
        if (cap > ((size_t)-1) / 2) return 0;
        cap *= 2;
    }
    uint8_t *p = realloc(d->in, cap);
    if (!p) return 0;
    d->in = p;
    d->incap = cap;
    return 1;
}

static void display_fail(struct wl_display *d, int err) {
    if (d->err) return;
    d->err = err;
    d->fatal = 1;
    /* wake anyone waiting: a dead socket stays readable (POLLHUP), and the caller's next poll must
     * see it rather than block forever */
}

/* ======================================================================
 * Object table
 * ====================================================================== */
static int objs_reserve(struct wl_display *d, size_t n) {
    if (n <= d->nobjs) return 1;
    size_t cap = d->nobjs ? d->nobjs : 16;
    while (cap < n) cap *= 2;
    struct wl_proxy **p = realloc(d->objs, cap * sizeof *p);
    if (!p) return 0;
    memset(p + d->nobjs, 0, (cap - d->nobjs) * sizeof *p);
    d->objs = p;
    d->nobjs = cap;
    return 1;
}

static int is_server_id(uint32_t id) { return id >= 0xff000000u; }

static struct wl_proxy *obj_get(struct wl_display *d, uint32_t id) {
    if (!id) return NULL;
    if (is_server_id(id)) {
        for (int i = 0; i < d->nsrv; i++)
            if (d->srv[i].id == id) return d->srv[i].p;
        return NULL;
    }
    return id < d->nobjs ? d->objs[id] : NULL;
}

/* Binds an existing id (the compositor allocated it) to a proxy. */
static struct wl_proxy *obj_attach(struct wl_display *d, uint32_t id, const struct wl_interface *iface,
                                   uint32_t version) {
    struct wl_proxy *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->id = id;
    p->iface = iface;
    p->dpy = d;
    if (!version || (int)version > iface->version) version = (uint32_t)iface->version;
    p->version = version;
    if (is_server_id(id)) {
        if (d->nsrv >= AW_WL_MAX_SERVER_IDS) {
            free(p);
            return NULL;
        }
        d->srv[d->nsrv].id = id;
        d->srv[d->nsrv].p = p;
        d->nsrv++;
    } else {
        if (!objs_reserve(d, id + 1)) {
            free(p);
            return NULL;
        }
        d->objs[id] = p;
    }
    return p;
}

/* Allocates the next client id and binds it to a proxy. */
static struct wl_proxy *obj_new(struct wl_display *d, const struct wl_interface *iface, uint32_t version) {
    if (d->next_id >= 0xfe000000u) return NULL; /* the client id space is exhausted */
    uint32_t id = d->next_id++;
    if (!objs_reserve(d, id + 1)) return NULL;
    return obj_attach(d, id, iface, version);
}

static void obj_detach(struct wl_display *d, struct wl_proxy *p) {
    if (!p || !d || p == &d->base) return;
    if (is_server_id(p->id)) {
        for (int i = 0; i < d->nsrv; i++)
            if (d->srv[i].p == p) {
                d->srv[i] = d->srv[--d->nsrv];
                break;
            }
    } else if (p->id < d->nobjs && d->objs[p->id] == p) {
        d->objs[p->id] = NULL;
    }
}

/* ======================================================================
 * Encoding
 * ====================================================================== */
void aw_wl_begin(struct aw_wl_msg *m, struct wl_proxy *proxy, uint32_t opcode) {
    memset(m, 0, sizeof *m);
    if (!proxy || proxy->dead || !proxy->dpy) {
        m->failed = 1;
        return;
    }
    struct wl_display *d = proxy->dpy;
    m->dpy = d;
    m->proxy = proxy;
    m->opcode = opcode;
    if (d->err) {
        m->failed = 1;
        return;
    }
    /* A message is only ever appended whole, so this is the one place the buffer can be drained
     * without splitting a message: keep it bounded even if the program never flushes. */
    if (d->outn >= AW_WL_OUT_SOFT_MAX) wl_display_flush(d);
    if (!out_room(d, 8)) {
        m->failed = 1;
        return;
    }
    m->at = d->outn;
    out32(d, proxy->id);
    out32(d, 0); /* size << 16 | opcode, patched in aw_wl_end() */
}

static void put_bytes(struct aw_wl_msg *m, const void *src, size_t len) {
    struct wl_display *d = m->dpy;
    size_t pad = (len + 3) & ~(size_t)3;
    if (!out_room(d, 4 + pad)) {
        m->failed = 1;
        return;
    }
    out32(d, (uint32_t)len);
    if (pad) {
        memset(d->out + d->outn, 0, pad);
        if (len) memcpy(d->out + d->outn, src, len);
        d->outn += pad;
    }
}

void aw_wl_put_int(struct aw_wl_msg *m, int32_t v) {
    if (m->failed) return;
    if (!out_room(m->dpy, 4)) {
        m->failed = 1;
        return;
    }
    out32(m->dpy, (uint32_t)v);
}

void aw_wl_put_uint(struct aw_wl_msg *m, uint32_t v) {
    if (m->failed) return;
    if (!out_room(m->dpy, 4)) {
        m->failed = 1;
        return;
    }
    out32(m->dpy, v);
}

void aw_wl_put_fixed(struct aw_wl_msg *m, wl_fixed_t v) { aw_wl_put_int(m, v); }

void aw_wl_put_string(struct aw_wl_msg *m, const char *s) {
    if (m->failed) return;
    if (!s) {
        if (!out_room(m->dpy, 4)) {
            m->failed = 1;
            return;
        }
        out32(m->dpy, 0);
        return;
    }
    put_bytes(m, s, strlen(s) + 1);
}

void aw_wl_put_array(struct aw_wl_msg *m, const struct wl_array *a) {
    if (m->failed) return;
    if (!a || !a->size) {
        if (!out_room(m->dpy, 4)) {
            m->failed = 1;
            return;
        }
        out32(m->dpy, 0);
        return;
    }
    put_bytes(m, a->data, a->size);
}

void aw_wl_put_object(struct aw_wl_msg *m, const void *obj) {
    if (m->failed) return;
    const struct wl_proxy *p = obj;
    if (!out_room(m->dpy, 4)) {
        m->failed = 1;
        return;
    }
    out32(m->dpy, p ? p->id : 0);
}

void aw_wl_put_fd(struct aw_wl_msg *m, int32_t fd) {
    if (m->failed) return;
    struct wl_display *d = m->dpy;
    if (fd < 0 || d->out_nfds >= AW_WL_MAX_FDS) {
        m->failed = 1;
        return;
    }
    /* The caller keeps its descriptor (wayland.c closes its pipe end right after the request), so
     * what travels is our own duplicate, closed once it has been written. */
    int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        m->failed = 1;
        return;
    }
    d->out_fds[d->out_nfds++] = dup_fd;
}

struct wl_proxy *aw_wl_newid(struct aw_wl_msg *m, const struct wl_interface *iface, uint32_t version) {
    if (m->failed) return NULL;
    struct wl_proxy *p = obj_new(m->dpy, iface, version);
    if (!p) {
        m->failed = 1;
        return NULL;
    }
    if (!out_room(m->dpy, 4)) {
        m->failed = 1;
        return NULL;
    }
    out32(m->dpy, p->id);
    return p;
}

void aw_wl_end(struct aw_wl_msg *m) {
    struct wl_display *d = m->dpy;
    if (m->failed || !d || d->err) return;
    size_t size = d->outn - m->at;
    size = (size + 7) & ~(size_t)7;
    if (!out_room(d, size - (d->outn - m->at))) return;
    while (d->outn < m->at + size) d->out[d->outn++] = 0;
    wr32(d->out + m->at + 4, ((uint32_t)size << 16) | (m->opcode & 0xffffu));
}

void aw_wl_end_destroy(struct aw_wl_msg *m) {
    struct wl_proxy *p = m->proxy;
    aw_wl_end(m);
    if (!m->failed) wl_proxy_destroy(p);
}

/* ======================================================================
 * Decoding
 * ====================================================================== */
static int rd_need(struct aw_wl_rd *rd, size_t n) {
    if (rd->n < n) { /* a truncated message: the compositor sent something we cannot use */
        rd->n = 0;
        return 0;
    }
    return 1;
}

static uint32_t rd_u32(struct aw_wl_rd *rd) {
    if (!rd_need(rd, 4)) return 0;
    uint32_t v = rd32(rd->p);
    rd->p += 4;
    rd->n -= 4;
    return v;
}

int32_t aw_wl_get_int(struct aw_wl_rd *rd) { return (int32_t)rd_u32(rd); }
uint32_t aw_wl_get_uint(struct aw_wl_rd *rd) { return rd_u32(rd); }
wl_fixed_t aw_wl_get_fixed(struct aw_wl_rd *rd) { return (wl_fixed_t)rd_u32(rd); }

const char *aw_wl_get_string(struct aw_wl_rd *rd) {
    uint32_t len = rd_u32(rd);
    if (!len) return NULL;
    size_t pad = ((size_t)len + 3) & ~(size_t)3;
    if (!rd_need(rd, pad)) return NULL;
    /* NUL-terminated in the message, so it can be handed over in place: it stays valid until the
     * next read on this connection.  Every handler that keeps a string duplicates it. */
    const char *s = (const char *)rd->p;
    rd->p += pad;
    rd->n -= pad;
    return s;
}

void *aw_wl_get_object(struct aw_wl_rd *rd) {
    uint32_t id = rd_u32(rd);
    return id ? obj_get(rd->dpy, id) : NULL;
}

void *aw_wl_get_newid(struct aw_wl_rd *rd, const struct wl_interface *iface) {
    uint32_t id = rd_u32(rd);
    if (!id) return NULL;
    uint32_t version = rd->proxy ? rd->proxy->version : (uint32_t)iface->version;
    return obj_attach(rd->dpy, id, iface, version);
}

struct wl_array *aw_wl_get_array(struct aw_wl_rd *rd) {
    uint32_t len = rd_u32(rd);
    size_t pad = ((size_t)len + 3) & ~(size_t)3;
    if (!rd_need(rd, pad)) return NULL;
    struct wl_array *a = &rd->arrays[rd->narray % 4];
    rd->narray++;
    a->size = len;
    a->alloc = len;
    a->data = len ? (void *)rd->p : NULL;
    rd->p += pad;
    rd->n -= pad;
    return a;
}

int32_t aw_wl_get_fd(struct aw_wl_rd *rd) {
    if (rd->fdpos >= rd->nfds) return -1;
    return rd->fds[rd->fdpos++];
}

/* ======================================================================
 * Dispatching
 * ====================================================================== */
static void display_error(struct wl_display *d, const uint8_t *p, size_t n) {
    struct aw_wl_rd rd;
    memset(&rd, 0, sizeof rd);
    rd.p = p;
    rd.n = n;
    rd.dpy = d;
    d->err_object = aw_wl_get_uint(&rd);
    d->err_code = aw_wl_get_uint(&rd);
    const char *msg = aw_wl_get_string(&rd);
    if (msg) {
        snprintf(d->err_msg, sizeof d->err_msg, "%s", msg);
    }
    display_fail(d, EPROTO);
}

static void display_delete_id(struct wl_display *d, const uint8_t *p, size_t n) {
    struct aw_wl_rd rd;
    memset(&rd, 0, sizeof rd);
    rd.p = p;
    rd.n = n;
    rd.dpy = d;
    uint32_t id = aw_wl_get_uint(&rd);
    struct wl_proxy *proxy = id ? obj_get(d, id) : NULL;
    if (proxy) {
        obj_detach(d, proxy);
        free(proxy->listener);
        free(proxy);
    }
}

static void dispatch_one(struct wl_display *d, const uint8_t *p, size_t size) {
    uint32_t id = rd32(p);
    uint32_t word = rd32(p + 4);
    uint32_t opcode = word & 0xffffu;

    if (id == 1) { /* the display's own events are the connection's, not a listener's */
        if (opcode == 0) display_error(d, p + 8, size - 8);
        else if (opcode == 1) display_delete_id(d, p + 8, size - 8);
        return;
    }
    struct wl_proxy *proxy = obj_get(d, id);
    if (!proxy) return; /* an object we already destroyed: nothing left to deliver it to */
    if (!proxy->iface || !proxy->iface->dispatch) return;

    struct aw_wl_rd rd;
    memset(&rd, 0, sizeof rd);
    rd.p = p + 8;
    rd.n = size - 8;
    rd.dpy = d;
    rd.proxy = proxy;
    rd.fds = d->r_fds;
    rd.nfds = d->r_nfds;
    rd.fdpos = d->r_fdpos;
    proxy->iface->dispatch(proxy, opcode, &rd);
    d->r_fdpos = rd.fdpos;
}

/* Dispatches every complete message already in the input buffer.  Returns the number dispatched,
 * 0 when the buffer ends mid-message, or -1 on a protocol error. */
static int dispatch_pending(struct wl_display *d) {
    size_t off = 0;
    int n = 0;
    while (d->inn - off >= 8) {
        uint32_t word = rd32(d->in + off + 4);
        size_t size = word >> 16;
        if (size < 8 || (size & 3)) {
            display_fail(d, EPROTO);
            break;
        }
        if (d->inn - off < size) break;
        dispatch_one(d, d->in + off, size);
        off += size;
        n++;
        if (d->fatal) break;
    }
    if (off) {
        memmove(d->in, d->in + off, d->inn - off);
        d->inn -= off;
    }
    /* fds handed out are gone; the rest belong to messages still in the buffer */
    if (d->r_fdpos) {
        memmove(d->r_fds, d->r_fds + d->r_fdpos, (size_t)(d->r_nfds - d->r_fdpos) * sizeof d->r_fds[0]);
        d->r_nfds -= d->r_fdpos;
        d->r_fdpos = 0;
    }
    if (d->err) return -1;
    return n;
}

int wl_display_dispatch_pending(struct wl_display *d) {
    if (!d) return -1;
    if (d->err) return -1;
    return dispatch_pending(d);
}

/* ======================================================================
 * The connection
 * ====================================================================== */
struct wl_display *wl_display_connect(const char *name) {
    if (!name || !*name) name = getenv("WAYLAND_DISPLAY");
    if (!name || !*name) name = "wayland-0";

    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (name[0] == '/') {
        if (snprintf(path, sizeof path, "%s", name) >= (int)sizeof path) return NULL;
    } else {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        if (!dir || !*dir) {
            errno = ENOENT;
            return NULL;
        }
        if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }

    struct wl_display *d = calloc(1, sizeof *d);
    if (!d) {
        close(fd);
        return NULL;
    }
    d->fd = fd;
    d->next_id = 2; /* 1 is the display itself */
    d->base.id = 1;
    d->base.version = 1;
    d->base.dpy = d;
    extern const struct wl_interface wl_display_interface;
    d->base.iface = &wl_display_interface;
    if (!objs_reserve(d, 2) || !in_room(d, AW_WL_IN_INITIAL)) {
        free(d->objs);
        free(d->in);
        free(d);
        close(fd);
        return NULL;
    }
    d->objs[1] = &d->base;
    return d;
}

void wl_display_disconnect(struct wl_display *d) {
    if (!d) return;
    for (int i = 0; i < d->out_nfds; i++) close(d->out_fds[i]);
    for (int i = 0; i < d->r_nfds; i++) close(d->r_fds[i]);
    for (size_t i = 0; i < d->nobjs; i++) {
        if (d->objs[i] && d->objs[i] != &d->base) {
            free(d->objs[i]->listener);
            free(d->objs[i]);
        }
    }
    for (int i = 0; i < d->nsrv; i++) {
        free(d->srv[i].p->listener);
        free(d->srv[i].p);
    }
    free(d->objs);
    free(d->out);
    free(d->in);
    if (d->fd >= 0) close(d->fd);
    free(d);
}

int wl_display_get_fd(struct wl_display *d) { return d ? d->fd : -1; }

int wl_display_get_error(struct wl_display *d) {
    if (!d) return -1;
    if (d->err) errno = d->err;
    return d->err;
}

/* The reason a protocol error carried, for a diagnostic. */
const char *aw_wl_display_error_text(struct wl_display *d) { return d ? d->err_msg : ""; }

int wl_display_flush(struct wl_display *d) {
    if (!d) return -1;
    if (d->err) return -1;
    size_t done = 0;
    while (done < d->outn) {
        struct iovec iov;
        iov.iov_base = d->out + done;
        iov.iov_len = d->outn - done;
        struct msghdr msg;
        memset(&msg, 0, sizeof msg);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        union {
            char buf[CMSG_SPACE(sizeof(int) * AW_WL_MAX_FDS)];
            struct cmsghdr align;
        } ctrl;
        if (d->out_nfds > 0) {
            memset(&ctrl, 0, sizeof ctrl);
            msg.msg_control = ctrl.buf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)d->out_nfds);
            struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)d->out_nfds);
            memcpy(CMSG_DATA(c), d->out_fds, sizeof(int) * (size_t)d->out_nfds);
        }
        ssize_t n = sendmsg(d->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; /* the socket is full; try later */
            if (errno == EINTR) continue;
            display_fail(d, EPIPE);
            return -1;
        }
        /* The descriptors travelled with the bytes that were written, and the kernel holds its own
         * copies, so ours are done with -- whether the whole buffer went out or only part of it. */
        for (int i = 0; i < d->out_nfds; i++) close(d->out_fds[i]);
        d->out_nfds = 0;
        done += (size_t)n;
    }
    if (done) {
        memmove(d->out, d->out + done, d->outn - done);
        d->outn -= done;
    }
    return d->outn ? 0 : 1;
}

int wl_display_prepare_read(struct wl_display *d) {
    if (!d) return -1;
    if (d->err) return -1;
    /* Mirrors libwayland: refuse when there is already a complete message buffered, so the caller
     * dispatches that instead of sleeping on a socket that has nothing new. */
    if (d->inn >= 8 && d->inn >= (size_t)(rd32(d->in + 4) >> 16)) return -1;
    d->read_prepared = 1;
    return 0;
}

void wl_display_cancel_read(struct wl_display *d) {
    if (d) d->read_prepared = 0;
}

int wl_display_read_events(struct wl_display *d) {
    if (!d) return -1;
    d->read_prepared = 0;
    if (d->err) return -1;
    if (!in_room(d, 4096)) {
        display_fail(d, ENOMEM);
        return -1;
    }
    struct iovec iov;
    iov.iov_base = d->in + d->inn;
    iov.iov_len = d->incap - d->inn;
    struct msghdr msg;
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int) * AW_WL_MAX_FDS)];
        struct cmsghdr align;
    } ctrl;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof ctrl.buf;

    ssize_t n = recvmsg(d->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        display_fail(d, EPIPE);
        return -1;
    }
    if (n == 0) { /* the compositor closed the connection */
        display_fail(d, EPIPE);
        return -1;
    }
    d->inn += (size_t)n;
    if (msg.msg_flags & MSG_CTRUNC) {
        display_fail(d, EPROTO);
        return -1;
    }
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *fds = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; i++) {
            if (d->r_nfds < AW_WL_MAX_FDS) d->r_fds[d->r_nfds++] = fds[i];
            else close(fds[i]);
        }
    }
    return 0;
}

int wl_display_dispatch(struct wl_display *d) {
    if (!d) return -1;
    for (;;) {
        if (d->err) return -1;
        int n = dispatch_pending(d);
        if (n) return n;
        if (n < 0) return -1;
        d->read_prepared = 1;
        struct pollfd pf = {d->fd, POLLIN, 0};
        int r = poll(&pf, 1, -1);
        if (r < 0) {
            if (errno == EINTR) {
                d->read_prepared = 0;
                continue;
            }
            d->read_prepared = 0;
            return -1;
        }
        if (wl_display_read_events(d) < 0) return -1;
    }
}

/* ======================================================================
 * Proxies
 * ====================================================================== */
int wl_proxy_add_listener(struct wl_proxy *p, void (**implementation)(void), void *data) {
    if (!p || !p->iface || !implementation) return -1;
    size_t n = (size_t)p->iface->event_count;
    void **copy = n ? malloc(n * sizeof *copy) : NULL;
    if (n && !copy) return -1;
    if (n) memcpy(copy, implementation, n * sizeof *copy);
    free(p->listener);
    p->listener = copy;
    p->user_data = data;
    return 0;
}

void wl_proxy_destroy(struct wl_proxy *p) {
    if (!p || p->dead) return;
    struct wl_display *d = p->dpy;
    if (!d || p == &d->base) return;
    /* The id is not handed back for reuse: a request already in the outgoing buffer still names it,
     * and a compositor is free to answer until it has processed that request.  Client ids are 32
     * bits wide, so a program would have to create objects without pause for hours to run out. */
    obj_detach(d, p);
    p->dead = 1;
    free(p->listener);
    free(p);
}

/* Wait until the compositor has handled every request sent so far.  Unlike the bounded handshake in
 * runtime/wayland.c (which has a timeout), this one waits: it is the "and now everything before this
 * has taken effect" primitive, and a caller that needs a bound builds its own (setup_roundtrip). */
static void roundtrip_done(void *data, struct wl_callback *cb, uint32_t t) {
    (void)t;
    wl_callback_destroy(cb);
    *(int *)data = 1;
}

int wl_display_roundtrip(struct wl_display *d) {
    if (!d) return -1;
    int done = 0;
    struct wl_callback *cb = wl_display_sync(d);
    if (!cb) return -1;
    static const struct wl_callback_listener listener = {.done = roundtrip_done};
    wl_callback_add_listener(cb, &listener, &done);
    wl_display_flush(d);
    while (!done) {
        if (wl_display_dispatch(d) < 0) return -1;
    }
    return 0;
}

uint32_t wl_proxy_get_version(struct wl_proxy *p) { return p ? p->version : 0; }
uint32_t wl_proxy_get_id(struct wl_proxy *p) { return p ? p->id : 0; }
void *wl_proxy_get_user_data(struct wl_proxy *p) { return p ? p->user_data : NULL; }
void wl_proxy_set_user_data(struct wl_proxy *p, void *data) {
    if (p) p->user_data = data;
}
