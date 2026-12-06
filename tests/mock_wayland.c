/* A deliberately small Wayland compositor used by tests/wayland.sh.
 *
 * Why this exists: the Wayland backend cannot be exercised by a normal window manager, because a test
 * must be able to (a) place windows deterministically, (b) send pointer and keyboard events on cue,
 * and (c) observe what the client actually committed.  A real compositor offers no such hooks and
 * screenshots are not usable in CI.  This server implements just enough of the protocol for anywin:
 *
 *   globals: wl_compositor, wl_shm, wl_seat (pointer+keyboard), wl_output,
 *            xdg_wm_base, wp_cursor_shape_manager_v1
 *
 * and it never draws anything.  Instead it *records* the interesting client requests (surface
 * attach/damage/commit, xdg_toplevel title/app_id, cursor shape) and answers with scripted events: a
 * configure as soon as a surface gets a role, then pointer and keyboard events when the test asks for
 * them through stdin commands.
 *
 * Command protocol on stdin (one per line, replies on stdout):
 *   ready                    -> "OK <width> <height>"
 *   pointer ENTER x y        -> wl_pointer.enter
 *   pointer MOVE x y         -> wl_pointer.motion
 *   pointer BUTTON b press   -> wl_pointer.button (b: 1 left, 2 middle, 3 right)
 *   pointer WHEEL v          -> wl_pointer.axis (v in 15-unit steps, negative = up)
 *   kbd-enter                -> wl_keyboard.enter (gives the client focus)
 *   key <evdev> press        -> wl_keyboard.key
 *   mods d l lk g            -> wl_keyboard.modifiers
 *   title | appid | cursor   -> recorded client state
 *   frame                    -> "FRAME fullscreen=N maximized=N set=N unset=N" (plat_window_set_frame)
 *   commit                   -> "OK <attaches> <damages>"
 *   buffer                   -> "OK <w> <h> <checksum>" of the last committed shm buffer
 *   quit                     -> exit
 *
 * Everything is single-threaded: client requests and test commands both arrive on the event loop, so
 * the ordering is deterministic.
 */
#include <stdarg.h>
#include <stdio.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include <wayland-server.h>
#include "xdg_shell_server.h"
#include "cursor_shape_server.h"
#include "pointer_constraints_server.h"

/* ===================== recording state ===================== */
static struct {
    struct wl_display *dpy;
    struct wl_event_loop *loop;

    struct wl_resource *pointer;
    struct wl_resource *keyboard;
    struct wl_resource *toplevel_surface; /* wl_surface resource that became an xdg_toplevel */
    struct wl_resource *xdg_surface;

    char title[256];
    char app_id[256];
    int cursor_shape;
    int cursor_set;        /* wl_pointer.set_cursor requests seen (hiding the cursor) */
    int fullscreen;        /* last xdg_toplevel set/unset_fullscreen (plat_window_set_frame) */
    int maximized;         /* last xdg_toplevel set/unset_maximized */
    int fs_set, fs_unset;  /* how many times each arrived (counted so a test need not race) */

    int attaches, damages, commits, releases;
    int configures;        /* xdg_surface.configure events sent (one per handshake round) */
    int handshakes;        /* handshake rounds on every surface, alive or gone */
    int early_buffers;     /* buffers attached with no configure after an unmap, alive or gone */
    int holding;           /* "hold on": do not release buffers, so the client runs out of them */
    int destroyed_in_use;
    struct wl_resource *in_use[16];
    int n_in_use;
    struct wl_resource *seen_bufs[16];
    int nseen_bufs;
    int32_t buf_w, buf_h;
    uint32_t buf_sum;
    uint32_t buf_sum_corner; /* a region that a partial repaint never touches */
    int buf_seen;
    int buf_white;         /* the last committed buffer is entirely white (the stashed-frame check) */

    uint32_t serial;
    int configured;
    int32_t px, py;
    int selection_owned;
    struct wl_resource *data_device; /* the client's wl_data_device, for offering it a selection */
    struct wl_resource *client_source; /* the wl_data_source the client last handed us */
    int cfg_w, cfg_h;      /* toplevel configure size: 0x0 = client decides */
    struct wl_resource *toplevel;
    struct wl_resource *popup;   /* the last xdg_popup a client created */
    struct wl_resource *seat;    /* the client's wl_seat, so the test can change its capabilities */
    /* Pointer constraints.  Confinement is what ClipCursor turns into on Wayland.  The mock records
     * which surface each request named and how many of each kind arrived, so the test can tell a
     * confine_pointer from a lock_pointer and prove the request was aimed at the right window. */
    struct wl_resource *constraint;      /* the zwp_confined_pointer_v1 the client holds */
    int confines, locks, constraint_destroys;
    int confined_events;                 /* "confined" events we sent */
    int unconfined_sent;                 /* "unconfined" events we sent */
    /* Whether the *most recent* confine request named this client's toplevel surface and its own
     * pointer.  Recorded when the request arrives: asking later which surface is "the" toplevel would
     * compare against whichever window the client has created since, which is a race, not a check. */
    int last_surf_ok, last_ptr_ok;
    int confines_ok;                     /* confine requests that named a window surface + our pointer */
    int confines_bad;                    /* ... and those that did not */
} S;

static uint32_t next_serial(void) {
    S.serial++;
    if (!S.serial) S.serial++;
    return S.serial;
}

static void reply(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

/* ===================== wl_output ===================== */
static void output_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wl_output_interface output_impl = {.release = output_release};

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_output_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &output_impl, NULL, NULL);
    /* geometry: x, y, physical mm, subpixel, make, model, transform */
    /* ANYWIN_MOCK_TRANSFORM rotates the output (1 = 90 degrees).  A compositor reports the *hardware*
     * mode and the transform separately, so a 1024x768 panel turned on its side presents 768x1024 and
     * a backend that ignores the transform reports the desktop the wrong way round. */
    int32_t tf = WL_OUTPUT_TRANSFORM_NORMAL;
    const char *tfenv = getenv("ANYWIN_MOCK_TRANSFORM");
    if (tfenv) tf = (int32_t)atoi(tfenv);
    wl_output_send_geometry(r, 0, 0, 300, 200, WL_OUTPUT_SUBPIXEL_UNKNOWN, "anywin", "mock", tf);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, 1024, 768, 60000);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(r, 1);
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION) wl_output_send_name(r, "MOCK-1");
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
        wl_output_send_description(r, "anywin mock output");
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(r);
}

/* ===================== wl_surface ===================== */
struct surface {
    struct wl_resource *res;
    struct wl_resource *pending_buffer, *current_buffer;
    int pending_attach;
    /* xdg-shell state, per surface.  A single global flag made the first popup created after a
     * top-level inherit the top-level's "already configured", so the popup's initial commit was never
     * answered and a test could see a popup "work" without it ever having been mapped. */
    int configured;        /* an xdg_surface.configure was sent for this surface */
    int acked;             /* the client acknowledged it (xdg_surface.ack_configure) */
    int committed_since;   /* the client committed after the role was set up (initial commit done) */
    struct wl_resource *xdg; /* its xdg_surface, once a role was requested */
    struct buflistener *listeners; /* destroy-listeners this surface installed on buffers */
    /* A top-level that is unmapped and shown again must repeat the handshake: a commit with no
     * buffer, then the compositor's configure, then a buffer.  Counting the rounds is how the test
     * tells a correct remap from one that attaches a buffer to a surface it never reconfigured. */
    int handshakes;
    int unmapped;                /* the client attached NULL (hid the surface) */
    int buffer_before_configure; /* a buffer arrived without a new configure after an unmap */
};

static void buf_listeners_detach(struct surface *s);

/* Every surface the mock created, so a query can walk them (the buffer listeners are per-buffer, and
 * the client's resource lists are not exposed for iteration). */
#define MAX_SURFACES 64
static struct surface *g_surfaces[MAX_SURFACES];
static int g_nsurfaces;

static void in_use_add(struct wl_resource *b) {
    for (int i = 0; i < S.n_in_use; i++)
        if (S.in_use[i] == b) return;
    if (S.n_in_use < (int)(sizeof S.in_use / sizeof S.in_use[0])) S.in_use[S.n_in_use++] = b;
}
static void in_use_del(struct wl_resource *b) {
    for (int i = 0; i < S.n_in_use; i++)
        if (S.in_use[i] == b) {
            S.in_use[i] = S.in_use[--S.n_in_use];
            return;
        }
}

/* wl_listener has no user-data field, so the surface pointer travels in a small wrapper.  The
 * listener is linked on the buffer's destroy list, so it outlives the surface unless it is removed
 * first: the backend destroys a painted surface before it destroys the buffers, and buf_destroyed()
 * would then read freed memory.  Every surface keeps its own listeners and removes them in
 * surface_free(), which is why the wrapper is on a list the surface owns. */
struct buflistener {
    struct wl_listener l;
    struct surface *surface;
    struct buflistener *next, *prev; /* doubly linked, because the buffer's own destroy callback
                                      * frees this node and must unlink it from the surface too */
};

struct surface;

/* Unlinks and frees one node; safe to call for any node still in the list. */
static void buf_listener_drop(struct buflistener *bl) {
    if (bl->prev) bl->prev->next = bl->next;
    else if (bl->surface) bl->surface->listeners = bl->next;
    if (bl->next) bl->next->prev = bl->prev;
    free(bl);
}

static void buf_destroyed(struct wl_listener *l, void *data) {
    /* The client destroyed a buffer resource.  If the compositor is still displaying it, its storage
     * may be freed while still being read: that is exactly the bug this listener exists to catch. */
    struct buflistener *bl = (struct buflistener *)l;
    struct wl_resource *buf = data;
    for (int i = 0; i < S.n_in_use; i++)
        if (S.in_use[i] == buf) S.destroyed_in_use++;
    in_use_del(buf);
    /* forget it, so the mock does not send a release to a destroyed resource later (that would crash
     * the compositor instead of letting the test report the violation) */
    if (bl->surface && bl->surface->current_buffer == buf) bl->surface->current_buffer = NULL;
    /* libwayland already unlinked the listener; only the surface's own list still holds it. */
    buf_listener_drop(bl);
}

static void surface_destroy_req(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void record_buffer(struct wl_resource *buf) {
    if (!buf) {
        S.buf_seen = 0;
        return;
    }
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buf);
    if (!shm) return;
    int32_t w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
    int32_t stride = wl_shm_buffer_get_stride(shm);
    void *data = wl_shm_buffer_get_data(shm);
    wl_shm_buffer_begin_access(shm);
    uint32_t sum = 0;
    int white = 1;
    for (int32_t y = 0; y < h; y++) {
        const uint32_t *row = (const uint32_t *)((const char *)data + (size_t)y * (size_t)stride);
        for (int32_t x = 0; x < w; x++) {
            sum = sum * 31u + row[x];
            if (row[x] != 0x00ffffff) white = 0;
        }
    }
    /* Also checksum the far corner (everything outside the 20,20-60,50 dirty rect the harness uses).
     * A backend that fills only the dirty rectangle leaves this zero. */
    uint32_t corner = 0;
    for (int32_t y = h / 2; y < h; y++) {
        const uint32_t *row = (const uint32_t *)((const char *)data + (size_t)y * (size_t)stride);
        for (int32_t x = w / 2; x < w; x++) corner = corner * 31u + row[x];
    }
    wl_shm_buffer_end_access(shm);
    S.buf_w = w;
    S.buf_h = h;
    S.buf_sum = sum;
    S.buf_sum_corner = corner;
    S.buf_seen = 1;
    S.buf_white = white;
}

static void surface_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buffer,
                           int32_t x, int32_t y) {
    (void)c;
    (void)x;
    (void)y;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    /* xdg-shell: "A newly-unmapped surface is considered to have met condition (1) out of the 3
     * required conditions for mapping a surface if its role surface has not been destroyed, i.e. the
     * client must perform the initial commit again before attaching a buffer."  An attach of NULL is
     * an unmap, so the surface is no longer configured: the next buffer needs a fresh handshake.  A
     * backend that keeps `configured` set across a hide attaches a buffer to an unmapped surface,
     * which a strict compositor rejects. */
    if (!buffer && s->configured && s->current_buffer) {
        s->configured = 0;
        s->acked = 0;
        s->unmapped = 1;
    }
    if (buffer && s->unmapped) {
        s->unmapped = 0;
        if (!s->configured) {
            s->buffer_before_configure++;
            S.early_buffers++;
        }
    }
    s->pending_buffer = buffer;
    s->pending_attach = 1;
    S.attaches++;
    if (buffer) {
        /* a wl_listener link can only be on one list, so each buffer needs its own; it is released by
         * buf_destroyed when the resource goes away */
        struct buflistener *dl = calloc(1, sizeof *dl);
        if (dl) {
            dl->l.notify = buf_destroyed;
            dl->surface = s; /* the surface that attached it, so its current_buffer can be cleared */
            dl->prev = NULL;
            dl->next = s->listeners;
            if (s->listeners) s->listeners->prev = dl;
            s->listeners = dl;
            wl_resource_add_destroy_listener(buffer, &dl->l);
        }
    }
}

static void surface_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                           int32_t h) {
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    S.damages++;
}

static void surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
    if (!cb) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_callback_send_done(cb, 0);
    wl_resource_destroy(cb);
}

static void surface_set_opaque_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c;
    (void)r;
    (void)reg;
}
static void surface_set_input_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c;
    (void)r;
    (void)reg;
}

static void note_buffer(struct wl_resource *b) {
    for (int i = 0; i < S.nseen_bufs; i++)
        if (S.seen_bufs[i] == b) return;
    if (S.nseen_bufs < (int)(sizeof S.seen_bufs / sizeof S.seen_bufs[0]))
        S.seen_bufs[S.nseen_bufs++] = b;
}

static void surface_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    S.commits++;
    /* A surface with an xdg role must not attach a buffer before it has acknowledged a configure
     * (that includes the very first one); a real compositor raises a protocol error there, and the
     * check has to see the attachment before the promotion block below clears it.  A plain surface
     * with no role may commit buffers freely. */
    int had_buffer = s && s->pending_attach && s->pending_buffer != NULL;
    if (had_buffer && s->xdg && !s->acked) {
        fprintf(stderr, "mock: buffer committed before ack_configure on surface %p\n", (void *)s->res);
        wl_resource_post_error(s->res, 2 /* invalid_surface_state */,
                               "buffer attached before ack_configure");
        return;
    }
    if (s && s->pending_attach) {
        /* A compositor releases a buffer once it has finished reading it.  Doing that here (instead of
         * never) is what lets the client recycle buffers, and it is also the only way the test can see
         * whether the client destroys memory the compositor may still be using. */
        if (s->current_buffer && s->current_buffer != s->pending_buffer) {
            if (!S.holding) {
                wl_buffer_send_release(s->current_buffer);
                in_use_del(s->current_buffer);
                S.releases++;
            }
            /* while holding, the old buffer stays "in use": the client cannot reuse it, which is how
             * the test drives the backend into the "every buffer is busy" path */
        }
        s->current_buffer = s->pending_buffer;
        s->pending_attach = 0;
        if (s->current_buffer) {
            note_buffer(s->current_buffer);
            in_use_add(s->current_buffer);
        }
        record_buffer(s->current_buffer);
    }
    /* xdg-shell: the client commits without a buffer after setting up the role, the compositor answers
     * with a configure, and only then may a buffer be attached.  Tracked per surface so a popup gets
     * its own handshake instead of inheriting the top-level's. */
    if (s && !s->configured && s->xdg) {
        s->configured = 1;
        s->committed_since = 1;
        s->handshakes++;
        S.handshakes++;
        S.configures++;
        xdg_surface_send_configure(s->xdg, next_serial());
        wl_display_flush_clients(S.dpy);
    }
}

static void surface_set_buffer_transform(struct wl_client *c, struct wl_resource *r, int32_t t) {
    (void)c;
    (void)r;
    (void)t;
}
static void surface_set_buffer_scale(struct wl_client *c, struct wl_resource *r, int32_t sc) {
    (void)c;
    (void)r;
    (void)sc;
}
static void surface_damage_buffer(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                                  int32_t w, int32_t h) {
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    S.damages++;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy_req,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
};

/* Removes every destroy-listener this surface installed on a buffer.  Called when the surface goes
 * away, and when a new buffer replaces the old one (the old listener has nothing left to report). */
static void buf_listeners_detach(struct surface *s) {
    struct buflistener *bl = s->listeners;
    s->listeners = NULL;
    while (bl) {
        struct buflistener *next = bl->next;
        /* The listener may still be linked on a buffer that is alive: take it off that list first,
         * or the buffer would notify a freed node when it is finally destroyed. */
        wl_list_remove(&bl->l.link);
        free(bl);
        bl = next;
    }
}

static void surface_free(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (s) {
        buf_listeners_detach(s);
        for (int i = 0; i < g_nsurfaces; i++)
            if (g_surfaces[i] == s) {
                g_surfaces[i] = g_surfaces[--g_nsurfaces];
                break;
            }
    }
    /* destroying the surface drops the compositor's reference to the buffer it was showing, so the
     * buffer is no longer in use and the client may destroy it */
    if (s && s->current_buffer) in_use_del(s->current_buffer);
    free(s);
}

/* ===================== wl_region ===================== */
static void region_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                       int32_t h) {
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void region_subtract(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                            int32_t h) {
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static const struct wl_region_interface region_impl = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

/* ===================== wl_compositor ===================== */
static void comp_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *surf =
        wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    if (!surf) {
        wl_client_post_no_memory(c);
        return;
    }
    struct surface *s = calloc(1, sizeof *s);
    if (!s) {
        wl_resource_destroy(surf);
        wl_client_post_no_memory(c);
        return;
    }
    s->res = surf;
    if (g_nsurfaces < MAX_SURFACES) g_surfaces[g_nsurfaces++] = s;
    wl_resource_set_implementation(surf, &surface_impl, s, surface_free);
}

static void comp_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *reg =
        wl_resource_create(c, &wl_region_interface, wl_resource_get_version(r), id);
    if (!reg) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(reg, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = comp_create_surface,
    .create_region = comp_create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &compositor_impl, NULL, NULL);
}

/* ===================== xdg_surface / xdg_toplevel ===================== */
static void xs_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void xs_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id);
/* Minimal xdg_popup implementation: the interface has no optional requests for the client, and a
 * resource with no implementation makes the server abort the client's connection ("Implementation of
 * resource ... is NULL") the moment it sends grab().  Menus and drop lists need this to work. */
static void xp_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void xp_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial) {
    (void)c; (void)r; (void)seat; (void)serial;
}
static void xp_reposition(struct wl_client *c, struct wl_resource *r, struct wl_resource *pos,
                          uint32_t token) {
    (void)c; (void)r; (void)pos; (void)token;
    /* A real compositor answers a reposition with xdg_popup.repositioned once it applied it. */
    xdg_popup_send_repositioned(r, token);
}
static const struct xdg_popup_interface xp_impl = {
    .destroy = xp_destroy,
    .grab = xp_grab,
    .reposition = xp_reposition,
};
static void xs_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                         struct wl_resource *parent, struct wl_resource *positioner) {
    (void)r;
    (void)parent;
    (void)positioner;
    struct wl_resource *p = wl_resource_create(c, &xdg_popup_interface, 6, id);
    if (!p) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(p, &xp_impl, NULL, NULL);
    S.popup = p;
}
static void xs_set_window_geometry(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                                   int32_t w, int32_t h) {
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
/* The struct surface an xdg_surface resource belongs to (its user data is the wl_surface resource). */
static struct surface *xs_surface(struct wl_resource *xs) {
    struct wl_resource *surf = wl_resource_get_user_data(xs);
    return surf ? wl_resource_get_user_data(surf) : NULL;
}

static void xs_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c;
    (void)serial;
    struct surface *s = xs_surface(r);
    if (s) s->acked = 1;
}

static const struct xdg_surface_interface xs_impl = {
    .destroy = xs_destroy,
    .get_toplevel = xs_get_toplevel,
    .get_popup = xs_get_popup,
    .set_window_geometry = xs_set_window_geometry,
    .ack_configure = xs_ack_configure,
};

/* xdg_toplevel */
static void tl_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) {
    (void)c;
    (void)r;
    (void)p;
}
static void tl_set_title(struct wl_client *c, struct wl_resource *r, const char *title) {
    (void)c;
    (void)r;
    snprintf(S.title, sizeof S.title, "%s", title ? title : "");
}
static void tl_set_app_id(struct wl_client *c, struct wl_resource *r, const char *app_id) {
    (void)c;
    (void)r;
    snprintf(S.app_id, sizeof S.app_id, "%s", app_id ? app_id : "");
}
static void tl_show_window_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                                uint32_t serial, int32_t x, int32_t y) {
    (void)c;
    (void)r;
    (void)seat;
    (void)serial;
    (void)x;
    (void)y;
}
static void tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                    uint32_t serial) {
    (void)c;
    (void)r;
    (void)seat;
    (void)serial;
}
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                      uint32_t serial, uint32_t edges) {
    (void)c;
    (void)r;
    (void)seat;
    (void)serial;
    (void)edges;
}
static void tl_set_max_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    (void)r;
    (void)w;
    (void)h;
}
static void tl_set_min_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    (void)r;
    (void)w;
    (void)h;
}
static void tl_set_maximized(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    (void)r;
    S.maximized = 1;
}
static void tl_unset_maximized(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    (void)r;
    S.maximized = 0;
}
static void tl_set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *out) {
    (void)c;
    (void)r;
    (void)out;
    S.fullscreen = 1;
    S.fs_set++;
}
static void tl_unset_fullscreen(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    (void)r;
    S.fullscreen = 0;
    S.fs_unset++;
}
static void tl_set_minimized(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    (void)r;
}

static const struct xdg_toplevel_interface tl_impl = {
    .destroy = tl_destroy,
    .set_parent = tl_set_parent,
    .set_title = tl_set_title,
    .set_app_id = tl_set_app_id,
    .show_window_menu = tl_show_window_menu,
    .move = tl_move,
    .resize = tl_resize,
    .set_max_size = tl_set_max_size,
    .set_min_size = tl_set_min_size,
    .set_maximized = tl_set_maximized,
    .unset_maximized = tl_unset_maximized,
    .set_fullscreen = tl_set_fullscreen,
    .unset_fullscreen = tl_unset_fullscreen,
    .set_minimized = tl_set_minimized,
};

/* The client may exit (or destroy a window) at any time; the pointers we record must not dangle. */
/* clear_* replaced by watch_gone() above: a static listener cannot be on two resources' lists. */

static void tl_send_configure(struct wl_resource *tl) {
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *active = wl_array_add(&states, sizeof *active);
    if (active) *active = XDG_TOPLEVEL_STATE_ACTIVATED;
    /* 0x0 means "the client picks its size", which is what a normal (non-tiling) compositor sends
     * for a window that asked for a size.  tests/wayland.sh also sends an explicit size with the
     * "resize" command to check the backend follows the compositor. */
    xdg_toplevel_send_configure(tl, S.cfg_w, S.cfg_h, &states);
    wl_array_release(&states);
}

/* A wl_listener has a single list link, so it can be on exactly one destroy list at a time.  The
 * previous version used one static listener for every toplevel: creating a second window re-linked it
 * onto the new resource, leaving the first resource's list pointing at a link that had moved -- a
 * corrupted list that libwayland walks on teardown.  One listener per resource, freed with it. */
struct gone_listener {
    struct wl_listener l;
    struct wl_resource **slot;
    struct wl_resource *expect;
};

static void clear_slot_on_destroy(struct wl_listener *l, void *data) {
    struct gone_listener *g = (struct gone_listener *)l;
    /* libwayland unlinks a destroy listener before notifying it, so the link is already off the list
     * here (and its prev/next are NULL): calling wl_list_remove() on it would dereference NULL. */
    if (g->slot && *g->slot == data) *g->slot = NULL;
    free(g);
}

static void watch_gone(struct wl_resource *res, struct wl_resource **slot) {
    struct gone_listener *g = calloc(1, sizeof *g);
    if (!g) return;
    g->l.notify = clear_slot_on_destroy;
    g->slot = slot;
    g->expect = res;
    wl_resource_add_destroy_listener(res, &g->l);
}

static void xs_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *tl = wl_resource_create(c, &xdg_toplevel_interface, 6, id);
    if (!tl) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(tl, &tl_impl, NULL, NULL);
    watch_gone(tl, &S.toplevel);
    S.toplevel = tl;
    S.toplevel_surface = wl_resource_get_user_data(r);
    if (S.toplevel_surface) watch_gone(S.toplevel_surface, &S.toplevel_surface);
    tl_send_configure(tl);
    /* tell the surface the configure is complete so it can ack and attach.  `configured` lives on the
     * surface: a global flag made every later surface (a popup, a second window) look configured. */
    struct surface *sf = xs_surface(r);
    if (sf) {
        sf->configured = 1;
        sf->committed_since = 1;
        sf->handshakes++;
        S.handshakes++;
    }
    xdg_surface_send_configure(r, next_serial());
    S.configured = 1;
}

static void xs_free(struct wl_resource *r) {
    if (S.xdg_surface == r) S.xdg_surface = NULL;
}

static void wm_base_get_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                    struct wl_resource *surface) {
    struct wl_resource *xs = wl_resource_create(c, &xdg_surface_interface, 6, id);
    if (!xs) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(xs, &xs_impl, surface, xs_free);
    S.xdg_surface = xs;
    {
        struct surface *sf = wl_resource_get_user_data(surface);
        if (sf) sf->xdg = xs;
    }
}

static void wm_base_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void positioner_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
#define POS_SETTER_ARGS(name, ...)                                                           \
    static void positioner_##name(struct wl_client *c, struct wl_resource *r, __VA_ARGS__) { \
        (void)c;                                                                             \
        (void)r;                                                                             \
    }
#define POS_SETTER(name)                                                                     \
    static void positioner_##name(struct wl_client *c, struct wl_resource *r) {              \
        (void)c;                                                                             \
        (void)r;                                                                             \
    }
POS_SETTER_ARGS(set_size, int32_t w, int32_t h)
POS_SETTER_ARGS(set_anchor_rect, int32_t x, int32_t y, int32_t w, int32_t h)
POS_SETTER_ARGS(set_anchor, uint32_t a)
POS_SETTER_ARGS(set_gravity, uint32_t g)
POS_SETTER_ARGS(set_constraint_adjustment, uint32_t a)
POS_SETTER_ARGS(set_offset, int32_t x, int32_t y)
POS_SETTER(set_reactive)
POS_SETTER_ARGS(set_parent_size, int32_t w, int32_t h)
POS_SETTER_ARGS(set_parent_configure, uint32_t serial)
#undef POS_SETTER_ARGS
#undef POS_SETTER

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = positioner_destroy,
    .set_size = positioner_set_size,
    .set_anchor_rect = positioner_set_anchor_rect,
    .set_anchor = positioner_set_anchor,
    .set_gravity = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_constraint_adjustment,
    .set_offset = positioner_set_offset,
    .set_reactive = positioner_set_reactive,
    .set_parent_size = positioner_set_parent_size,
    .set_parent_configure = positioner_set_parent_configure,
};

static void wm_base_create_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *p = wl_resource_create(c, &xdg_positioner_interface, 6, id);
    if (!p) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(p, &positioner_impl, NULL, NULL);
}

static void wm_base_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
    (void)c;
    (void)r;
    (void)serial;
}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &wm_base_impl, NULL, NULL);
}

/* ===================== keymap ===================== */
/* Compiles a keymap into the text form a compositor sends.  Returns malloc'd string or NULL when
 * xkbcommon has no rules on this machine.
 *
 * Two layouts, always.  A single-layout keymap cannot tell xkb_state_update_mask()'s three layout
 * arguments apart from the three modifier masks, so a backend that passes them in the wrong slots
 * still types correctly and the bug goes unnoticed (it did, until a review caught the 5-argument
 * declaration).  With us,ru the active group decides the character: KEY_A is "a" in group 0 and a
 * Cyrillic letter in group 1.  The test switches groups with the "mods" command and checks the text. */
#include <xkbcommon/xkbcommon.h>
static char *mock_keymap_string(void) {
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return NULL;
    static const struct xkb_rule_names names = {
        .rules = "evdev", .model = "pc105", .layout = "us,ru", .variant = "", .options = ""};
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) km = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    char *str = NULL;
    if (km) {
        str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return str;
}

/* ===================== wl_seat ===================== */
/* A client may send requests to the pointer and the keyboard, and libwayland aborts the connection
 * ("Implementation of resource ... is NULL") if the resource has no implementation at all.  Hiding the
 * cursor, for instance, is a plain wl_pointer.set_cursor, which a program that captures the mouse sends
 * routinely.  Every request here is a no-op: the mock injects events from its command fifo instead. */
static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t serial,
                           struct wl_resource *surface, int32_t hx, int32_t hy) {
    (void)c; (void)r; (void)serial; (void)surface; (void)hx; (void)hy;
    S.cursor_set++;
}
static void ptr_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    if (S.pointer == r) S.pointer = NULL;
    wl_resource_destroy(r);
}
static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = ptr_set_cursor,
    .release = ptr_release,
};

static void kbd_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    if (S.keyboard == r) S.keyboard = NULL;
    wl_resource_destroy(r);
}
static const struct wl_keyboard_interface keyboard_impl = {
    .release = kbd_release,
};

static void seat_get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *p = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
    if (!p) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(p, &pointer_impl, NULL, NULL);
    S.pointer = p;
}

static void seat_get_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *k =
        wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
    if (!k) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(k, &keyboard_impl, NULL, NULL);
    S.keyboard = k;
    /* A real compositor sends its keymap; the client turns it into text and VK_* through keys.c.
     * Build one with xkbcommon from the system rules so the test exercises the real path (typing
     * reaches an edit control as text).  If xkb data is missing, fall back to an empty keymap: the
     * backend must still report keys by evdev position. */
    char *map = mock_keymap_string();
    if (map) {
        size_t n = strlen(map) + 1;
        int fd = memfd_create("mock-keymap", MFD_CLOEXEC);
        if (fd >= 0) {
            if (write(fd, map, n) == (ssize_t)n)
                wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)n);
            close(fd);
        }
        free(map);
    } else {
        int fd = memfd_create("mock-keymap", MFD_CLOEXEC);
        if (fd >= 0) {
            wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, 0);
            close(fd);
        }
    }
}

static void seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *t = wl_resource_create(c, &wl_touch_interface, wl_resource_get_version(r), id);
    if (!t) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(t, NULL, NULL, NULL);
}

static void seat_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    S.seat = r;
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(r, "mock-seat");
}

/* ===================== wp_cursor_shape_manager_v1 ===================== */
static void csd_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void csd_set_shape(struct wl_client *c, struct wl_resource *r, uint32_t serial, uint32_t shape) {
    (void)c;
    (void)r;
    (void)serial;
    S.cursor_shape = (int)shape;
}

static const struct wp_cursor_shape_device_v1_interface csd_impl = {
    .destroy = csd_destroy,
    .set_shape = csd_set_shape,
};

static void cs_get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *pointer) {
    (void)pointer;
    struct wl_resource *d =
        wl_resource_create(c, &wp_cursor_shape_device_v1_interface, wl_resource_get_version(r), id);
    if (!d) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(d, &csd_impl, NULL, NULL);
}

static void cs_get_tablet_tool(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *tool) {
    (void)tool;
    struct wl_resource *d =
        wl_resource_create(c, &wp_cursor_shape_device_v1_interface, wl_resource_get_version(r), id);
    if (!d) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(d, NULL, NULL, NULL);
}

static void cs_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wp_cursor_shape_manager_v1_interface cursor_mgr_impl = {
    .destroy = cs_destroy,
    .get_pointer = cs_get_pointer,
    .get_tablet_tool_v2 = cs_get_tablet_tool,
};

static void bind_cursor_mgr(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r =
        wl_resource_create(client, &wp_cursor_shape_manager_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &cursor_mgr_impl, NULL, NULL);
}

/* ===================== zwp_pointer_constraints_v1 ===================== */
/* ClipCursor maps to confine_pointer on Wayland.  The mock keeps the object and records what was asked
 * so the test can check the request names the right surface, uses the confined flavour (not a lock,
 * which kills wl_pointer.motion), and that a oneshot confinement that the compositor drops is torn
 * down instead of being kept as a defunct proxy. */
static void cp_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    /* Counted, because destroying the object is how a client releases a confinement it no longer
     * wants -- and how it must release a oneshot one the compositor already dropped, since such an
     * object can never be reactivated. */
    S.constraint_destroys++;
    if (S.constraint == r) S.constraint = NULL;
    wl_resource_destroy(r);
}
static void cp_set_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region) {
    (void)c; (void)r; (void)region;
}
static const struct zwp_confined_pointer_v1_interface cp_impl = {
    .destroy = cp_destroy,
    .set_region = cp_set_region,
};

static void constraint_confine(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *surface, struct wl_resource *pointer,
                               struct wl_resource *region, uint32_t lifetime) {
    (void)region; (void)lifetime;
    S.confines++;
    /* The request must name a surface the client has given a window role to, and its own pointer.
     * Checking the surface's own state (rather than comparing against "the last toplevel") is what
     * makes this a property of the request instead of a race with whatever the client did next. */
    struct surface *sf = surface ? wl_resource_get_user_data(surface) : NULL;
    S.last_surf_ok = (sf != NULL && sf->xdg != NULL);
    S.last_ptr_ok = (pointer != NULL && pointer == S.pointer);
    if (S.last_surf_ok && S.last_ptr_ok) S.confines_ok++;
    else S.confines_bad++;
    struct wl_resource *cp =
        wl_resource_create(c, &zwp_confined_pointer_v1_interface, wl_resource_get_version(r), id);
    if (!cp) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(cp, &cp_impl, NULL, NULL);
    S.constraint = cp;
    /* A real compositor activates the confinement as soon as it deems the conditions met and sends
     * "confined".  Sending it here, not on request, is what makes the client's listener get exercised:
     * libwayland calls the slot unconditionally, so a NULL one is a crash, not a silent no-op. */
    zwp_confined_pointer_v1_send_confined(cp);
    S.confined_events++;
}
static void constraint_lock(struct wl_client *c, struct wl_resource *r, uint32_t id,
                            struct wl_resource *surface, struct wl_resource *pointer,
                            struct wl_resource *region, uint32_t lifetime) {
    (void)surface; (void)pointer; (void)region; (void)lifetime;
    /* lock_pointer is valid protocol, so a real compositor accepts it and the mistake is silent: the
     * pointer stops moving and, with no wp_relative_pointer in this backend, nothing arrives at all.
     * Accepting it here and counting it is what lets the test name the wrong request instead of
     * watching the client hang. */
    S.locks++;
    struct wl_resource *lp =
        wl_resource_create(c, &zwp_locked_pointer_v1_interface, wl_resource_get_version(r), id);
    if (!lp) wl_client_post_no_memory(c);
}
static void constraint_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    /* the manager itself, not a confinement */
    wl_resource_destroy(r);
}

static const struct zwp_pointer_constraints_v1_interface constraint_impl = {
    .destroy = constraint_destroy,
    .lock_pointer = constraint_lock,
    .confine_pointer = constraint_confine,
};

static void bind_constraints(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r =
        wl_resource_create(client, &zwp_pointer_constraints_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &constraint_impl, NULL, NULL);
}

/* ===================== wl_data_device_manager ===================== */
/* Enough of the clipboard protocol for the test: a data source, a data device, and an offer the mock
 * itself owns, so it can act as *another client* holding the clipboard (a text editor, say).

 * The offer is what the backend talks to when it pastes from somebody else's selection, and the mock
 * decides which types that offer advertises.  The "foreign" command hands the client a selection
 * whose type list starts with a type the backend must not pick (text/html), followed by the one it
 * should (UTF8_STRING).  A backend that caches a mime type globally asks for text/html and gets
 * nothing, or asks a *replacement* offer for the previous owner's type. */

/* What the mock's own offer hands out, and whether it has been asked for anything. */
static const char *FOREIGN_TEXT = "foreign clipboard text";
static char foreign_types[8][64];
static int foreign_ntypes;
static int foreign_receives;
static int foreign_asked_html;
/* A receiver that asks the client for its selection and then stops reading.  source_send() runs inside
 * display dispatch, so a blocking write to a peer that never drains would wedge the whole program: no
 * input, no repaint, no way out.  These hold the fd the client wrote into, so the test can see whether
 * it got all the text and whether anybody is still alive afterwards. */
static int paste_fd = -1;
static int paste_wfd = -1;   /* a dup of the write end: same open file description as the client's */
static int paste_requests;
static size_t paste_received;
static int paste_write_blocking = -1; /* O_NONBLOCK set on the write end? -1 = not seen yet */

/* An offer owned by the mock: it advertises foreign_types and writes FOREIGN_TEXT on receive. */
struct offer {
    struct wl_resource *res;
};
static void offer_accept(struct wl_client *c, struct wl_resource *r, uint32_t serial, const char *mime) {
    (void)c; (void)r; (void)serial;
    if (mime && !strcmp(mime, "text/html")) foreign_asked_html = 1;
}
static void offer_receive(struct wl_client *c, struct wl_resource *r, const char *mime, int32_t fd) {
    (void)c; (void)r;
    foreign_receives++;
    if (mime && !strcmp(mime, "text/html")) foreign_asked_html = 1;
    /* Only a type we advertised is honoured, which is what a real owner does: asking for another one
     * gets the fd closed with no data, and the client sees an empty paste. */
    int ok = 0;
    for (int i = 0; i < foreign_ntypes; i++)
        if (mime && !strcmp(mime, foreign_types[i])) ok = 1;
    if (ok && mime) {
        size_t n = strlen(FOREIGN_TEXT);
        ssize_t off = 0;
        while ((size_t)off < n) {
            ssize_t w = write(fd, FOREIGN_TEXT + off, n - (size_t)off);
            if (w <= 0) break;
            off += w;
        }
    }
    close(fd);
}
static void offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void offer_finish(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void offer_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t b) {
    (void)c; (void)r; (void)a; (void)b;
}
static const struct wl_data_offer_interface offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = offer_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

static void ddev_set_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                               uint32_t serial);

/* Counting the data sources the client created is how the test proves a copy makes a *new*
 * wl_data_source instead of reusing the old one (the protocol forbids it: "Attempting to reuse a
 * previously-used source may send a used_source error"). */
static int client_sources;
static int client_selections;

static void dsrc_offer(struct wl_client *c, struct wl_resource *r, const char *mime) {
    (void)c;
    (void)r;
    (void)mime;
}
static void dsrc_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}
static void dsrc_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t actions) {
    (void)c;
    (void)r;
    (void)actions;
}

static const struct wl_data_source_interface dsrc_impl = {
    .offer = dsrc_offer,
    .destroy = dsrc_destroy,
    .set_actions = dsrc_set_actions,
};

static void ddev_start_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                            struct wl_resource *origin, struct wl_resource *icon, uint32_t serial) {
    (void)c; (void)r; (void)src; (void)origin; (void)icon; (void)serial;
}
/* What a client does when it pastes: accept a type, then receive into a pipe it reads.  Here the
 * reading half is the test's job (command "paste-drain"), so that until it does, the pipe is full and
 * the client's write side has nowhere to put the rest of the text. */
static void mock_request_selection(void) {
    if (!S.client_source || !S.data_device) return;
    /* wl_data_source.send is the only way to ask a source for its data: the compositor calls it when a
     * *different* client pastes.  The mock stands in for that other client, so it sends the request to
     * the source resource directly, exactly as libwayland would on the owner's connection. */
    int p[2];
    if (pipe(p) != 0) return;
    /* Shrink the pipe to the kernel minimum.  A default pipe takes 64 kB, and with the loopback
     * write below that can finish in one go for a small payload; the point of the check is a receiver
     * that never reads, so the buffer has to be small enough that the text cannot fit in it. */
    /* The kernel caps a pipe at 1 MB, so the payload below can never fit: a blocking write cannot
     * finish and would wait for a reader that never reads. */
    fcntl(p[1], F_SETPIPE_SZ, 4096);
    /* keep the read end for the test; the client gets the write end */
    paste_fd = p[0];
    /* A dup of the write end shares its open file description with the client's fd, so the status
     * flags the client sets on it (O_NONBLOCK) are visible here.  That makes "did the backend make the
     * transfer non-blocking" an observable fact instead of a guess based on timing. */
    if (paste_wfd >= 0) close(paste_wfd);
    paste_wfd = dup(p[1]);
    wl_data_source_send_send(S.client_source, "text/plain;charset=utf-8", p[1]);
    close(p[1]);
    wl_display_flush_clients(S.dpy);
    /* An event *after* the send request.  The client reads its socket in order, so it reaches
     * wl_data_source.send first; if that send blocks on the undrained pipe, the event is never seen.
     * A client that abandons the transfer instead of waiting comes back to dispatch and gets it.  That
     * ordering is the evidence the test uses -- no timing assumption involved. */
    struct wl_resource *live = NULL;
    for (int i = 0; i < g_nsurfaces; i++)
        if (g_surfaces[i]->xdg && g_surfaces[i]->pending_buffer == NULL) { live = g_surfaces[i]->res; break; }
    if (!live)
        for (int i = 0; i < g_nsurfaces; i++)
            if (g_surfaces[i]->xdg) { live = g_surfaces[i]->res; break; }
    if (S.pointer && live) {
        wl_pointer_send_enter(S.pointer, next_serial(), live, wl_fixed_from_int(3), wl_fixed_from_int(3));
        wl_pointer_send_frame(S.pointer);
        wl_display_flush_clients(S.dpy);
    }
    paste_requests++;
}

static void ddev_set_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *src,
                               uint32_t serial) {
    (void)c; (void)r; (void)serial;
    S.selection_owned = src != NULL;
    client_selections++;
    /* A real compositor answers a second set_selection with the *same* source with a used_source
     * error.  Report it the way the compositor would, so a backend that reuses a source fails here
     * instead of only misbehaving against a strict compositor. */
    if (src) {
        S.client_source = src;
        if (wl_resource_get_user_data(src) != NULL) {
            fprintf(stderr, "mock: wl_data_source reused for a second set_selection\n");
            wl_resource_post_error(src, 0 /* used_source */, "source already used");
            return;
        }
        wl_resource_set_user_data(src, (void *)1);
    }
}
static void ddev_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static const struct wl_data_device_interface ddev_impl = {
    .start_drag = ddev_start_drag,
    .set_selection = ddev_set_selection,
    .release = ddev_release,
};

static void ddm_create_source(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *src =
        wl_resource_create(c, &wl_data_source_interface, wl_resource_get_version(r), id);
    if (!src) {
        wl_client_post_no_memory(c);
        return;
    }
    client_sources++;
    wl_resource_set_implementation(src, &dsrc_impl, NULL, NULL);
}
static void ddm_get_device(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *d =
        wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(r), id);
    if (!d) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(d, &ddev_impl, NULL, NULL);
    S.data_device = d;
}

static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_create_source,
    .get_data_device = ddm_get_device,
};

static void bind_ddm(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r =
        wl_resource_create(client, &wl_data_device_manager_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &ddm_impl, NULL, NULL);
}

/* ===================== stdin commands ===================== */
static int handle_line(char *line);

static int on_stdin(int fd, uint32_t mask, void *data) {
    (void)mask;
    (void)data;
    static char buf[4096];
    static size_t len;
    ssize_t n = read(fd, buf + len, sizeof buf - len - 1);
    if (n <= 0) {
        wl_display_terminate(S.dpy);
        return 0;
    }
    len += (size_t)n;
    buf[len] = 0;
    char *nl;
    while ((nl = strchr(buf, '\n'))) {
        *nl = 0;
        if (handle_line(buf) < 0) {
            wl_display_terminate(S.dpy);
            return 0;
        }
        memmove(buf, nl + 1, strlen(nl + 1) + 1);
        len = strlen(buf);
    }
    return 0;
}

static int handle_line(char *line) {
    char cmd[32] = "";
    int n = sscanf(line, "%31s", cmd);
    if (n < 1) return 0;

    if (!strcmp(cmd, "quit")) return -1;
    if (!strcmp(cmd, "popup-done")) {
        /* deliver xdg_popup.popup_done: the compositor dismissed the popup (click outside/Escape) */
        if (!S.popup) {
            reply("ERR no popup");
            return 0;
        }
        xdg_popup_send_popup_done(S.popup);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "popup-configure")) {
        if (!S.popup) {
            reply("ERR no popup");
            return 0;
        }
        xdg_popup_send_configure(S.popup, 10, 20, 180, 120);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "repeat-info")) {
        int rate = 0, delay = 0;
        if (sscanf(line, "%31s %d %d", cmd, &rate, &delay) != 3) {
            reply("ERR usage");
            return 0;
        }
        if (S.keyboard) wl_keyboard_send_repeat_info(S.keyboard, rate, delay);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "ready")) {
        reply("OK 1024 768");
        return 0;
    }
    if (!strcmp(cmd, "title")) {
        reply("%s", S.title[0] ? S.title : "NONE");
        return 0;
    }
    if (!strcmp(cmd, "appid")) {
        reply("%s", S.app_id[0] ? S.app_id : "NONE");
        return 0;
    }
    if (!strcmp(cmd, "cursor")) {
        if (S.cursor_shape) reply("OK %d", S.cursor_shape);
        else reply("NONE");
        return 0;
    }
    if (!strcmp(cmd, "selection")) {
        reply("%s", S.selection_owned ? "CLIENT" : "NONE");
        return 0;
    }
    if (!strcmp(cmd, "paste")) {
        /* Ask the client for its own selection, the way another application pasting would.  The read
         * end is kept (not drained) until "paste-drain", so a source that blocks on write hangs here. */
        mock_request_selection();
        reply("PASTE %d", paste_requests);
        return 0;
    }
    if (!strcmp(cmd, "paste-drain")) {
        /* Drain the text the client wrote and wait a bounded time for it to close its end.  The client
         * closes the fd on every path of source_send, so EOF here is exactly "the send returned".  A
         * client that blocks on the write never closes, and the wait expires with closed=0.
         * "<bytes> <closed>": bytes is what actually got through, closed proves it did not wedge. */
        char buf[8192];
        int closed = 0;
        /* Read the status flags first, then close our own dup of the write end: while it stays open the
         * pipe has a writer that is not the client, so read() never reports EOF and "the client closed
         * its end" could not be observed. */
        if (paste_wfd >= 0) {
            int fl = fcntl(paste_wfd, F_GETFL, 0);
            paste_write_blocking = (fl >= 0 && (fl & O_NONBLOCK)) ? 0 : 1;
            close(paste_wfd);
            paste_wfd = -1;
        }
        if (paste_fd >= 0) {
            int flags = fcntl(paste_fd, F_GETFL, 0);
            if (flags >= 0) fcntl(paste_fd, F_SETFL, flags | O_NONBLOCK);
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (;;) {
                ssize_t n = read(paste_fd, buf, sizeof buf);
                if (n > 0) {
                    paste_received += (size_t)n;
                    continue;
                }
                if (n == 0) { /* EOF: the client closed its end */
                    closed = 1;
                    break;
                }
                if (errno != EAGAIN && errno != EINTR) break;
                struct pollfd pf = {paste_fd, POLLIN, 0};
                clock_gettime(CLOCK_MONOTONIC, &t1);
                double elapsed = (double)(t1.tv_sec - t0.tv_sec) +
                                 (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
                if (elapsed > 5.0) break; /* blocked: the fd is still open and nothing more came */
                poll(&pf, 1, 50);
            }
            close(paste_fd);
            paste_fd = -1;
        }
        /* "<bytes> <closed> <blocking>": blocking=1 means the backend never put the fd in
         * non-blocking mode, so a receiver that stops reading would have wedged it. */
        reply("PASTE_DRAIN %zu %d %d", paste_received, closed, paste_write_blocking);
        return 0;
    }
    if (!strcmp(cmd, "foreign")) {
        /* Hand the client a selection owned by *somebody else* (the mock).  The type list starts with
         * text/html, which the backend must not pick, and only then offers the text types: a backend
         * that keeps one mime type in a global (or asks for the type it preferred last time) fails
         * here, while one that reads the offer's own list pastes the text. */
        /* Somebody else takes the clipboard.  A real compositor sends wl_data_source.cancelled to the
         * previous owner, which is what tells it that its text is no longer the selection.  Without
         * this the client is right to keep returning its own text (it still owns the selection as far
         * as it knows), so the mock has to do what a compositor does. */
        if (S.client_source) wl_data_source_send_cancelled(S.client_source);
        S.client_source = NULL;
        S.selection_owned = 0;
        foreign_ntypes = 0;
        snprintf(foreign_types[foreign_ntypes++], sizeof foreign_types[0], "%s", "text/html");
        snprintf(foreign_types[foreign_ntypes++], sizeof foreign_types[0], "%s", "text/plain;charset=utf-8");
        snprintf(foreign_types[foreign_ntypes++], sizeof foreign_types[0], "%s", "UTF8_STRING");
        if (!S.data_device) {
            reply("ERR no data device");
            return 0;
        }
        struct wl_resource *offer = wl_resource_create(
            wl_resource_get_client(S.data_device), &wl_data_offer_interface,
            wl_resource_get_version(S.data_device), 0);
        if (!offer) {
            reply("ERR no offer");
            return 0;
        }
        wl_resource_set_implementation(offer, &offer_impl, NULL, NULL);
        wl_data_device_send_data_offer(S.data_device, offer);
        for (int i = 0; i < foreign_ntypes; i++)
            wl_data_offer_send_offer(offer, foreign_types[i]);
        wl_data_device_send_selection(S.data_device, offer);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "foreign-drop")) {
        /* Somebody else takes the clipboard: the client's selection must be cancelled.  A real
         * compositor sends wl_data_source.cancelled; S.selection_owned must stop being CLIENT or the
         * test cannot tell that the backend noticed. */
        if (S.data_device) wl_data_device_send_selection(S.data_device, NULL);
        S.selection_owned = 0;
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "white")) {
        /* Is the last committed buffer entirely white?  The pending-paint check paints white only in
         * the frame that could not be submitted, so a white buffer means the stashed frame went out. */
        reply("WHITE %d (last %dx%d sum=%08x)", S.buf_white, S.buf_w, S.buf_h, S.buf_sum);
        return 0;
    }
    if (!strcmp(cmd, "hold")) {
        /* Stop releasing buffers.  The client has a small per-window pool, so after two more paints
         * every buffer is held and the backend has nowhere to put a frame.  That is the condition the
         * "paint survives a full buffer pool" check needs; the pixels must still end up on screen once
         * the compositor releases. */
        S.holding = 1;
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "release-all")) {
        /* Release everything the compositor holds, then resume normal releasing: the frame the backend
         * stashed must go out now, with nobody asking for it again. */
        S.holding = 0;
        for (int i = 0; i < S.n_in_use; i++) {
            wl_buffer_send_release(S.in_use[i]);
            S.releases++;
        }
        S.n_in_use = 0;
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "caps")) {
        /* "<pointer> <keyboard>": send wl_seat.capabilities to the client.  Withdrawing a capability is
         * what makes it destroy the corresponding device object, which is the release-vs-destroy
         * decision under test. */
        int wantp = 0, wantk = 0;
        if (sscanf(line, "%31s %d %d", cmd, &wantp, &wantk) < 3) {
            reply("ERR caps needs two numbers");
            return 0;
        }
        if (S.seat) {
            uint32_t caps = 0;
            if (wantp) caps |= WL_SEAT_CAPABILITY_POINTER;
            if (wantk) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
            wl_seat_send_capabilities(S.seat, caps);
            wl_display_flush_clients(S.dpy);
        }
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "constraint")) {
        /* "<confines> <locks> <destroys> <surface matches the toplevel> <pointer matches>"
         * The surface/pointer flags are what prove the request was aimed at this client's window with
         * this client's pointer, not at whatever happened to be pending. */
        reply("CONSTRAINT %d %d %d %d %d %d %d", S.confines, S.locks, S.constraint_destroys,
              S.confines_bad, S.confined_events, S.confines_ok,
              S.constraint != NULL);
        return 0;
    }
    if (!strcmp(cmd, "unconfine")) {
        /* The compositor drops the confinement on its own (alt-tab, a shell gesture).  A oneshot
         * constraint is defunct afterwards: the backend must destroy it, not keep a proxy that can
         * never be reactivated. */
        if (S.constraint) {
            zwp_confined_pointer_v1_send_unconfined(S.constraint);
            S.unconfined_sent++;
            wl_display_flush_clients(S.dpy);
        }
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "surfaces")) {
        /* "<configures sent> <handshake rounds> <buffers attached with no configure after an unmap>"
         * The last number must be 0: it is the remap handshake check.  A surface that was hidden and
         * shown again has to repeat the initial commit + configure before a buffer goes on it. */
        reply("SURFACES %d %d %d", S.configures, S.handshakes, S.early_buffers);
        return 0;
    }
    if (!strcmp(cmd, "sources")) {
        /* "<sources created> <set_selection calls> <receive calls> <asked_html>" -- used by the
         * clipboard checks: a fresh source per copy, and a foreign paste that asked for the type the
         * offering client actually advertised. */
        reply("SOURCES %d %d %d %d", client_sources, client_selections, foreign_receives,
              foreign_asked_html);
        return 0;
    }
    if (!strcmp(cmd, "close")) {
        if (S.toplevel) xdg_toplevel_send_close(S.toplevel);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "resize-storm")) {
        /* many configures back to back, the way a tiling compositor reacts to a layout change */
        int n = 0;
        sscanf(line, "%31s %d", cmd, &n);
        if (n < 1) n = 8;
        for (int i = 0; i < n; i++) {
            S.cfg_w = 300 + (i % 4) * 20;
            S.cfg_h = 220 + (i % 3) * 20;
            if (S.toplevel) tl_send_configure(S.toplevel);
            if (S.xdg_surface) xdg_surface_send_configure(S.xdg_surface, next_serial());
        }
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "resize")) {
        int w = 0, h = 0;
        sscanf(line, "%31s %d %d", cmd, &w, &h);
        S.cfg_w = w;
        S.cfg_h = h;
        if (S.toplevel) {
            /* tl_send_configure builds and releases its own states array */
            tl_send_configure(S.toplevel);
            if (S.xdg_surface) xdg_surface_send_configure(S.xdg_surface, next_serial());
            wl_display_flush_clients(S.dpy);
        }
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "bufstats")) {
        /* releases, distinct buffers, attaches, and buffers destroyed while displayed (must be 0).
         * The marker makes the reply findable even if earlier replies were never read. */
        reply("BUFSTATS %d %d %d %d", S.releases, S.nseen_bufs, S.attaches, S.destroyed_in_use);
        return 0;
    }
    if (!strcmp(cmd, "frame")) {
        /* xdg_toplevel state the client asked for: plat_window_set_frame / plat_window_maximize */
        reply("FRAME fullscreen=%d maximized=%d set=%d unset=%d", S.fullscreen, S.maximized,
              S.fs_set, S.fs_unset);
        return 0;
    }
    if (!strcmp(cmd, "commit")) {
        reply("OK %d %d", S.attaches, S.damages);
        return 0;
    }
    if (!strcmp(cmd, "buffer")) {
        if (S.buf_seen) reply("OK %d %d %08x %08x", S.buf_w, S.buf_h, S.buf_sum, S.buf_sum_corner);
        else reply("NONE");
        return 0;
    }
    if (!strcmp(cmd, "pointer")) {
        char what[24] = "";
        if (sscanf(line, "%31s %23s", cmd, what) != 2) {
            reply("ERR usage");
            return 0;
        }
        if (!S.pointer) {
            reply("ERR no pointer");
            return 0;
        }
        if (!strcmp(what, "ENTER") || !strcmp(what, "MOVE")) {
            int x = 0, y = 0;
            sscanf(line, "%31s %23s %d %d", cmd, what, &x, &y);
            S.px = x;
            S.py = y;
            if (!strcmp(what, "ENTER")) {
                if (S.toplevel_surface) {
                    wl_pointer_send_enter(S.pointer, next_serial(), S.toplevel_surface,
                                          wl_fixed_from_int(x), wl_fixed_from_int(y));
                }
            } else {
                wl_pointer_send_motion(S.pointer, 0, wl_fixed_from_int(x), wl_fixed_from_int(y));
            }
            wl_pointer_send_frame(S.pointer);
        } else if (!strcmp(what, "BUTTON")) {
            int b = 0;
            char st[16] = "";
            sscanf(line, "%31s %23s %d %15s", cmd, what, &b, st);
            uint32_t btn = b == 1 ? 0x110 : b == 2 ? 0x112 : b == 3 ? 0x111 : (uint32_t)b;
            wl_pointer_send_button(S.pointer, next_serial(), 0, btn,
                                   !strcmp(st, "release") ? WL_POINTER_BUTTON_STATE_RELEASED
                                                          : WL_POINTER_BUTTON_STATE_PRESSED);
            wl_pointer_send_frame(S.pointer);
        } else if (!strcmp(what, "WHEEL")) {
            int v = 0;
            sscanf(line, "%31s %23s %d", cmd, what, &v);
            wl_pointer_send_axis(S.pointer, 0, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(v));
            wl_pointer_send_frame(S.pointer);
        } else {
            reply("ERR what");
            return 0;
        }
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "kbd-enter")) {
        if (S.keyboard && S.toplevel_surface) {
            /* keys must be a real (possibly empty) array: a NULL here is a protocol error and the
             * compositor would disconnect the client */
            struct wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(S.keyboard, next_serial(), S.toplevel_surface, &keys);
            wl_array_release(&keys);
            wl_display_flush_clients(S.dpy);
        }
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "key")) {
        char what[24] = "", st[16] = "";
        if (sscanf(line, "%31s %23s %15s", cmd, what, st) != 3) {
            reply("ERR usage");
            return 0;
        }
        if (!S.keyboard) {
            reply("ERR no keyboard");
            return 0;
        }
        int ev = atoi(what);
        wl_keyboard_send_key(S.keyboard, next_serial(), 0, (uint32_t)ev,
                             !strcmp(st, "release") ? WL_KEYBOARD_KEY_STATE_RELEASED
                                                    : WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "burst")) {
        /* Type N copies of a key (press+release) plus pointer motion between them, without a flush per
         * event: this is how a real compositor delivers a fast burst, and it is what overflows a
         * client whose event queue is too small.  Used by the stress test. */
        char what[24] = "";
        int n = 0;
        if (sscanf(line, "%31s %23s %d", cmd, what, &n) != 3 || n < 1) {
            reply("ERR usage");
            return 0;
        }
        int ev = atoi(what);
        for (int i = 0; i < n; i++) {
            if (S.keyboard) {
                wl_keyboard_send_key(S.keyboard, next_serial(), (uint32_t)i, (uint32_t)ev,
                                     WL_KEYBOARD_KEY_STATE_PRESSED);
                wl_keyboard_send_key(S.keyboard, next_serial(), (uint32_t)i, (uint32_t)ev,
                                     WL_KEYBOARD_KEY_STATE_RELEASED);
            }
            if (S.pointer && S.toplevel_surface) {
                wl_pointer_send_motion(S.pointer, next_serial(), wl_fixed_from_int(i % 100),
                                       wl_fixed_from_int((i * 7) % 100));
                wl_pointer_send_frame(S.pointer);
            }
        }
        wl_display_flush_clients(S.dpy);
        reply("OK");
        return 0;
    }
    if (!strcmp(cmd, "mods")) {
        int a = 0, b = 0, c = 0, d = 0;
        sscanf(line, "%31s %d %d %d %d", cmd, &a, &b, &c, &d);
        if (S.keyboard) {
            wl_keyboard_send_modifiers(S.keyboard, next_serial(), (uint32_t)a, (uint32_t)b, (uint32_t)c,
                                       (uint32_t)d);
            wl_display_flush_clients(S.dpy);
        }
        reply("OK");
        return 0;
    }
    reply("ERR unknown %s", cmd);
    return 0;
}

/* ===================== main ===================== */
int main(void) {
    /* A compositor must survive a client that disconnects with data still queued for it: writing to
     * that dead socket raises SIGPIPE and would kill the compositor (and with it the test).  Real
     * compositors ignore it too. */
    signal(SIGPIPE, SIG_IGN);
    /* wl_display_add_socket_auto() puts its socket in XDG_RUNTIME_DIR and refuses to run when that is
     * unset or not a private directory of ours.  A CI container has no session, so it has no
     * XDG_RUNTIME_DIR at all (and /tmp is world-writable, which libwayland rejects).  Make a private
     * one instead of depending on the environment; WAYLAND_DISPLAY is what the client uses, so the
     * location does not matter. */
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    struct stat xst;
    if (!xdg || !*xdg || stat(xdg, &xst) != 0 || xst.st_uid != getuid()) {
        char tmpl[] = "/tmp/mock-wayland-XXXXXX";
        char *dir = mkdtemp(tmpl);
        if (!dir) {
            fprintf(stderr, "mock: mkdtemp failed\n");
            return 1;
        }
        if (chmod(dir, 0700) != 0) {
            fprintf(stderr, "mock: chmod %s failed\n", dir);
            return 1;
        }
        setenv("XDG_RUNTIME_DIR", dir, 1);
    }
    /* ANYWIN_MOCK_HOLD=1 starts the compositor already holding every buffer it is given.  The
     * "paint arrives while the pool is full" check needs that state from the first frame: with a
     * command it would race the client's painting, and the whole point is the exact moment when no
     * buffer is free. */
    if (getenv("ANYWIN_MOCK_HOLD")) S.holding = 1;
    S.dpy = wl_display_create();
    if (!S.dpy) {
        fprintf(stderr, "mock: wl_display_create failed\n");
        return 1;
    }
    const char *sock = wl_display_add_socket_auto(S.dpy);
    if (!sock) {
        fprintf(stderr, "mock: add_socket failed\n");
        return 1;
    }
    /* the test reads this line to learn WAYLAND_DISPLAY */
    printf("SOCKET %s\n", sock);
    fflush(stdout);

    wl_display_init_shm(S.dpy);

    wl_global_create(S.dpy, &wl_compositor_interface, 6, NULL, bind_compositor);
    /* ANYWIN_MOCK_SEAT_VERSION=2 advertises an old seat.  wl_pointer.release and wl_keyboard.release
     * only exist from version 3, so a client that sends them to a v2 seat is disconnected for using an
     * opcode the interface does not have.  Old compositors are still common enough that the backend has
     * to check the version before choosing between release and destroy. */
    uint32_t seat_ver = 7;
    if (getenv("ANYWIN_MOCK_SEAT_VERSION")) seat_ver = (uint32_t)atoi(getenv("ANYWIN_MOCK_SEAT_VERSION"));
    wl_global_create(S.dpy, &wl_seat_interface, (int)seat_ver, NULL, bind_seat);
    wl_global_create(S.dpy, &wl_output_interface, 4, NULL, bind_output);
    /* ANYWIN_MOCK_NO_WM_BASE=1 starts a compositor without xdg_wm_base: one that accepts the socket
     * and answers, but cannot map a window.  The backend must fall back to X11 instead of choosing
     * Wayland and dying (the probe used to accept any socket that connected). */
    if (!getenv("ANYWIN_MOCK_NO_WM_BASE"))
        wl_global_create(S.dpy, &xdg_wm_base_interface, 6, NULL, bind_wm_base);
    wl_global_create(S.dpy, &wp_cursor_shape_manager_v1_interface, 1, NULL, bind_cursor_mgr);
    wl_global_create(S.dpy, &wl_data_device_manager_interface, 3, NULL, bind_ddm);
    wl_global_create(S.dpy, &zwp_pointer_constraints_v1_interface, 1, NULL, bind_constraints);

    S.loop = wl_display_get_event_loop(S.dpy);
    wl_event_loop_add_fd(S.loop, 0, WL_EVENT_READABLE, on_stdin, NULL);

    wl_display_run(S.dpy);
    wl_display_destroy_clients(S.dpy);
    wl_display_destroy(S.dpy);
    return 0;
}
