/* anywin platform layer, Wayland backend (gui.h plat_* through plat.c).
 *
 * A native Wayland client: no toolkit, no libwayland at all.  The protocol is the runtime's own --
 * runtime/wayland-client.c speaks it over the compositor's socket and runtime/wayland_proto.c, which
 * tools/gen_wayland_proto.py generates from the protocol XMLs at build time, encodes each request and
 * decodes each event -- so nothing marshals a message at run time and no Wayland library is loaded.
 * The one host library this backend opens is libxkbcommon, for the compositor's own keymap.
 *
 * Everything Win32 expects from a windowing system is built on top of the core protocol:
 *   - windows:    wl_surface + xdg_surface/xdg_toplevel for top-levels and dialogs, xdg_popup for
 *                 PLAT_WIN_POPUP (menus, dropdowns, tooltips).  Wayland has no global coordinates:
 *                 a top-level's x/y is a hint used for popup placement and for GetWindowRect; the
 *                 compositor decides where a tiled window actually goes.
 *   - painting:   every window keeps a small pool of wl_shm buffers (shared memory, XRGB8888) at the
 *                 window's size; plat_put copies the *whole* window into a free one (a wl_surface shows
 *                 exactly the buffer last attached, unlike an X11 window which keeps its own contents)
 *                 and marks only the damaged rectangle for the compositor.  A buffer the compositor has
 *                 attached stays mapped and untouched until it sends wl_buffer.release, so a resize
 *                 allocates a second buffer instead of destroying the one still on screen.
 *   - input:      wl_seat pointer / keyboard; keys arrive as evdev keycodes plus an xkbcommon keymap,
 *                 translated to VK_* / scancodes / text by keys.c, the same tables X11 uses.  A
 *                 compositor never repeats a held key, so plat_poll() synthesizes the repeats from
 *                 wl_keyboard.repeat_info.
 *   - clipboard:  wl_data_device, with the selection read on demand into a temporary file.
 *   - cursors:    wp_cursor_shape_v1 (named cursors) when the compositor has it, else a theme-less
 *                 fallback that leaves the compositor cursor alone.
 *   - tray:       not supported by Wayland (no XEmbed); plat_tray_add returns 0 and the shell shows
 *                 no icon.  Idem for global pointer warping (Wayland has no such request).
 *
 * Threading: like x11.c, one recursive mutex guards the connection; plat_poll is called from the
 * thread that pumps messages while another thread may commit or resize.
 */
#include "gui.h"
#include "keys.h"
#include "plat_backend.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "wayland_proto.h"

/* ======================================================================
 * The keymap
 *
 * The compositor sends its keymap as XKB text; the runtime compiles it into the tables a key event
 * is translated with (runtime/wayland_xkb.c).  Everything else -- the connection, the wire format
 * and the protocol itself -- is the runtime's own too (runtime/wayland-client.c and the generated
 * runtime/wayland_proto.c), as the X11 backend talks X11 directly.  No dlopen, no library.
 * ====================================================================== */
#include "wayland_xkb.h"

/* ======================================================================
 * State
 * ====================================================================== */
#define MAX_WIN 256
#define MAX_CURSORS 32
/* The queue must be deep enough that real input never overflows it.  Motion is coalesced in q_push(),
 * so what accumulates here is key/button/configure events, which are generated at human rates; 4096 is
 * far beyond anything a keyboard or pointer produces between two plat_poll calls. */
#define QCAP 4096

/* One shm buffer of a window.  busy means the compositor holds it: it has been attached and has not
 * yet sent wl_buffer.release, so its memory must stay mapped and must not be drawn into. */
struct wlwin;

struct wlbuf {
    struct wl_buffer *buffer;
    uint32_t *px;
    size_t pxsize;
    int w, h;
    int busy;
    struct wlwin *win; /* whose buffer this is, for the release path */
};

struct wlwin {
    uint32_t id;        /* the value user32 stores in aw_win.xwin */
    int kind;           /* PLAT_WIN_* */
    int mapped, visible;
    int x, y, w, h;     /* requested geometry (screen coords for top-levels, parent-relative for popups) */
    int resizable;
    int minw, minh, maxw, maxh; /* WM_GETMINMAXINFO limits (0: none), as on the X11 backend */
    int configured, acked;
    int pending_w, pending_h; /* from xdg_toplevel.configure */
    int maximized, minimized, fullscreen;
    int fw, fh;         /* size of the shm buffer actually allocated */

    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct xdg_popup *popup;
    /* Shm buffers.  A buffer the compositor has attached is still being read from, so its memory may
     * only be freed after wl_buffer.release arrives; a resize therefore needs a *second* buffer rather
     * than destroying the first one.  Three are enough for a single surface: the one on screen, the one
     * being drawn, and slack for a compositor that has not released yet. */
    struct wlbuf *front; /* the most recently attached buffer, for commits that do not repaint */
    /* One on screen, one being drawn, and slack for a compositor that has not released yet.  The
     * fourth exists so that a paint arriving while all of those are held still has somewhere to go:
     * with three, that paint had to be dropped and the window kept showing the previous frame. */
    struct wlbuf bufs[4];
    int nbufs;
    /* A paint that could not be submitted because every buffer was busy.  It is submitted as soon as
     * one is released, because nobody will ask for that rectangle again: aw_flush_all() clears the
     * dirty region as soon as plat_put() returns. */
    int pending_put;
    RECT pending_rect;
    aw_surface *pending_surf; /* the caller's back buffer; only read before plat_put() returns */
    aw_surface pending_copy;  /* ...so the pixels are copied into this, which the window owns */
    uint32_t *pending_px;
    size_t pending_pxsize;
    int scale;

    struct wlwin *parent;
    char *title;
    char *app_id;
    uint32_t *icon_argb;
    int icon_w, icon_h;
};

static struct {
    volatile int state; /* 0 new, 1 connecting, 2 ready, 3 unavailable */
    struct wl_display *dpy;
    int fd, wake_r, wake_w;   /* -1 when there is no connection (w_teardown closes them blindly) */
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    uint32_t compositor_version;
    struct wl_shm *shm;
    uint32_t shm_formats[64];
    int nshm_formats;
    struct xdg_wm_base *wm_base;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_data_device_manager *ddm;
    struct wl_data_device *data_device;
    struct wp_cursor_shape_manager_v1 *cursor_mgr;
    struct wp_cursor_shape_device_v1 *cursor_dev;
    struct wl_surface *blank_cursor; /* persistent surface for PLAT_CURSOR_HIDDEN */
    struct zwp_pointer_constraints_v1 *pointer_constraints;
    /* ClipCursor() maps to a *confined* pointer, not a locked one: a locked pointer stops wl_pointer
     * motion events entirely and the replacement stream is wp_relative_pointer_v1, which this backend
     * does not bind -- so a lock would leave the cursor frozen rather than kept inside the window.
     * Confinement keeps normal motion and only stops the pointer leaving the surface. */
    struct zwp_confined_pointer_v1 *confined_pointer;
    struct wl_surface *confined_surface; /* which surface the confinement belongs to */
    uint32_t serial;         /* last dnd serial (data device) */
    /* Serials are per purpose and must not overwrite each other: wl_pointer.set_cursor and the
     * cursor-shape request ignore any serial that is not the latest wl_pointer.enter's, while
     * xdg_popup.grab and set_selection need one from a button or key event -- a serial from a
     * keyboard enter or a modifiers event makes a compositor dismiss the popup at once. */
    uint32_t pointer_serial; /* last wl_pointer.enter serial: cursor requests only */
    uint32_t input_serial;   /* last button/key serial: grabs and selection ownership */
    int screen_w, screen_h;
    int have_pointer, have_keyboard;

    /* keyboard state */
    void *xkb_keymap, *xkb_state;
    uint32_t mods_depressed, mods_latched, mods_locked, group;
    uint32_t mod_shift, mod_ctrl, mod_alt, mod_logo, mod_caps, mod_num, mod_altgr;

    /* Clipboard.  A selection is a wl_data_source, and the protocol forbids reusing one for a second
     * set_selection ("Attempting to reuse a previously-used source may send a used_source error"), so
     * every copy gets a fresh source and its own text.  They are kept in a small ring and released on
     * wl_data_source.cancelled, which is also what keeps our own text from outliving our ownership. */
    struct clip_src {
        struct wl_data_source *src;
        char *text;      /* what this source hands out; owned by the source, not by the clipboard */
        int retired;     /* the compositor cancelled it: destroy once no request can reference it */
    } clip_srcs[4];
    int clip_next_src;
    int clip_current; /* index of the source that owns the selection now; -1 means none */
    struct wl_data_offer *clip_offer;  /* the current selection owner's offer (NULL: none) */
    char *clip_offer_mime;             /* the type to ask *that* offer for, chosen from its own list */

    int last_pointer_win;
    int last_keyboard_win;
    uint8_t key_held[768];    /* evdev code -> currently down (wl_keyboard.enter reports the set) */
    int last_pointer_x, last_pointer_y;
    int pointer_buttons;      /* AW_MOD_* button bits currently held */
    double wheel_acc[2];      /* fractional wheel movement pending per axis (vertical, horizontal) */

    /* Synthetic auto-repeat.  Unlike X11, a Wayland compositor does not send repeated key events: it
     * sends repeat_info (rate + delay) once and leaves the client to synthesize them.  The held key's
     * event is cloned here and re-emitted from plat_poll() while the key stays down. */
    aw_plat_event repeat_ev;
    int repeat_pending;
    uint32_t repeat_key;           /* raw evdev code currently repeating */
    int repeat_rate, repeat_delay; /* rate in keys/s (0 = off), delay in ms */
    int64_t repeat_next;

    struct wlwin *wins[MAX_WIN];
    int nwins;
    uint32_t next_win_id; /* monotonic: ids are never recycled, see win_new() */

    struct { uint32_t id; int shape; } cursors[MAX_CURSORS];
    int ncursors;
    uint32_t next_cursor;
} W;

/* output buffer for the wake pipe and the event queue */
static aw_plat_event qev[QCAP];
static int qhead, qcount;

/* ======================================================================
 * Locking (same shape as x11.c)
 * ====================================================================== */
static pthread_mutex_t w_mu;
static pthread_once_t w_mu_once = PTHREAD_ONCE_INIT;
static void w_mu_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&w_mu, &a);
    pthread_mutexattr_destroy(&a);
}
static int w_guard_enter(void) {
    pthread_once(&w_mu_once, w_mu_init);
    pthread_mutex_lock(&w_mu);
    return 0;
}
static void w_guard_leave(int *unused) {
    (void)unused;
    pthread_mutex_unlock(&w_mu);
}
#define W_GUARD() int w_guard_ __attribute__((cleanup(w_guard_leave))) = w_guard_enter()

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ======================================================================
 * Event queue
 * ====================================================================== */
static int q_pop(aw_plat_event *out);

/* True for the events that end something the application has already been told about.  Losing one of
 * these is not losing input, it is leaving the program in a state the user can see: a key that stays
 * down, a button that stays pressed, a window that never learns it was closed. */
static int q_is_release(const aw_plat_event *e) {
    return e->type == PEV_KEYUP || e->type == PEV_BUTTONUP || e->type == PEV_CLOSE ||
           e->type == PEV_FOCUSOUT || e->type == PEV_UNMAP;
}

/* True for the events that *open* something a release is expected to close. */
static int q_is_press(const aw_plat_event *e) {
    return e->type == PEV_KEYDOWN || e->type == PEV_BUTTONDOWN;
}

/* Do these two events belong to the same press/release pair?  A pair is (KEYDOWN, KEYUP) or
 * (BUTTONDOWN, BUTTONUP) for the same key/button in the same window. */
static int q_is_pair_of(const aw_plat_event *press, const aw_plat_event *release) {
    if (press->win != release->win) return 0;
    if (press->type == PEV_KEYDOWN) return release->type == PEV_KEYUP && press->vk == release->vk;
    if (press->type == PEV_BUTTONDOWN)
        return release->type == PEV_BUTTONUP && press->button == release->button;
    return 0;
}

/* Set when a release had to be dropped.  plat_poll() turns it into a PEV_KEYMAP as soon as a slot is
 * free: keymap_sync() then releases whatever the backend no longer holds, so a lost KEYUP cannot leave
 * a key stuck down.  A flag rather than an event because the reason the event was dropped is that
 * there is nowhere to put it. */
static int q_need_reconcile;

/* Moves everything after index `victim` back one slot, so only that event is lost. */
static void q_evict(int victim) {
    int last = (qhead + qcount - 1) % QCAP;
    for (int pos = victim; pos != last;) {
        int next = (pos + 1) % QCAP;
        qev[pos] = qev[next];
        pos = next;
    }
    qcount--;
}

/* Removes the queued event at index `victim` and, when it is half of a press/release pair whose other
 * half is also still queued, removes that half too.  Dropping a press while its release stays queued
 * would hand the application a release it never saw a press for; dropping a release while its press
 * stays would leave the key down.  Either both go or neither does.  Returns the number evicted (0 when
 * the pair is incomplete, i.e. the other half was already delivered). */
static int q_evict_pair_at(int victim) {
    int vpos = (victim - qhead + QCAP) % QCAP;
    for (int i = 0; i < qcount; i++) {
        int idx = (qhead + i) % QCAP;
        if (idx == victim) continue;
        if (!q_is_pair_of(&qev[idx], &qev[victim]) && !q_is_pair_of(&qev[victim], &qev[idx])) continue;
        /* Evict the later of the two first, so the earlier index is still valid afterwards. */
        if (i > vpos) {
            q_evict(idx);
            q_evict(victim);
        } else {
            q_evict(victim);
            q_evict(idx);
        }
        return 2;
    }
    return 0;
}

static void q_push(const aw_plat_event *e) {
    if (qcount && e->type == PEV_MOTION) {
        int last = (qhead + qcount - 1) % QCAP;
        if (qev[last].type == PEV_MOTION && qev[last].win == e->win) {
            qev[last] = *e;
            return;
        }
    }
    if (qcount == QCAP) {
        /* The queue is full.  Only events the application has *not* seen are in it, so what may be
         * dropped is decided by what dropping does to the input it describes:
         *
         *  1. A queued MOTION.  The pointer jumps to its latest position, which is what coalescing
         *     does anyway.
         *  2. A queued event that is neither a press nor a release (EXPOSE, CONFIGURE, ENTER...).
         *     user32 derives those from the window state it already has.
         *  3. Otherwise the queue is input only.  Evict a whole press/release pair: the application
         *     simply never learns about that key press, which is consistent.
         *
         * If none of those is possible the arriving event is dropped, except that a dropped release
         * sets q_need_reconcile so user32 releases whatever the backend no longer holds.
         *
         * 4096 slots is far beyond what a human input device produces between two plat_poll calls, so
         * this is about being correct when it happens, not about it being likely. */
        int victim = -1;
        for (int i = 0; i < qcount && victim < 0; i++) {
            int idx = (qhead + i) % QCAP;
            if (qev[idx].type == PEV_MOTION) victim = idx;
        }
        for (int i = 0; i < qcount && victim < 0; i++) {
            int idx = (qhead + i) % QCAP;
            if (!q_is_press(&qev[idx]) && !q_is_release(&qev[idx])) victim = idx;
        }
        if (victim >= 0) {
            q_evict(victim);
        } else {
            int evicted = 0;
            for (int i = 0; i < qcount && !evicted; i++)
                evicted = q_evict_pair_at((qhead + i) % QCAP);
            if (!evicted) {
                /* The queue is nothing but half-pairs, which means every press in it was already
                 * delivered.  Dropping the arriving event is the only option left; if it was a
                 * release, tell user32 to reconcile so the key does not stay down. */
                if (q_is_release(e)) q_need_reconcile = 1;
                return;
            }
        }
    }
    qev[(qhead + qcount) % QCAP] = *e;
    qcount++;
}
static int q_pop(aw_plat_event *out) {
    if (!qcount) return 0;
    *out = qev[qhead];
    qhead = (qhead + 1) % QCAP;
    qcount--;
    return 1;
}

/* Drops every queued event that belongs to a window that is going away.  user32 looks the window up
 * by the id in the event and a destroyed window's id is never reused, so a stale event would simply be
 * ignored -- but purging keeps the queue small and makes the intent explicit. */
static void q_purge(uint32_t win) {
    int keep = 0;
    for (int i = 0; i < qcount; i++) {
        aw_plat_event e = qev[(qhead + i) % QCAP];
        if (e.win == win) continue;
        qev[(qhead + keep) % QCAP] = e;
        keep++;
    }
    qcount = keep;
}

/* ======================================================================
 * Windows
 * ====================================================================== */
static struct wlwin *win_by_id(uint32_t id) {
    for (int i = 0; i < W.nwins; i++)
        if (W.wins[i]->id == id) return W.wins[i];
    return NULL;
}
static struct wlwin *win_by_surface(struct wl_surface *s) {
    for (int i = 0; i < W.nwins; i++)
        if (W.wins[i]->surface == s) return W.wins[i];
    return NULL;
}

static void win_flush_pending(struct wlwin *w);

static void buffer_release(void *data, struct wl_buffer *b) {
    struct wlbuf *buf = data;
    (void)b;
    if (!buf) return;
    buf->busy = 0;
    /* A paint that was waiting for exactly this buffer can go out now; nobody else will retry it. */
    if (buf->win) win_flush_pending(buf->win);
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void buf_free(struct wlbuf *buf) {
    if (buf->buffer) wl_buffer_destroy(buf->buffer);
    if (buf->px) munmap(buf->px, buf->pxsize);
    memset(buf, 0, sizeof *buf);
}

/* Creates the shm storage for buf at width x height. */
static int buf_alloc(struct wlbuf *buf, int width, int height) {
    size_t stride = (size_t)width * 4;
    size_t size = stride * (size_t)height;
    int fd = memfd_create("anywin-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return 0;
    }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        close(fd);
        return 0;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(W.shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(p, size);
        return 0;
    }
    uint32_t fmt = WL_SHM_FORMAT_XRGB8888;
    buf->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, (int32_t)stride, fmt);
    wl_shm_pool_destroy(pool);
    if (!buf->buffer) {
        munmap(p, size);
        return 0;
    }
    wl_buffer_add_listener(buf->buffer, &buffer_listener, buf);
    buf->px = p;
    buf->pxsize = size;
    buf->w = width;
    buf->h = height;
    buf->busy = 0;
    return 1;
}

/* Returns a buffer the client may draw into at width x height, or NULL when every buffer is still
 * held by the compositor (the caller then skips this frame; the release arrives shortly).  A free
 * buffer of the right size is reused, a free buffer of another size is reallocated, and a new one is
 * added while the pool has room -- so a resize never destroys memory the compositor is reading. */
/* `keep` is a buffer that must not be reallocated or handed out (its pixels are still being read);
 * pass NULL when there is nothing to protect. */
static struct wlbuf *win_get_buffer_ex(struct wlwin *w, int width, int height, const struct wlbuf *keep) {
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    for (int i = 0; i < w->nbufs; i++)
        if (!w->bufs[i].busy && &w->bufs[i] != keep && w->bufs[i].w == width && w->bufs[i].h == height)
            return &w->bufs[i];
    for (int i = 0; i < w->nbufs; i++) {
        if (w->bufs[i].busy || &w->bufs[i] == w->front || &w->bufs[i] == keep) continue;
        buf_free(&w->bufs[i]);
        w->bufs[i].win = w; /* buf_free zeroed the record; the release path still needs the owner */
        if (buf_alloc(&w->bufs[i], width, height)) return &w->bufs[i];
        return NULL;
    }
    if (w->nbufs < (int)(sizeof w->bufs / sizeof w->bufs[0])) {
        struct wlbuf *buf = &w->bufs[w->nbufs];
        memset(buf, 0, sizeof *buf);
        buf->win = w;
        if (!buf_alloc(buf, width, height)) return NULL;
        w->nbufs++;
        return buf;
    }
    return NULL;
}

static struct wlbuf *win_get_buffer(struct wlwin *w, int width, int height) {
    return win_get_buffer_ex(w, width, height, NULL);
}

/* Forgets every buffer: only safe while tearing the window down, when the surface is gone. */
static void win_free_buffers(struct wlwin *w) {
    for (int i = 0; i < w->nbufs; i++) buf_free(&w->bufs[i]);
    w->nbufs = 0;
    w->front = NULL;
}

/* wl_surface.damage_buffer arrived in wl_surface version 4 (compositor version 4); on an older
 * compositor using it is a protocol error, and the surface-coordinate damage() call is the portable
 * equivalent (identical here because the shm buffer is not scaled or transformed). */
static void surface_damage(struct wlwin *w, int x, int y, int width, int height) {
    if (W.compositor_version >= 4)
        wl_surface_damage_buffer(w->surface, x, y, width, height);
    else
        wl_surface_damage(w->surface, x, y, width, height);
}

/* Attaches the front buffer and commits.  Used when nothing was repainted (show, configure, resize):
 * the pixels are already in the buffer the compositor last saw, or the window has just been made
 * visible and the buffer holds whatever the caller painted. */
static void win_commit(struct wlwin *w) {
    if (!w || !w->surface) return;
    if (!w->configured) {
        /* xdg-shell: the compositor sends the initial configure only after a commit, and a buffer
         * must not be attached before that configure is acked.  An empty commit does just that. */
        wl_surface_commit(w->surface);
        return;
    }
    /* xdg-shell requires the buffer to match the configured size; a resize configure arrives before
     * user32 has repainted, so attaching the stale buffer would submit the old size.  Keep the
     * current contents on screen and let the repaint that follows the configure attach the new one. */
    if (!w->front || !w->front->buffer) return;
    if (w->front->w != w->w || w->front->h != w->h) return;
    wl_surface_attach(w->surface, w->front->buffer, 0, 0);
    surface_damage(w, 0, 0, w->front->w, w->front->h);
    wl_surface_commit(w->surface);
    w->front->busy = 1;
}

/* Each wl_output reports its own mode and its position in the compositor's layout.  Windows' notion
 * of "the screen" (SM_CXSCREEN, GetSystemMetrics) is the bounding box of all outputs, which is what
 * this accumulates: a single monitor gives its own size, a multi-monitor desktop the union.  A
 * compositor may have no outputs at all (headless), hence the fallback in w_setup(). */
#define MAX_OUTPUTS 8
static struct wl_output *g_outputs[MAX_OUTPUTS];
static struct {
    int32_t x, y, w, h;   /* w, h: the *hardware* mode, unrotated */
    int32_t scale;        /* wl_output.scale: logical pixels = physical / scale */
    int32_t transform;    /* wl_output.transform: 1/3/5/7 are quarter turns */
    uint32_t reg_name;    /* the registry name this output was bound from, for hot-unplug */
} g_out_geom[MAX_OUTPUTS];
static int g_noutputs;

static int output_slot(struct wl_output *o) {
    for (int i = 0; i < g_noutputs; i++)
        if (g_outputs[i] == o) return i;
    return -1;
}

/* wl_output.transform values that swap the mode's width and height: 90, 180, 270 degrees.  The mode
 * is reported in hardware pixels, so a 1920x1080 panel turned on its side presents 1080x1920 in the
 * compositor's space; without the swap GetSystemMetrics reports the desktop transposed. */
static int transform_swaps_axes(int32_t t) { return t == 1 || t == 3 || t == 5 || t == 7; }

static void screen_recompute(void) {
    int32_t right = 0, bottom = 0;
    for (int i = 0; i < g_noutputs; i++) {
        int32_t sc = g_out_geom[i].scale > 0 ? g_out_geom[i].scale : 1;
        int32_t mw = g_out_geom[i].w, mh = g_out_geom[i].h;
        if (transform_swaps_axes(g_out_geom[i].transform)) {
            mw = g_out_geom[i].h;
            mh = g_out_geom[i].w;
        }
        /* wl_output.geometry's x/y are already in the compositor's global space, which is logical
         * coordinates; only the mode is physical and needs the division (two 2880-wide outputs at
         * scale 2 report x = 0 and x = 1440, and the desktop is 2880 wide, not 2160). */
        int32_t ox = g_out_geom[i].x, oy = g_out_geom[i].y;
        int32_t ow = mw / sc, oh = mh / sc;
        if (ox + ow > right) right = ox + ow;
        if (oy + oh > bottom) bottom = oy + oh;
    }
    if (right > 0) W.screen_w = right;
    if (bottom > 0) W.screen_h = bottom;
}

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)data; (void)subpixel; (void)make; (void)model;
    int i = output_slot(o);
    if (i < 0) return;
    g_out_geom[i].x = x;
    g_out_geom[i].y = y;
    g_out_geom[i].transform = transform;
    if (!g_out_geom[i].scale) g_out_geom[i].scale = 1;
    /* pw/ph are millimetres (physical size), not pixels: nothing to use them for.  The transform is
     * kept, because the mode in output_mode() is reported unrotated and screen_recompute() needs it to
     * know whether the output is presented transposed.  Version-1 outputs send no wl_output.done, so
     * the recompute has to happen here too, not only in output_done(). */
    (void)pw; (void)ph;
    screen_recompute();
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags, int32_t width, int32_t height,
                        int32_t refresh) {
    (void)data; (void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    int i = output_slot(o);
    if (i < 0) return;
    g_out_geom[i].w = width;
    g_out_geom[i].h = height;
    screen_recompute();
}

/* A completed batch of output state.  Recomputing here is what catches a change that moves an output
 * without touching its mode or scale (two 1920-wide monitors going from side by side to stacked:
 * every geometry/mode event is identical, only x/y differ, and the desktop width must drop from 3840
 * to 1920). */
static void output_done(void *data, struct wl_output *o) {
    (void)data;
    (void)o;
    screen_recompute();
}
static void output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)data;
    int i = output_slot(o);
    if (i < 0) return;
    /* wl_output.geometry/mode report *physical* pixels; a compositor scaling by N makes the desktop N
     * times smaller in logical coordinates, which is what Windows' screen size means.  Without this a
     * 2880x1800 panel at scale 2 looks like a 2880x1800 desktop and every window is half size. */
    g_out_geom[i].scale = factor > 0 ? factor : 1;
    screen_recompute();
}
static void output_name(void *data, struct wl_output *o, const char *name) {
    (void)data; (void)o; (void)name;
}
static void output_description(void *data, struct wl_output *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

/* ======================================================================
 * Listeners: registry and globals
 * ====================================================================== */
static void wm_base_ping(void *data, struct xdg_wm_base *b, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(b, serial);
}
static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data;
    int has_ptr = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
    int has_kbd = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (has_ptr && !W.pointer) {
        W.pointer = wl_seat_get_pointer(seat);
        extern const struct wl_pointer_listener aw_wl_pointer_listener;
        wl_pointer_add_listener(W.pointer, &aw_wl_pointer_listener, NULL);
        W.have_pointer = 1;
    } else if (!has_ptr && W.pointer) {
        if (W.cursor_dev) {
            wp_cursor_shape_device_v1_destroy(W.cursor_dev);
            W.cursor_dev = NULL;
        }
        /* wl_pointer.release is a v3 request; on a v2 seat the opcode does not exist and the
         * compositor would disconnect the client for sending it.  Destroy locally instead. */
        if (wl_proxy_get_version((struct wl_proxy *)W.pointer) >= 3) wl_pointer_release(W.pointer);
        else wl_pointer_destroy(W.pointer);
        W.pointer = NULL;
        W.have_pointer = 0;
    }
    if (has_kbd && !W.keyboard) {
        W.keyboard = wl_seat_get_keyboard(seat);
        extern const struct wl_keyboard_listener aw_wl_keyboard_listener;
        wl_keyboard_add_listener(W.keyboard, &aw_wl_keyboard_listener, NULL);
        W.have_keyboard = 1;
    } else if (!has_kbd && W.keyboard) {
        if (wl_proxy_get_version((struct wl_proxy *)W.keyboard) >= 3) wl_keyboard_release(W.keyboard);
        else wl_keyboard_destroy(W.keyboard);
        W.keyboard = NULL;
        W.have_keyboard = 0;
    }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data;
    (void)seat;
    (void)name;
}
static const struct wl_seat_listener seat_listener = {.capabilities = seat_capabilities, .name = seat_name};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        uint32_t v = ver > 6 ? 6 : ver;
        W.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
        W.compositor_version = v;
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        W.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        uint32_t v = ver > 6 ? 6 : ver;
        W.wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
        xdg_wm_base_add_listener(W.wm_base, &wm_base_listener, NULL);
    } else if (!strcmp(iface, wl_seat_interface.name)) {
        uint32_t v = ver > 7 ? 7 : ver;
        W.seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(W.seat, &seat_listener, NULL);
    } else if (!strcmp(iface, wl_output_interface.name)) {
        if (g_noutputs >= MAX_OUTPUTS) return;
        uint32_t v = ver > 4 ? 4 : ver;
        struct wl_output *o = wl_registry_bind(reg, name, &wl_output_interface, v);
        if (!o) return;
        g_outputs[g_noutputs] = o;
        memset(&g_out_geom[g_noutputs], 0, sizeof g_out_geom[0]);
        g_out_geom[g_noutputs].scale = 1;
        g_out_geom[g_noutputs].reg_name = name;
        g_noutputs++;
        wl_output_add_listener(o, &output_listener, NULL);
    } else if (!strcmp(iface, wl_data_device_manager_interface.name)) {
        W.ddm = wl_registry_bind(reg, name, &wl_data_device_manager_interface, ver > 3 ? 3 : ver);
    } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
        W.cursor_mgr = wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (!strcmp(iface, zwp_pointer_constraints_v1_interface.name)) {
        W.pointer_constraints = wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1);
    }
}
static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    /* A monitor that was unplugged keeps its slot alive otherwise: its area stays in the screen
     * bounds (GetSystemMetrics reports a desktop wider than the remaining monitors) and its proxy
     * would fire events for an output that no longer exists.  Find it by the registry name it was
     * bound from, drop it and recompute. */
    for (int i = 0; i < g_noutputs; i++) {
        if (g_out_geom[i].reg_name != name) continue;
        wl_output_destroy(g_outputs[i]);
        for (int k = i + 1; k < g_noutputs; k++) {
            g_outputs[k - 1] = g_outputs[k];
            g_out_geom[k - 1] = g_out_geom[k];
        }
        g_noutputs--;
        screen_recompute();
        return;
    }
}
static const struct wl_registry_listener registry_listener = {.global = registry_global,
                                                             .global_remove = registry_global_remove};


static void win_origin(struct wlwin *w, int *ox, int *oy) {
    int x = 0, y = 0;
    for (struct wlwin *p = w; p; p = p->parent) {
        x += p->x;
        y += p->y;
    }
    *ox = x;
    *oy = y;
}

/* ======================================================================
 * xdg_surface / xdg_toplevel handlers
 * ====================================================================== */
static void xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    struct wlwin *w = data;
    xdg_surface_ack_configure(xs, serial);
    w->acked = 1;
    int oldw = w->w, oldh = w->h;
    if (w->pending_w > 0 && w->pending_h > 0 && w->kind != PLAT_WIN_POPUP) {
        w->w = w->pending_w;
        w->h = w->pending_h;
    }
    int first = !w->configured;
    int resized = w->w != oldw || w->h != oldh;
    w->configured = 1;
    if (w->visible) win_commit(w); /* the buffer may be attached only now that the configure is acked */

    /* Every configure that changes the size is reported, not only the first: user32 has to reallocate
     * its back buffer and send WM_SIZE when the compositor resizes a window (a tiling compositor does
     * this whenever the layout changes).  The first configure also means "you may paint now". */
    if (first || resized) {
        aw_plat_event e;
        memset(&e, 0, sizeof e);
        e.type = PEV_CONFIGURE;
        e.win = w->id;
        e.x = w->x;
        e.y = w->y;
        e.w = w->w;
        e.h = w->h;
        q_push(&e);
    }
    if (first && w->mapped) {
        aw_plat_event e;
        memset(&e, 0, sizeof e);
        e.type = PEV_EXPOSE;
        e.win = w->id;
        e.w = w->w;
        e.h = w->h;
        q_push(&e);
    }
}
static const struct xdg_surface_listener xdg_surface_listener = {.configure = xdg_surface_configure};

static int state_has(struct wl_array *states, uint32_t want) {
    uint32_t *p;
    wl_array_for_each(p, states) if (*p == want) return 1;
    return 0;
}

static void toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t width, int32_t height,
                               struct wl_array *states) {
    struct wlwin *w = data;
    (void)tl;
    w->maximized = state_has(states, XDG_TOPLEVEL_STATE_MAXIMIZED);
    w->fullscreen = state_has(states, XDG_TOPLEVEL_STATE_FULLSCREEN);
    w->pending_w = width > 0 ? width : 0;
    w->pending_h = height > 0 ? height : 0;
}
static void toplevel_close(void *data, struct xdg_toplevel *tl) {
    struct wlwin *w = data;
    (void)tl;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_CLOSE;
    e.win = w->id;
    e.time = (uint32_t)now_ms();
    q_push(&e);
}
static void toplevel_bounds(void *data, struct xdg_toplevel *tl, int32_t width, int32_t height) {
    (void)data; (void)tl; (void)width; (void)height;
}
static void toplevel_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_bounds,
    .wm_capabilities = toplevel_caps,
};

/* xdg_popup has a listener of its own and it is not optional: libwayland aborts the connection with
 * "implementation of resource ... is NULL" the first time the compositor sends a popup event, so a
 * menu or drop list (the only things that use PLAT_WIN_POPUP) would kill the program.  The popup is
 * configured through the xdg_surface path like any other surface; what the popup adds is dismissal. */
static void popup_configure(void *data, struct xdg_popup *pop, int32_t x, int32_t y, int32_t width,
                            int32_t height) {
    (void)pop;
    struct wlwin *w = data;
    if (!w) return;
    /* The compositor may place the popup somewhere other than requested (edge flipping).  Keep the
     * position it reports so GetWindowRect and future repositioning agree with what is on screen. */
    if (w->parent) {
        w->x = x;
        w->y = y;
    }
    if (width > 0 && height > 0) {
        w->pending_w = width;
        w->pending_h = height;
    }
}
static void popup_done(void *data, struct xdg_popup *pop) {
    (void)pop;
    struct wlwin *w = data;
    if (!w) return;
    /* The compositor dismissed the popup because the user clicked outside or pressed Escape.  user32
     * closes a menu by sending WM_SYSCOMMAND/SC_CLOSE (what the X11 path does for a destroyed window),
     * so report the same thing; the window itself stays alive until the application destroys it. */
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_CLOSE;
    e.win = w->id;
    e.time = (uint32_t)now_ms();
    q_push(&e);
}
static void popup_repositioned(void *data, struct xdg_popup *pop, uint32_t token) {
    (void)data; (void)pop; (void)token;
}
static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_done,
    .repositioned = popup_repositioned,
};

/* ======================================================================
 * Pointer
 * ====================================================================== */
static uint32_t pointer_mods(void) {
    uint32_t m = W.pointer_buttons;
    if (W.xkb_state) {
        /* effective, not depressed: a locked (Caps/Num Lock) or latched modifier is on for the
         * program that asks what the keyboard is doing, whether or not the key is still held; the
         * X11 backend reports its server state the same way */
        if (aw_xkb_state_mod_name_is_active(W.xkb_state, "Shift", AW_XKB_STATE_MODS_EFFECTIVE)) m |= AW_MOD_SHIFT;
        if (aw_xkb_state_mod_name_is_active(W.xkb_state, "Control", AW_XKB_STATE_MODS_EFFECTIVE)) m |= AW_MOD_CTRL;
        if (aw_xkb_state_mod_name_is_active(W.xkb_state, "Mod1", AW_XKB_STATE_MODS_EFFECTIVE)) m |= AW_MOD_ALT;
        if (aw_xkb_state_mod_name_is_active(W.xkb_state, "Lock", AW_XKB_STATE_MODS_EFFECTIVE)) m |= AW_MOD_CAPSLOCK;
        if (aw_xkb_state_mod_name_is_active(W.xkb_state, "Mod2", AW_XKB_STATE_MODS_EFFECTIVE)) m |= AW_MOD_NUMLOCK;
    }
    return m;
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy) {
    (void)data;
    W.pointer_serial = serial;
    struct wlwin *w = win_by_surface(surface);
    if (!w) return;
    W.last_pointer_win = (int)w->id;
    int x = wl_fixed_to_int(sx), y = wl_fixed_to_int(sy);
    W.last_pointer_x = x;
    W.last_pointer_y = y;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_ENTER;
    e.win = w->id;
    e.x = x;
    e.y = y;
    int ox, oy;
    win_origin(w, &ox, &oy);
    e.root_x = ox + x;
    e.root_y = oy + y;
    e.time = (uint32_t)now_ms();
    e.mods = pointer_mods();
    q_push(&e);
}
static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)p; (void)serial;
    struct wlwin *w = win_by_surface(surface);
    if (!w) return;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_LEAVE;
    e.win = w->id;
    e.time = (uint32_t)now_ms();
    e.mods = pointer_mods();
    q_push(&e);
    if (W.last_pointer_win == (int)w->id) W.last_pointer_win = 0;
}
static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)p;
    struct wlwin *w = win_by_id((uint32_t)W.last_pointer_win);
    if (!w) return;
    int x = wl_fixed_to_int(sx), y = wl_fixed_to_int(sy);
    W.last_pointer_x = x;
    W.last_pointer_y = y;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_MOTION;
    e.win = w->id;
    e.x = x;
    e.y = y;
    int ox, oy;
    win_origin(w, &ox, &oy);
    e.root_x = ox + x;
    e.root_y = oy + y;
    e.time = time;
    e.mods = pointer_mods();
    q_push(&e);
}
/* Wayland button values are Linux evdev codes: 0x110 left, 0x111 right, 0x112 middle, 0x113 side,
 * 0x114 extra.  XButton (X1/X2) are Wayland's side/extra. */
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state) {
    (void)data; (void)p;
    W.input_serial = serial;
    struct wlwin *w = win_by_id((uint32_t)W.last_pointer_win);
    if (!w) return;
    int btn = 0;
    uint32_t bit = 0;
    switch (button) {
    case 0x110: btn = 1; bit = AW_MOD_LBUTTON; break;
    case 0x112: btn = 2; bit = AW_MOD_MBUTTON; break;
    case 0x111: btn = 3; bit = AW_MOD_RBUTTON; break;
    case 0x113: btn = 4; break;
    case 0x114: btn = 5; break;
    default: return;
    }
    int down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (bit) {
        if (down) W.pointer_buttons |= bit;
        else W.pointer_buttons &= ~bit;
    }
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = down ? PEV_BUTTONDOWN : PEV_BUTTONUP;
    e.win = w->id;
    e.button = btn;
    e.x = W.last_pointer_x;
    e.y = W.last_pointer_y;
    int ox, oy;
    win_origin(w, &ox, &oy);
    e.root_x = ox + e.x;
    e.root_y = oy + e.y;
    e.time = time;
    e.mods = pointer_mods() & ~bit;
    q_push(&e);
}
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)data; (void)p;
    struct wlwin *w = win_by_id((uint32_t)W.last_pointer_win);
    if (!w) return;
    double v = wl_fixed_to_double(value);
    if (!v) return; /* a zero delta is not a scroll */
    /* A touchpad sends many axis events, each well below a notch: rounding every one up to a full
     * 120 makes two-finger scrolling many times too fast.  Keep a fractional remainder per axis and
     * emit a wheel event only when it adds up to a whole notch. */
    double *acc = &W.wheel_acc[axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL];
    *acc += -v;
    int notches = (int)(*acc / 15.0);
    if (!notches) return;
    *acc -= (double)notches * 15.0;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.type = PEV_WHEEL;
    e.win = w->id;
    e.wheel_horizontal = axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
    /* Wayland: positive = content moves down/right (user scrolls up/left); Windows wants +120 per notch
     * away from the user. */
    e.wheel_delta = notches * 120;
    e.x = W.last_pointer_x;
    e.y = W.last_pointer_y;
    int ox, oy;
    win_origin(w, &ox, &oy);
    e.root_x = ox + e.x;
    e.root_y = oy + e.y;
    e.time = time;
    e.mods = pointer_mods();
    q_push(&e);
}
static void pointer_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t src) { (void)data; (void)p; (void)src; }
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
    (void)data; (void)p; (void)time; (void)axis;
}
static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete) {
    (void)data; (void)p; (void)axis; (void)discrete;
}
static void pointer_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v120) {
    (void)data; (void)p; (void)axis; (void)v120;
}
static void pointer_axis_relative(void *data, struct wl_pointer *p, uint32_t axis, uint32_t direction) {
    (void)data; (void)p; (void)axis; (void)direction;
}
const struct wl_pointer_listener aw_wl_pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_relative,
};

/* ======================================================================
 * Keyboard: evdev keycodes + xkbcommon keymap -> VK_*, scancodes, text
 * ====================================================================== */
static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)kb;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || fd < 0) {
        if (fd >= 0) close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    void *km = aw_xkb_keymap_new_from_string(NULL, map, 1 /* XKB_KEYMAP_FORMAT_TEXT_V1 */, 0);
    if (km) {
        if (W.xkb_keymap) aw_xkb_keymap_unref(W.xkb_keymap);
        if (W.xkb_state) aw_xkb_state_unref(W.xkb_state);
        W.xkb_keymap = km;
        W.xkb_state = aw_xkb_state_new(km);
        /* the compositor's modifier state predates the new keymap: reapply it */
        aw_xkb_state_update_mask(W.xkb_state, W.mods_depressed, W.mods_latched, W.mods_locked, 0, 0,
                                 W.group);
    } else {
        TRACE("wayland: the compositor's keymap did not parse; keys by position only\n");
    }
    munmap(map, size);
}
static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys) {
    (void)data; (void)kb;
    (void)serial;
    /* The compositor reports the keys already held when focus arrives.  Keep the set: a focus change
     * means any release may have gone to another client (the window manager's Alt+Tab grab, for
     * instance), and user32 asks for it with plat_keymap_held(). */
    memset(W.key_held, 0, sizeof W.key_held);
    if (keys) {
        const uint32_t *k;
        for (k = keys->data; (const char *)k < (const char *)keys->data + keys->size; k++)
            if (*k < sizeof W.key_held) W.key_held[*k] = 1;
    }
    struct wlwin *w = win_by_surface(surface);
    if (!w) return;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    W.last_keyboard_win = (int)w->id;
    e.type = PEV_FOCUSIN;
    e.win = w->id;
    e.time = (uint32_t)now_ms();
    q_push(&e);
}
static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)kb;
    (void)serial;
    struct wlwin *w = win_by_surface(surface);
    if (!w) return;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    if (W.last_keyboard_win == (int)w->id) {
        W.last_keyboard_win = 0;
        /* the key is no longer held here: stop synthesizing its repeats */
        W.repeat_pending = 0;
    }
    e.type = PEV_FOCUSOUT;
    e.win = w->id;
    e.time = (uint32_t)now_ms();
    q_push(&e);
}

/* Builds the KEYDOWN/KEYUP event from the keymap. */
static void key_build(aw_plat_event *e, uint32_t key, int down) {
    /* wl_keyboard.key carries the Linux evdev code (KEY_A = 30); an xkbcommon keycode is that plus 8
     * (the evdev/X11 offset).  The protocol's own keymap is built for the +8 numbering, so using the
     * raw code would translate every key one row off (q -> o).  aw_scancode_of_evdev() wants the raw
     * code, so keep both. */
    unsigned ev = key;
    uint32_t kc = key + AW_EVDEV_X_OFFSET;
    uint32_t ks = W.xkb_state ? aw_xkb_state_key_get_one_sym(W.xkb_state, kc) : 0;
    int ext = 0;
    e->vk = ks ? aw_vk_of_keysym(ks, &ext) : 0;
    e->scancode = aw_scancode_of_evdev(ev);
    if (!e->vk) e->vk = aw_vk_from_evdev(ev);
    if (!e->vk) e->vk = aw_oem_vk_of_scancode(e->scancode);
    e->type = down ? PEV_KEYDOWN : PEV_KEYUP;
    e->text[0] = 0;
    if (!down) return;
    int ctrl = W.xkb_state &&
        aw_xkb_state_mod_name_is_active(W.xkb_state, "Control", AW_XKB_STATE_MODS_EFFECTIVE);
    if (W.xkb_state && !ctrl) {
        char buf[8] = {0};
        int n = aw_xkb_state_key_get_utf8(W.xkb_state, kc, buf, sizeof buf);
        if (n > 0) {
            memcpy(e->text, buf, (size_t)n < sizeof e->text - 1 ? (size_t)n : sizeof e->text - 1);
            e->text[sizeof e->text - 1] = 0;
            /* control characters (Enter, Tab, Backspace, Escape) come through as their code point */
            if (n == 1 && (unsigned char)buf[0] < 0x20) {
                e->text[0] = buf[0];
                e->text[1] = 0;
            }
            return;
        }
    }
    aw_key_text(ks, ctrl, e->text);
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state) {
    (void)data; (void)kb;
    W.input_serial = serial;
    struct wlwin *w = win_by_id((uint32_t)W.last_keyboard_win);
    if (!w) return;
    int down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    if (key < sizeof W.key_held) W.key_held[key] = (uint8_t)down;
    aw_plat_event e;
    memset(&e, 0, sizeof e);
    e.win = w->id;
    e.time = time;
    e.mods = pointer_mods();
    key_build(&e, key, down);
    if (down) {
        /* a Wayland compositor never repeats a key: remember it so plat_poll can synthesize the
         * repeats the application expects while the key stays held.  Modifiers do not repeat in
         * Windows either, so they are excluded. */
        int mod = e.vk == 0x10 || e.vk == 0x11 || e.vk == 0x12 /* SHIFT, CONTROL, MENU */
                  || e.vk == 0x5B || e.vk == 0x5C                /* LWIN, RWIN */
                  || e.vk == 0x14 || e.vk == 0x90 || e.vk == 0x91; /* CAPS/NUM/SCROLL lock */
        W.repeat_ev = e;
        W.repeat_key = key;
        W.repeat_pending = !mod;
        W.repeat_next = now_ms() + W.repeat_delay;
    } else if (W.repeat_pending && W.repeat_key == key) {
        W.repeat_pending = 0;
    }
    q_push(&e);
}
static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group) {
    (void)data; (void)kb;
    (void)serial;
    W.mods_depressed = depressed;
    W.mods_latched = latched;
    W.mods_locked = locked;
    W.group = group;
    /* update_mask() takes three layout indices after the three modifier masks.  The active group
     * goes in *locked_layout*: a compositor's `group` is the layout the seat is locked to, and
     * leaving it out keeps the first layout, so a second layout -- Cyrillic, ABNT2, anything behind
     * a layout switch -- would never produce its characters.  depressed/latched layouts stay 0
     * because Wayland does not report them separately. */
    if (W.xkb_state)
        aw_xkb_state_update_mask(W.xkb_state, depressed, latched, locked, 0, 0, group);
}
static void keyboard_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb;
    /* rate is keys per second (0 disables repeat), delay is milliseconds before the first repeat */
    W.repeat_rate = rate > 0 ? rate : 0;
    W.repeat_delay = delay > 0 ? delay : 400;
}
const struct wl_keyboard_listener aw_wl_keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat,
};

/* ======================================================================
 * Clipboard (wl_data_device)
 * ====================================================================== */
/* Mime types we can hand out or consume, best first.  A selection owner advertises its own list, so
 * the type we ask for has to be one *it* offered, not the one we happened to prefer last time. */
static const char *const clip_text_mimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain",
                                              "STRING", "TEXT", NULL};

static struct clip_src *clip_src_of(struct wl_data_source *s) {
    for (size_t i = 0; i < sizeof W.clip_srcs / sizeof W.clip_srcs[0]; i++)
        if (W.clip_srcs[i].src == s) return &W.clip_srcs[i];
    return NULL;
}

static void clip_src_free(struct clip_src *cs) {
    if (cs->src) wl_data_source_destroy(cs->src);
    free(cs->text);
    cs->src = NULL;
    cs->text = NULL;
    cs->retired = 0;
}

static void source_target(void *data, struct wl_data_source *s, const char *mime) {
    (void)data;
    if (!mime) return;
    for (int i = 0; clip_text_mimes[i]; i++)
        if (!strcmp(mime, clip_text_mimes[i])) {
            wl_data_source_offer(s, mime);
            return;
        }
}
/* Handing the text to a receiver.  This runs inside display dispatch, i.e. while the event-pump lock
 * is held, so it must not be able to wait for the receiver: a peer that stops reading would fill the
 * pipe and block here forever, freezing the window (no input, no repaint, no way out).  The text is
 * small (clipboard text is capped at 1 MB on the read side), so a non-blocking write finishes in one
 * go in practice; if it does not, the transfer is abandoned rather than the program wedged.  The fd is
 * closed on every path, which is what tells the receiver the data ended. */
static void source_send(void *data, struct wl_data_source *s, const char *mime, int32_t fd) {
    (void)data; (void)mime;
    struct clip_src *cs = clip_src_of(s);
    if (cs && cs->text) {
        size_t n = strlen(cs->text);
        size_t off = 0;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        while (off < n) {
            ssize_t r = write(fd, cs->text + off, n - off);
            if (r > 0) {
                off += (size_t)r;
            } else if (r < 0 && (errno == EAGAIN || errno == EINTR)) {
                /* the receiver is not keeping up: give it a bounded chance, then stop */
                struct pollfd pf = {fd, POLLOUT, 0};
                if (poll(&pf, 1, 100) <= 0) break;
            } else {
                break;
            }
        }
    }
    close(fd);
}
/* The compositor cancelled this selection: we no longer own the clipboard.  The source is destroyed
 * and its text freed here, so wlplat_clipboard_get() cannot keep handing back text that another
 * client has already replaced. */
static void source_cancelled(void *data, struct wl_data_source *s) {
    (void)data;
    struct clip_src *cs = clip_src_of(s);
    if (cs) {
        if (W.clip_current >= 0 && &W.clip_srcs[W.clip_current] == cs) W.clip_current = -1;
        clip_src_free(cs); /* destroy + free text; the slot is reusable */
    } else {
        wl_data_source_destroy(s);
    }
}
static void source_dnd_drop(void *data, struct wl_data_source *s) { (void)data; (void)s; }
static void source_dnd_finished(void *data, struct wl_data_source *s) { (void)data; (void)s; }
static void source_action(void *data, struct wl_data_source *s, uint32_t action) {
    (void)data; (void)s; (void)action;
}
static const struct wl_data_source_listener source_listener = {
    .target = source_target,
    .send = source_send,
    .cancelled = source_cancelled,
    .dnd_drop_performed = source_dnd_drop,
    .dnd_finished = source_dnd_finished,
    .action = source_action,
};

/* Each offer carries its own list of types; the type we will ask it for is chosen from that list and
 * stored on the offer itself (in its user data), so replacing the selection cannot make a paste ask
 * the new owner for a type only the old one offered. */
static void offer_offer(void *data, struct wl_data_offer *o, const char *mime) {
    (void)data;
    if (!mime) return;
    char *chosen = wl_data_offer_get_user_data(o);
    if (chosen) return; /* already have a usable type from this offer */
    for (int i = 0; clip_text_mimes[i]; i++)
        if (!strcmp(mime, clip_text_mimes[i])) {
            wl_data_offer_set_user_data(o, strdup(mime));
            return;
        }
}
static void offer_source_actions(void *data, struct wl_data_offer *o, uint32_t a) {
    (void)data; (void)o; (void)a;
}
static void offer_action(void *data, struct wl_data_offer *o, uint32_t a) {
    (void)data; (void)o; (void)a;
}
static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_offer,
    .source_actions = offer_source_actions,
    .action = offer_action,
};

static void clip_offer_clear(void) {
    if (W.clip_offer) {
        char *chosen = wl_data_offer_get_user_data(W.clip_offer);
        free(chosen);
        wl_data_offer_set_user_data(W.clip_offer, NULL);
        wl_data_offer_destroy(W.clip_offer);
        W.clip_offer = NULL;
    }
    free(W.clip_offer_mime);
    W.clip_offer_mime = NULL;
}

static void dd_data_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data; (void)dd;
    wl_data_offer_set_user_data(offer, NULL);
    wl_data_offer_add_listener(offer, &offer_listener, NULL);
}
static void dd_enter(void *data, struct wl_data_device *dd, uint32_t serial, struct wl_surface *s,
                     wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *offer) {
    (void)data; (void)dd; (void)s; (void)x; (void)y; (void)offer;
    W.serial = serial;
}
static void dd_leave(void *data, struct wl_data_device *dd) { (void)data; (void)dd; }
static void dd_motion(void *data, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)dd; (void)t; (void)x; (void)y;
}
static void dd_drop(void *data, struct wl_data_device *dd) { (void)data; (void)dd; }
/* A new selection owner.  The offer may still be receiving its offer events (they follow this one),
 * so the type is taken now if it has arrived and again from the get path if it has not. */
static void dd_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *offer) {
    (void)data; (void)dd;
    if (W.clip_offer == offer) return;
    clip_offer_clear();
    W.clip_offer = offer;
    if (offer) {
        char *chosen = wl_data_offer_get_user_data(offer);
        W.clip_offer_mime = chosen ? strdup(chosen) : NULL;
    }
}
static const struct wl_data_device_listener data_device_listener = {
    .data_offer = dd_data_offer,
    .enter = dd_enter,
    .leave = dd_leave,
    .motion = dd_motion,
    .drop = dd_drop,
    .selection = dd_selection,
};

/* ======================================================================
 * Connection setup
 * ====================================================================== */
static int w_setup(void);
static void w_teardown(void);

/* Is a usable Wayland compositor there?  A socket that accepts a connection is not enough: a server
 * without xdg_wm_base cannot map a window at all, and one that accepts and then goes silent would
 * leave plat_init() waiting.  So this runs the real setup -- the same code path a program uses, with
 * its round-trip timeouts -- and then tears it down again.  Choosing Wayland and failing to start is
 * worse than choosing X11, because the program is then dead with a working X server right there.
 * ANYWIN_BACKEND=wayland skips this and fails loudly instead, which is the useful behaviour when
 * someone is debugging the Wayland side on purpose. */
static int wayland_probe(void) {
    const char *d = getenv("WAYLAND_DISPLAY");
    if (!d || !*d) {
        const char *st = getenv("XDG_SESSION_TYPE");
        if (!st || strcmp(st, "wayland") != 0) return 0;
    }
    if (!w_setup()) return 0;
    /* Keep it: wlplat_init() sees state 2 and does not open a second connection.  The connection a
     * program runs on is the one that was checked, so nothing can change between the check and use. */
    __atomic_store_n(&W.state, 2, __ATOMIC_RELEASE);
    return 1;
}

int aw_backend_wayland_try(void) { return wayland_probe(); }

/* Reads the compositor's monitor layout as a stand-in for the screen size: xdg_output/ wl_output
 * geometry.  Wayland has no "whole desktop" size; use the largest output origin+size, which is what
 * Windows' SM_CXSCREEN means for a single-output desktop and is a sane bound for tiling ones. */
/* How long the probe and the setup may take before giving up on a compositor.  A compositor that
 * accepts the socket and then never answers would otherwise block plat_init() (and with it the whole
 * program) forever; the X11 path it would fall back to is local and answers in microseconds. */
#define SETUP_TIMEOUT_MS 2000

/* Bounded round trip.  libwayland's wl_display_roundtrip() waits without a timeout, so a compositor
 * that stops answering hangs the caller.  This does the same thing (a wl_display.sync whose callback
 * is only dispatched once every request before it has been handled) but gives up after `ms`.
 * Returns 1 when the callback fired, 0 on timeout or error. */
static void setup_sync_done(void *data, struct wl_callback *cb, uint32_t t) {
    (void)t;
    wl_callback_destroy(cb);
    *(int *)data = 1;
}
static const struct wl_callback_listener setup_sync_listener = {.done = setup_sync_done};

static int setup_roundtrip(int ms) {
    int done = 0;
    struct wl_callback *cb = wl_display_sync(W.dpy);
    if (!cb) return 0;
    wl_callback_add_listener(cb, &setup_sync_listener, &done);
    int64_t end = now_ms() + ms;
    while (!done) {
        int64_t rem = end - now_ms();
        if (rem <= 0) {
            wl_callback_destroy(cb);
            return 0;
        }
        wl_display_flush(W.dpy);
        struct pollfd pf = {W.fd, POLLIN, 0};
        int n = poll(&pf, 1, (int)rem);
        if (n < 0) return 0;
        if (n == 0) continue;
        if (wl_display_prepare_read(W.dpy) != 0) {
            /* a complete message was already read: dispatch it instead of sleeping on the socket */
            wl_display_dispatch_pending(W.dpy);
            continue;
        }
        if (wl_display_read_events(W.dpy) != 0) {
            wl_display_cancel_read(W.dpy);
            return 0;
        }
        wl_display_dispatch_pending(W.dpy);
    }
    wl_display_dispatch_pending(W.dpy);
    return 1;
}

/* Undoes a partial w_setup(), so a failed attempt leaves nothing behind for the X11 fallback to trip
 * over.  Deliberately does not touch the window table: a failure happens before any window exists. */
static void w_teardown(void) {
    for (int i = 0; i < g_noutputs; i++) {
        if (g_outputs[i]) wl_output_destroy(g_outputs[i]);
        g_outputs[i] = NULL;
    }
    g_noutputs = 0;
    if (W.confined_pointer) zwp_confined_pointer_v1_destroy(W.confined_pointer);
    if (W.pointer_constraints) wl_proxy_destroy((struct wl_proxy *)W.pointer_constraints);
    if (W.cursor_mgr) wl_proxy_destroy((struct wl_proxy *)W.cursor_mgr);
    if (W.ddm) wl_proxy_destroy((struct wl_proxy *)W.ddm);
    if (W.seat) wl_proxy_destroy((struct wl_proxy *)W.seat);
    if (W.wm_base) wl_proxy_destroy((struct wl_proxy *)W.wm_base);
    if (W.shm) wl_proxy_destroy((struct wl_proxy *)W.shm);
    if (W.compositor) wl_proxy_destroy((struct wl_proxy *)W.compositor);
    if (W.registry) wl_proxy_destroy((struct wl_proxy *)W.registry);
    if (W.wake_r > 2) close(W.wake_r);
    if (W.wake_w > 2) close(W.wake_w);
    if (W.dpy) wl_display_disconnect(W.dpy);
    W.confined_pointer = NULL;
    W.confined_surface = NULL;
    W.clip_current = -1;
    W.pointer_constraints = NULL;
    W.cursor_mgr = NULL;
    W.ddm = NULL;
    W.seat = NULL;
    W.wm_base = NULL;
    W.shm = NULL;
    W.compositor = NULL;
    W.registry = NULL;
    W.dpy = NULL;
    W.fd = W.wake_r = W.wake_w = -1;
    W.have_pointer = W.have_keyboard = 0;
    W.pointer = NULL;
    W.keyboard = NULL;
    W.screen_w = W.screen_h = 0;
}

static int w_setup(void) {
    W.dpy = wl_display_connect(NULL);
    if (!W.dpy) return 0;
    /* The output buffer grows on demand in runtime/wayland-client.c, so a 4K frame still goes out
     * in one write; there is no fixed ceiling to configure. */
    W.fd = wl_display_get_fd(W.dpy);
    int wp[2];
    if (pipe2(wp, O_CLOEXEC | O_NONBLOCK) != 0) {
        wl_display_disconnect(W.dpy);
        W.dpy = NULL;
        return 0;
    }
    W.wake_r = wp[0];
    W.wake_w = wp[1];
    W.registry = wl_display_get_registry(W.dpy);
    if (!W.registry) {
        w_teardown();
        return 0;
    }
    wl_registry_add_listener(W.registry, &registry_listener, NULL);
    /* two round trips: globals, then the listeners' initial events (seat caps, output modes) */
    if (!setup_roundtrip(SETUP_TIMEOUT_MS) || !setup_roundtrip(SETUP_TIMEOUT_MS)) {
        TRACE("wayland: compositor stopped answering\n");
        w_teardown();
        return 0;
    }
    if (!W.compositor || !W.shm || !W.wm_base) {
        TRACE("wayland: compositor=%p shm=%p xdg_wm_base=%p (need all three)\n", (void *)W.compositor,
              (void *)W.shm, (void *)W.wm_base);
        w_teardown();
        return 0;
    }
    if (W.ddm && W.seat) {
        W.data_device = wl_data_device_manager_get_data_device(W.ddm, W.seat);
        if (W.data_device)
            wl_data_device_add_listener(W.data_device, &data_device_listener, NULL);
    }
    if (W.screen_w <= 0) W.screen_w = 1920;
    if (W.screen_h <= 0) W.screen_h = 1080;
    return 1;
}

int wlplat_init(void) {
    for (;;) {
        int st = __atomic_load_n(&W.state, __ATOMIC_ACQUIRE);
        if (st == 2) return 1;
        if (st == 3) return 0;
        if (st == 0 && __sync_bool_compare_and_swap(&W.state, 0, 1)) {
            int ok = w_setup();
            __atomic_store_n(&W.state, ok ? 2 : 3, __ATOMIC_RELEASE);
            return ok;
        }
        if (st == 1) {
            struct timespec t = {0, 1000000};
            nanosleep(&t, NULL);
        }
    }
}
int wlplat_fd(void) { return W.state == 2 ? W.fd : -1; }

/* The compositor closed the connection: it crashed, was killed, or the session ended.  libwayland
 * records that as a display error and every later call fails immediately, so the socket stays readable
 * (POLLHUP) and plat_poll() would spin at 100% CPU forever without ever reporting anything.  x11.c
 * exits with a message when its server goes away; do the same, because there is no display left to
 * run a GUI program against. */
static void conn_check(void) {
    if (!W.dpy) return;
    int err = wl_display_get_error(W.dpy);
    if (!err) return;
    /* a protocol error leaves the reason in errno; a closed connection reports EPIPE */
    const char *why = errno ? strerror(errno) : "connection closed by the compositor";
    fprintf(stderr, "anywin: Wayland connection failed: %s\n", why);
    exit(1);
}

/* Reads pending events without blocking: whatever libwayland buffered, then whatever is already on
 * the socket.  The blocking read/read_events handshake lives in wait_events(). */
static void drain(void) {
    if (!W.dpy) return;
    wl_display_dispatch_pending(W.dpy);
    wl_display_flush(W.dpy);
    if (wl_display_prepare_read(W.dpy) == 0) {
        struct pollfd pf = {W.fd, POLLIN, 0};
        int n = poll(&pf, 1, 0);
        /* POLLHUP means the compositor hung up: read_events() must still run, because that is what
         * turns the hang-up into the display error conn_check() reports. */
        if (n > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
            if (wl_display_read_events(W.dpy) == 0)
                wl_display_dispatch_pending(W.dpy);
            else
                wl_display_cancel_read(W.dpy);
        } else {
            wl_display_cancel_read(W.dpy);
        }
    }
    wl_display_dispatch_pending(W.dpy);
    conn_check();
}


/* ======================================================================
 * Window creation / destruction
 * ====================================================================== */
static struct xdg_positioner *make_positioner(struct wlwin *parent, int x, int y, int w, int h) {
    (void)parent;
    if (!W.wm_base) return NULL;
    struct xdg_positioner *p = xdg_wm_base_create_positioner(W.wm_base);
    if (!p) return NULL;
    xdg_positioner_set_size(p, w, h);
    /* The anchor rect is in the parent surface's coordinates.  A 1x1 rect with a top-left anchor and
     * bottom-right gravity puts the popup's top-left corner exactly on the requested point: with a
     * bottom-right anchor the corner sits one pixel right and below it. */
    xdg_positioner_set_anchor_rect(p, x, y, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    /* flip or slide so a menu near an edge stays on screen */
    xdg_positioner_set_constraint_adjustment(p, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                                    XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
                                                    XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                                                    XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    return p;
}

static struct wlwin *win_new(int x, int y, int w, int h, int kind, struct wlwin *parent) {
    if (W.nwins >= MAX_WIN) return NULL;
    struct wlwin *win = calloc(1, sizeof *win);
    if (!win) return NULL;
    win->kind = kind;
    win->x = x;
    win->y = y;
    win->w = w < 1 ? 1 : w;
    win->h = h < 1 ? 1 : h;
    win->resizable = 1;
    win->scale = 1;
    win->parent = parent;
    /* user32 stores this value in aw_win.xwin and looks windows up with aw_win_from_xwin(), which
     * scans for a *live* window with the same number.  A recycled number therefore makes two windows
     * (the new one and any stale reference to the old) indistinguishable.  Never reuse one: keep a
     * counter that only grows and skip values still in the table. */
    win->id = ++W.next_win_id;
    while (win_by_id(win->id)) win->id = ++W.next_win_id;
    W.wins[W.nwins++] = win;
    win->surface = wl_compositor_create_surface(W.compositor);
    if (!win->surface) {
        W.nwins--;
        free(win);
        return NULL;
    }
    win->xdg = xdg_wm_base_get_xdg_surface(W.wm_base, win->surface);
    if (!win->xdg) {
        wl_surface_destroy(win->surface);
        W.nwins--;
        free(win);
        return NULL;
    }
    xdg_surface_add_listener(win->xdg, &xdg_surface_listener, win);
    if (kind == PLAT_WIN_POPUP) {
        struct xdg_positioner *pos = make_positioner(parent, x, y, win->w, win->h);
        struct xdg_surface *parent_xdg = parent ? parent->xdg : NULL;
        if (!pos || !parent_xdg) {
            if (pos) xdg_positioner_destroy(pos);
            xdg_surface_destroy(win->xdg);
            wl_surface_destroy(win->surface);
            W.nwins--;
            free(win);
            return NULL;
        }
        win->popup = xdg_surface_get_popup(win->xdg, parent_xdg, pos);
        xdg_positioner_destroy(pos);
        if (win->popup) {
            /* without a listener libwayland kills the connection on the first popup event */
            xdg_popup_add_listener(win->popup, &popup_listener, win);
            if (W.seat) xdg_popup_grab(win->popup, W.seat, W.input_serial);
        }
    } else {
        win->toplevel = xdg_surface_get_toplevel(win->xdg);
        if (win->toplevel)
            xdg_toplevel_add_listener(win->toplevel, &toplevel_listener, win);
        if (win->toplevel && parent && parent->toplevel && kind == PLAT_WIN_DIALOG)
            xdg_toplevel_set_parent(win->toplevel, parent->toplevel);
    }
    return win;
}

uint32_t wlplat_window_create(int x, int y, int w, int h, int kind, uint32_t owner) {
    W_GUARD();
    if (!wlplat_init()) return 0;
    /* Only an owner the caller named.  Picking "whatever window exists" for an ownerless dialog gives
     * it a parent the lifetime rules do not cover: closing that window frees its record while the
     * dialog still points at it, and win_origin() then walks freed memory.  A dialog with no owner is
     * an independent top-level, which is also what Windows does with one. */
    struct wlwin *parent = owner ? win_by_id(owner) : NULL;
    /* A popup's position is stored parent-relative: the positioner works in the parent's coordinates
     * and win_origin() adds the parent chain on top, so reports stay screen coordinates like the
     * X11 backend's.  user32 passes screen positions (as it does for X11), so convert here. */
    if (parent && kind == PLAT_WIN_POPUP) {
        int pxx, pyy;
        win_origin(parent, &pxx, &pyy);
        x -= pxx;
        y -= pyy;
    }
    struct wlwin *win = win_new(x, y, w, h, kind, parent);
    return win ? win->id : 0;
}

void wlplat_window_destroy(uint32_t win) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    for (int i = 0; i < W.nwins; i++)
        if (W.wins[i] == w) {
            W.wins[i] = W.wins[--W.nwins];
            break;
        }
    if (W.last_pointer_win == (int)win) W.last_pointer_win = 0;
    if (W.last_keyboard_win == (int)win) {
        W.last_keyboard_win = 0;
        W.repeat_pending = 0;
    }
    /* A window that was parented to this one must not keep pointing at a freed record: win_origin()
     * walks the parent chain, so a surviving child would read freed memory.  It loses its parent
     * instead (position keeps accumulating from zero, which is what an orphaned popup wants anyway). */
    for (int i = 0; i < W.nwins; i++)
        if (W.wins[i]->parent == w) W.wins[i]->parent = NULL;
    q_purge(win); /* events still queued for this window must not reach user32 */
    if (w->popup) xdg_popup_destroy(w->popup);
    if (w->toplevel) xdg_toplevel_destroy(w->toplevel);
    if (w->xdg) xdg_surface_destroy(w->xdg);
    if (w->surface) wl_surface_destroy(w->surface);
    /* only now: with the surface gone the compositor holds no reference to these buffers */
    win_free_buffers(w);
    free(w->pending_px);
    w->pending_px = NULL;
    w->pending_surf = NULL;
    w->pending_put = 0;
    free(w->title);
    free(w->app_id);
    free(w->icon_argb);
    free(w);
}

void wlplat_window_show(uint32_t win, int show) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    w->mapped = show != 0;
    if (show) {
        if (!w->visible) {
            w->visible = 1;
            win_commit(w); /* bare commit if not configured yet; attach otherwise */
            /* a mapped window is exposed as soon as the compositor configured it */
            if (w->configured) {
                aw_plat_event e;
                memset(&e, 0, sizeof e);
                e.type = PEV_EXPOSE;
                e.win = w->id;
                e.w = w->w;
                e.h = w->h;
                q_push(&e);
            }
        }
    } else if (w->visible) {
        w->visible = 0;
        wl_surface_attach(w->surface, NULL, 0, 0);
        wl_surface_commit(w->surface);
        /* xdg-shell: once a surface has been unmapped it is no longer mapped, and the client must
         * perform the initial commit (no buffer) *and* wait for a fresh configure before attaching a
         * buffer again.  Keeping `configured`/`acked` from before the hide made the next show attach
         * straight away, which a strict compositor treats as a protocol error on a surface it has just
         * unmapped.  The retained pixels in `front` are still valid and are used after the new
         * configure arrives. */
        if (w->kind != PLAT_WIN_POPUP) {
            w->configured = 0;
            w->acked = 0;
        }
    }
    wlplat_flush();
}

/* Wayland gives no say in where a top-level goes: x/y is remembered for popup anchoring and reported
 * back by GetWindowRect.  A popup is placed by its positioner and cannot be moved after creation, so
 * moving one recreates it (menus do this when a submenu flips to the other side). */
void wlplat_window_move(uint32_t win, int x, int y, int w, int h) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *win_rec = win_by_id(win);
    if (!win_rec) return;
    int neww = w < 1 ? 1 : w;
    int newh = h < 1 ? 1 : h;
    int moved = win_rec->x != x || win_rec->y != y;
    int resized = win_rec->w != neww || win_rec->h != newh;
    /* same parent-relative convention as wlplat_window_create, for the same reason */
    if (win_rec->kind == PLAT_WIN_POPUP && win_rec->parent) {
        int pxx, pyy;
        win_origin(win_rec->parent, &pxx, &pyy);
        x -= pxx;
        y -= pyy;
    }
    win_rec->x = x;
    win_rec->y = y;
    win_rec->w = neww;
    win_rec->h = newh;
    if (win_rec->kind == PLAT_WIN_POPUP) {
        if (moved && win_rec->parent) {
            /* A popup's position is fixed at creation, so moving it means a new xdg_popup on a new
             * surface.  The buffers belong to the window and are reused: copy the old pixels into a
             * fresh buffer of the new size afterwards, so the popup does not flash empty. */
            struct wlwin *par = win_rec->parent;
            struct wlbuf *oldfront = win_rec->front;
            uint32_t *oldpx = oldfront ? oldfront->px : NULL;
            int oldw = oldfront ? oldfront->w : 0, oldh = oldfront ? oldfront->h : 0;
            /* Keep the old front slot out of win_get_buffer()'s way below: clearing win_rec->front
             * removes the one exclusion that stops the allocator from picking this very slot and
             * munmap()ing it, which the copy further down then reads from.  A separate guard is used
             * so the slot is skipped while the copy is still pending. */
            struct wl_surface *oldsurf = win_rec->surface;
            struct xdg_surface *oldxdg = win_rec->xdg;
            struct xdg_popup *oldpop = win_rec->popup;
            uint32_t id = win_rec->id;
            win_rec->surface = NULL;
            win_rec->xdg = NULL;
            win_rec->popup = NULL;
            win_rec->front = NULL;
            win_rec->configured = win_rec->acked = 0;
            if (oldpop) xdg_popup_destroy(oldpop);
            if (oldxdg) xdg_surface_destroy(oldxdg);
            if (oldsurf) wl_surface_destroy(oldsurf);
            win_rec->surface = wl_compositor_create_surface(W.compositor);
            if (win_rec->surface) {
                win_rec->xdg = xdg_wm_base_get_xdg_surface(W.wm_base, win_rec->surface);
                xdg_surface_add_listener(win_rec->xdg, &xdg_surface_listener, win_rec);
                struct xdg_positioner *pos = make_positioner(par, x, y, neww, newh);
                if (pos) {
                    win_rec->popup = xdg_surface_get_popup(win_rec->xdg, par->xdg, pos);
                    xdg_positioner_destroy(pos);
                    if (win_rec->popup) {
                        xdg_popup_add_listener(win_rec->popup, &popup_listener, win_rec);
                        if (W.seat) xdg_popup_grab(win_rec->popup, W.seat, W.input_serial);
                    }
                }
                /* oldfront stays protected: `oldpx` is read below, so the allocator must not
                 * munmap() the slot it points into (which is exactly what happens when the popup
                 * moves *and* changes size, because the size match fails and the slot is a candidate
                 * for reuse).  When no other slot is free this returns NULL and the popup repaints
                 * instead of flashing garbage. */
                struct wlbuf *nb = win_get_buffer_ex(win_rec, neww, newh, oldfront);
                if (nb && oldpx) {
                    int cw = oldw < nb->w ? oldw : nb->w;
                    int ch = oldh < nb->h ? oldh : nb->h;
                    for (int row = 0; row < ch; row++)
                        memcpy(nb->px + (size_t)row * nb->w, oldpx + (size_t)row * oldw,
                               (size_t)cw * 4);
                    win_rec->front = nb;
                }
            }
            win_rec->id = id;
            if (win_rec->visible) win_commit(win_rec);
            return;
        }
    }
    if (resized && win_rec->visible && win_rec->configured) win_commit(win_rec);
}

/* Size hints: Wayland toplevels use set_min_size / set_max_size.  A non-resizable window pins both to
 * its current size, which every compositor honours; a resizable one reports the program's own
 * WM_GETMINMAXINFO limits, and 0 on an axis means "no limit" on both protocols. */
static void apply_size_hints(struct wlwin *w) {
    if (!w || !w->toplevel) return;
    if (!w->resizable) {
        xdg_toplevel_set_min_size(w->toplevel, w->w, w->h);
        xdg_toplevel_set_max_size(w->toplevel, w->w, w->h);
        return;
    }
    xdg_toplevel_set_min_size(w->toplevel, w->minw, w->minh);
    xdg_toplevel_set_max_size(w->toplevel, w->maxw, w->maxh);
}

void wlplat_window_set_title(uint32_t win, const char *utf8) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    if (!utf8) utf8 = "";
    free(w->title);
    w->title = strdup(utf8);
    if (w->toplevel) xdg_toplevel_set_title(w->toplevel, utf8);
    wlplat_flush();
}

/* Wayland has no window icons in the core protocol (the taskbar shows the app_id).  The pixels are
 * kept for xdg-toplevel-icon when a compositor offers it; nothing visible happens without it. */
void wlplat_window_set_icon(uint32_t win, const uint32_t *argb, int w, int h) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *rec = win_by_id(win);
    if (!rec) return;
    free(rec->icon_argb);
    rec->icon_argb = NULL;
    rec->icon_w = rec->icon_h = 0;
    if (argb && w > 0 && h > 0) {
        size_t n = (size_t)w * (size_t)h;
        rec->icon_argb = malloc(n * 4);
        if (rec->icon_argb) {
            memcpy(rec->icon_argb, argb, n * 4);
            rec->icon_w = w;
            rec->icon_h = h;
        }
    }
}

void wlplat_window_set_resizable(uint32_t win, int resizable) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    w->resizable = resizable != 0;
    apply_size_hints(w);
    wlplat_flush();
}

void wlplat_window_set_size_limits(uint32_t win, int minw, int minh, int maxw, int maxh) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w || w->kind == PLAT_WIN_POPUP) return;
    if (w->minw == minw && w->minh == minh && w->maxw == maxw && w->maxh == maxh) return;
    w->minw = minw;
    w->minh = minh;
    w->maxw = maxw;
    w->maxh = maxh;
    apply_size_hints(w);
    wlplat_flush();
}

void wlplat_window_activate(uint32_t win) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    (void)win; /* Wayland: the compositor owns activation; xdg_activation needs a token from an input
                * serial, and asking for focus without one is a protocol error */
}

void wlplat_window_minimize(uint32_t win) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w || !w->toplevel) return;
    xdg_toplevel_set_minimized(w->toplevel);
    w->minimized = 1;
    wlplat_flush();
}

void wlplat_window_maximize(uint32_t win, int on) {
    W_GUARD();
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w || !w->toplevel) return;
    if (on) xdg_toplevel_set_maximized(w->toplevel);
    else xdg_toplevel_unset_maximized(w->toplevel);
    wlplat_flush();
}

/* A Wayland compositor owns the decorations (xdg-decoration negotiates server-side ones) and there is
 * no fullscreen request for a window the compositor did not make fullscreen; xdg_toplevel has
 * set_fullscreen, which is the closest equivalent.  A client cannot ask for "no title bar" the way
 * _MOTIF_WM_HINTS does, so only the fullscreen half is honoured. */
void wlplat_window_set_frame(uint32_t win, int decorated, int fullscreen) {
    W_GUARD();
    (void)decorated;
    if (W.state != 2 || !win) return;
    struct wlwin *w = win_by_id(win);
    if (!w || !w->toplevel) return;
    if (fullscreen) xdg_toplevel_set_fullscreen(w->toplevel, NULL);
    else xdg_toplevel_unset_fullscreen(w->toplevel);
    wlplat_flush();
}

void wlplat_window_get_pos(uint32_t win, int *x, int *y) {
    W_GUARD();
    struct wlwin *w = win_by_id(win);
    int ox = w ? w->x : 0, oy = w ? w->y : 0;
    if (w) win_origin(w, &ox, &oy);
    if (x) *x = ox;
    if (y) *y = oy;
}

/* Saves a paint that could not be submitted.  Only one can be pending: a newer paint of the same
 * window replaces it (the newest pixels are the ones that should reach the screen). */
static void win_stash_pending(struct wlwin *w, const aw_surface *s, const RECT *r) {
    size_t need = (size_t)s->w * (size_t)s->h * 4;
    if (!w->pending_px || w->pending_pxsize < need) {
        uint32_t *np = realloc(w->pending_px, need);
        if (!np) return; /* out of memory: the frame is lost, but nothing is corrupted */
        w->pending_px = np;
        w->pending_pxsize = need;
    }
    for (int y = 0; y < s->h; y++)
        memcpy(w->pending_px + (size_t)y * s->w, surface_row(s, y), (size_t)s->w * 4);
    memset(&w->pending_copy, 0, sizeof w->pending_copy);
    w->pending_copy.px = w->pending_px;
    w->pending_copy.w = s->w;
    w->pending_copy.h = s->h;
    w->pending_copy.stride = s->w;
    w->pending_surf = &w->pending_copy;
    if (r) w->pending_rect = *r;
    else {
        w->pending_rect.left = 0;
        w->pending_rect.top = 0;
        w->pending_rect.right = s->w;
        w->pending_rect.bottom = s->h;
    }
    w->pending_put = 1;
}

static void wlplat_put_inner(uint32_t win, const aw_surface *s, const RECT *r);

/* Submits a paint that was waiting for a buffer.  Called from the buffer release listener. */
static void win_flush_pending(struct wlwin *w) {
    if (!w->pending_put || !w->pending_surf) return;
    aw_surface *s = w->pending_surf;
    RECT r = w->pending_rect;
    w->pending_put = 0;
    w->pending_surf = NULL;
    wlplat_put_inner(w->id, s, &r);
}

void wlplat_put(uint32_t win, const aw_surface *s, const RECT *r) { wlplat_put_inner(win, s, r); }

static void wlplat_put_inner(uint32_t win, const aw_surface *s, const RECT *r) {
    W_GUARD();
    if (W.state != 2 || !win || !s) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    /* The buffer belongs to the window, so its size comes from the window, not from the surface:
     * user32 hands over whatever back buffer it has, which can be larger than the visible window
     * (e.g. right after a resize, before the surface is reallocated).  Sizing to the surface would
     * make the window spontaneously grow. */
    struct wlbuf *buf = win_get_buffer(w, w->w, w->h);
    if (!buf) {
        /* Every buffer is still held by the compositor.  Dropping the frame silently is wrong: the
         * caller (aw_flush_all) clears the dirty region as soon as this returns, so nobody will ask
         * for this rectangle again and the window keeps showing the previous frame -- permanently, if
         * this was the last repaint.  Keep a copy of the pixels and submit them when a buffer is
         * released (buffer_release -> win_flush_pending). */
        win_stash_pending(w, s, r);
        return;
    }
    int x0 = 0, y0 = 0, x1 = buf->w, y1 = buf->h;
    if (r) {
        if (r->left > x0) x0 = (int)r->left;
        if (r->top > y0) y0 = (int)r->top;
        if (r->right < x1) x1 = (int)r->right;
        if (r->bottom < y1) y1 = (int)r->bottom;
    }
    /* the source surface may be smaller than the window: clip to both */
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x0 >= x1 || y0 >= y1) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    /* Unlike an X11 window, which keeps its own contents on the server, a wl_surface shows exactly the
     * buffer that was last attached: the whole window must be in that buffer every time.  Copying only
     * the dirty rectangle (which is all user32 asks for) would leave everything else showing whatever
     * the new buffer happened to contain -- zeroed shm pages, i.e. a black window.  So the full window
     * area is copied, and only the dirty rectangle is marked damaged, which is still the efficient
     * case: the rest of the new buffer is identical to what the compositor is already showing. */
    int cw = buf->w < s->w ? buf->w : s->w;
    int ch = buf->h < s->h ? buf->h : s->h;
    for (int y = 0; y < ch; y++)
        memcpy(buf->px + (size_t)y * buf->w, surface_row(s, y), (size_t)cw * 4);
    w->front = buf;
    if (w->visible && w->configured) {
        wl_surface_attach(w->surface, buf->buffer, 0, 0);
        surface_damage(w, x0, y0, x1 - x0, y1 - y0);
        wl_surface_commit(w->surface);
        buf->busy = 1;
    }
}

void wlplat_flush(void) {
    W_GUARD();
    if (W.state == 2 && W.dpy) wl_display_flush(W.dpy);
}

void wlplat_wakeup(void) {
    if (W.state != 2) return;
    char c = 1;
    ssize_t r = write(W.wake_w, &c, 1);
    (void)r;
}

/* Extra descriptors (Winsock sockets) watched by the blocking wait, as in x11.c. */
#define FD_SRC_MAX 4
#define FD_SRC_ENTRIES 256
static struct {
    int (*fill)(struct pollfd *, int);
    void (*ready)(struct pollfd *, int);
} fd_src[FD_SRC_MAX];
static volatile int fd_src_n;

void wlplat_add_fd_source(int (*fill)(struct pollfd *, int), void (*ready)(struct pollfd *, int)) {
    int n = fd_src_n;
    if (n >= FD_SRC_MAX) return;
    fd_src[n].fill = fill;
    fd_src[n].ready = ready;
    __sync_synchronize();
    fd_src_n = n + 1;
}

/* Waits for data on the connection, the wake pipe or a fd source.  1 Wayland data, 2 wake-up,
 * 3 a fd source ran, 0 nothing. */
static int wait_events(int timeout_ms) {
    struct pollfd pf[2 + FD_SRC_ENTRIES];
    int off[FD_SRC_MAX], cnt[FD_SRC_MAX], ns = fd_src_n, np = 2;
    pf[0].fd = W.fd;
    pf[0].events = POLLIN;
    pf[0].revents = 0;
    pf[1].fd = W.wake_r;
    pf[1].events = POLLIN;
    pf[1].revents = 0;
    for (int i = 0; i < ns; i++) {
        off[i] = np;
        cnt[i] = fd_src[i].fill(pf + np, 2 + FD_SRC_ENTRIES - np);
        if (cnt[i] < 0) cnt[i] = 0;
        np += cnt[i];
    }
    int n = poll(pf, (nfds_t)np, timeout_ms);
    if (n <= 0) return 0;
    int r = 0;
    if (pf[1].revents & POLLIN) {
        char junk[64];
        while (read(W.wake_r, junk, sizeof junk) > 0) {
        }
        r = 2;
    } else if (pf[0].revents) {
        W_GUARD();
        if (W.dpy) {
            if (wl_display_prepare_read(W.dpy) == 0) {
                /* POLLHUP: the compositor closed the socket.  read_events() turns that into the display
                 * error, which conn_check() then reports instead of spinning. */
                if ((pf[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_read_events(W.dpy) == 0)
                    wl_display_dispatch_pending(W.dpy);
                else
                    wl_display_cancel_read(W.dpy);
            } else {
                wl_display_dispatch_pending(W.dpy);
            }
        }
        r = 1;
    }
    conn_check();
    for (int i = 0; i < ns; i++)
        if (cnt[i]) {
            fd_src[i].ready(pf + off[i], cnt[i]);
            if (!r) r = 3;
        }
    return r;
}

int wlplat_poll(aw_plat_event *ev, int timeout_ms) {
    if (W.state != 2) return 0;
    int64_t end = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    for (;;) {
        {
            W_GUARD();
            /* The reconcile must not overtake queued events: with [other, pressX] still queued and the
             * release of X dropped, keymap_sync() would see X as not held while user32 has not yet
             * marked it down, do nothing, and the queued press would stick down for good. */
            if (q_need_reconcile && !qcount) {
                q_need_reconcile = 0;
                memset(ev, 0, sizeof *ev);
                ev->type = PEV_KEYMAP;
                ev->time = (uint32_t)now_ms();
                return 1;
            }
            if (q_pop(ev)) return 1;
            drain();
            if (q_need_reconcile && !qcount) {
                q_need_reconcile = 0;
                memset(ev, 0, sizeof *ev);
                ev->type = PEV_KEYMAP;
                ev->time = (uint32_t)now_ms();
                return 1;
            }
            if (q_pop(ev)) return 1;
            /* A held key repeats from here, because the compositor will not send the repeats: clone
             * the KEYDOWN (marked as a repeat so user32 fills bit 30 of lParam) on the configured
             * schedule.  Doing it while no queued event is waiting keeps the ordering natural. */
            if (W.repeat_pending && W.repeat_rate > 0 && now_ms() >= W.repeat_next) {
                aw_plat_event rep = W.repeat_ev;
                rep.is_repeat = 1;
                rep.time = (uint32_t)now_ms();
                W.repeat_next = now_ms() + (W.repeat_rate > 0 ? 1000 / W.repeat_rate : 1000);
                *ev = rep;
                return 1;
            }
        }
        int rem = -1;
        if (end >= 0) {
            int64_t r = end - now_ms();
            rem = r > 0 ? (int)r : 0;
        }
        /* never sleep past the next repeat, or the key would feel like it stutters */
        if (W.repeat_pending && W.repeat_rate > 0) {
            int64_t until = W.repeat_next - now_ms();
            int r = until > 0 ? (int)until : 0;
            if (rem < 0 || r < rem) rem = r;
        }
        int w = wait_events(rem);
        if (w == 2 || w == 3) return 0;
        if (w == 0) {
            W_GUARD();
            return q_pop(ev);
        }
    }
}

/* Wayland does not tell a client where the pointer is unless it is over one of its surfaces. */
void wlplat_cursor_pos(int *x, int *y) {
    W_GUARD();
    uint32_t id = (uint32_t)W.last_pointer_win;
    struct wlwin *w = id ? win_by_id(id) : NULL;
    if (w) {
        int ox, oy;
        win_origin(w, &ox, &oy);
        *x = ox + W.last_pointer_x;
        *y = oy + W.last_pointer_y;
    } else {
        *x = 0;
        *y = 0;
    }
}

/* The keys held right now, as PC set-1 scancodes: user32 releases whatever it thinks is down when the
 * focus moves, because the release event may have gone to another client (a window manager grab during
 * Alt+Tab takes it).  wl_keyboard.enter reports the set, so this is exact rather than guessed. */
void wlplat_keymap_held(uint8_t held[512]) {
    W_GUARD();
    memset(held, 0, 512);
    if (W.state != 2) return;
    for (unsigned code = 0; code < sizeof W.key_held; code++) {
        if (!W.key_held[code]) continue;
        int sc = aw_scancode_of_evdev(code);
        if (sc > 0 && sc < 512) held[sc] = 1;
    }
}

/* Wayland has no raw-motion event: a compositor delivers pointer deltas only as relative events
 * through zwp_relative_pointer_v1, which this backend does not bind, so a game that recenters the
 * pointer every frame cannot get the device's own motion.  Reporting "not available" makes
 * user32 fall back to the motion it already synthesizes from pointer positions. */
int wlplat_raw_motion(int on) {
    W_GUARD();
    (void)on;
    return 0;
}

void wlplat_screen_size(int *w, int *h) {
    *w = W.state == 2 ? W.screen_w : 0;
    *h = W.state == 2 ? W.screen_h : 0;
    if (!*w) *w = 1024;
    if (!*h) *h = 768;
}

/* ======================================================================
 * Cursors
 * ====================================================================== */
/* Windows IDC_* -> wp_cursor_shape_v1 shape (the CSS cursor names Wayland adopted). */
static int shape_for_idc(int idc) {
    switch (idc) {
    case 32512: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;      /* IDC_ARROW */
    case 32513: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;         /* IDC_IBEAM */
    case 32514: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT;         /* IDC_WAIT */
    case 32515: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;    /* IDC_CROSS */
    case 32516: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;     /* IDC_UPARROW */
    case 32640: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE;         /* IDC_SIZE */
    case 32641: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;      /* IDC_ICON */
    case 32642: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;  /* IDC_SIZENWSE */
    case 32643: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;  /* IDC_SIZENESW */
    case 32644: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;    /* IDC_SIZEWE */
    case 32645: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;    /* IDC_SIZENS */
    case 32646: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE;         /* IDC_SIZEALL */
    case 32648: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;  /* IDC_NO */
    case 32649: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;      /* IDC_HAND */
    case 32650: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS;     /* IDC_APPSTARTING */
    case 32651: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP;         /* IDC_HELP */
    default: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
}

/* One device for the seat's pointer, created on first use: set_shape is called on every mouse move
 * over a different control, and a get/destroy pair per call is a round trip per pixel. */
static void set_shape(struct wlwin *w, int shape) {
    (void)w;
    if (!W.pointer || !W.cursor_mgr) return;
    if (!W.cursor_dev)
        W.cursor_dev = wp_cursor_shape_manager_v1_get_pointer(W.cursor_mgr, W.pointer);
    if (W.cursor_dev) wp_cursor_shape_device_v1_set_shape(W.cursor_dev, W.pointer_serial, (uint32_t)shape);
}

/* With no cursor-shape protocol there is no portable way to set a cursor from raw pixels in the core
 * protocol (it needs wl_cursor / a theme).  The compositor keeps its default cursor then. */
void wlplat_set_cursor(uint32_t win, int idc) {
    W_GUARD();
    if (W.state != 2) return;
    struct wlwin *w = win_by_id(win);
    if (!w) return;
    if (idc == PLAT_CURSOR_HIDDEN) {
        /* A NULL surface is the protocol's "hide the cursor" (no buffer attached = nothing drawn), and
         * the surface must outlive the request: destroying it right after set_cursor would leave the
         * compositor holding a dangling resource id.  Create it once and keep it. */
        if (W.pointer) {
            if (!W.blank_cursor && W.compositor)
                W.blank_cursor = wl_compositor_create_surface(W.compositor);
            wl_pointer_set_cursor(W.pointer, W.pointer_serial, W.blank_cursor, 0, 0);
        }
        return;
    }
    set_shape(w, shape_for_idc(idc ? idc : 32512));
}

uint32_t wlplat_cursor_create_argb(const uint32_t *argb, int w, int h, int hotx, int hoty) {
    W_GUARD();
    (void)argb; (void)w; (void)h; (void)hotx; (void)hoty;
    if (W.state != 2) return 0;
    /* Cursor images need a wl_shm-backed surface plus set_cursor; without a shape theme the compositor
     * default is used instead, so report "no cursor" and let user32 fall back to a named one. */
    return 0;
}
void wlplat_cursor_free(uint32_t cid) { (void)cid; }

void wlplat_set_cursor_id(uint32_t win, uint32_t cid) {
    (void)win;
    (void)cid;
    /* no pixel cursors on this backend: aw_apply_cursor falls back to the IDC_* shape */
}

/* Retained window content for layered windows (user32_layered.c).  X11 keeps the composed image as a
 * background pixmap so the server repaints the window itself after a reparent or a workspace switch;
 * a Wayland surface has no such background.  The content is simply painted, which is all a Wayland
 * client can do: the compositor keeps the buffer it was given, so the window stays painted. */
void wlplat_window_set_content(uint32_t win, const aw_surface *s, const RECT *r) {
    wlplat_put(win, s, r);
}

/* ======================================================================
 * Child surfaces for GPU presentation (vulkan_1.c)
 *
 * A Vulkan swap chain needs a native window to present into; on Wayland that is a wl_surface of the
 * client's own, and the compositor places it independently of the parent (there is no child window).
 * Vulkan on Wayland is not wired up here, so the backend reports "no child window" and vulkan_1.c
 * keeps its X11 path.
 * ====================================================================== */
uint32_t wlplat_child_create(uint32_t parent, int x, int y, int w, int h, int visible) {
    (void)parent; (void)x; (void)y; (void)w; (void)h; (void)visible;
    return 0;
}
void wlplat_child_configure(uint32_t win, int x, int y, int w, int h, int visible) {
    (void)win; (void)x; (void)y; (void)w; (void)h; (void)visible;
}
/* _NET_WM_BYPASS_COMPOSITOR is an X11 hint; Wayland always composites. */
void wlplat_window_bypass_compositor(uint32_t win, int mode) { (void)win; (void)mode; }
/* Round trip: send everything buffered and wait until the compositor has handled it.  A client that
 * has not finished its initial configure has nothing to sync with yet. */
void wlplat_sync(void) {
    W_GUARD();
    if (W.state != 2) return;
    wlplat_flush();
    if (W.dpy) wl_display_roundtrip(W.dpy);
}
/* The default visual id is an X11 concept: a Wayland client never names one. */
uint32_t wlplat_root_visual(void) { return 0; }

/* ======================================================================
 * Pointer confinement / warping / opacity / bell
 * ====================================================================== */
/* The compositor can drop a oneshot confinement on its own (alt-tab, a shell gesture).  The proxy is
 * then defunct and cannot be reactivated, so keeping it would make the next confine request report
 * success while the pointer is in fact free.  Clear it here and let the next request create a new one. */
static void confined_unconfined(void *data, struct zwp_confined_pointer_v1 *p) {
    (void)data;
    if (W.confined_pointer == p) {
        zwp_confined_pointer_v1_destroy(p);
        W.confined_pointer = NULL;
        W.confined_surface = NULL;
    }
}
static void confined_confined(void *data, struct zwp_confined_pointer_v1 *p) {
    (void)data; (void)p;
}
/* Both slots are provided: libwayland calls a listener slot unconditionally, so a NULL entry crashes
 * on the first event of that kind rather than being ignored. */
static const struct zwp_confined_pointer_v1_listener confined_listener = {
    .confined = confined_confined,
    .unconfined = confined_unconfined,
};

int wlplat_confine_pointer(uint32_t win, int on) {
    W_GUARD();
    if (W.state != 2) return 0;
    /* Releasing needs no live window (the X11 backend has the same contract): a call with the id of
     * a window that is already gone must still drop the confinement, or the pointer stays trapped. */
    if (!on || !win) {
        if (W.confined_pointer) {
            zwp_confined_pointer_v1_destroy(W.confined_pointer);
            W.confined_pointer = NULL;
            W.confined_surface = NULL;
        }
        return 1;
    }
    struct wlwin *w = win_by_id(win);
    if (!w) return 0;
    if (!W.pointer_constraints || !W.pointer) return 0;
    /* A confinement belongs to one surface.  Asking for another window while the first one is confined
     * must not report success for a lock that sits on the other window. */
    if (W.confined_pointer) {
        if (W.confined_surface == w->surface) return 1;
        zwp_confined_pointer_v1_destroy(W.confined_pointer);
        W.confined_pointer = NULL;
        W.confined_surface = NULL;
    }
    W.confined_pointer = zwp_pointer_constraints_v1_confine_pointer(
        W.pointer_constraints, w->surface, W.pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    if (!W.confined_pointer) return 0;
    W.confined_surface = w->surface;
    zwp_confined_pointer_v1_add_listener(W.confined_pointer, &confined_listener, NULL);
    return 1;
}

/* Wayland has no request to move the pointer; games that recentre it must cope (as with any Wayland
 * client).  The position is tracked so GetCursorPos still reports something sensible. */
void wlplat_warp_pointer(int x, int y) {
    (void)x;
    (void)y;
}

void wlplat_window_set_opacity(uint32_t win, int alpha) {
    (void)win;
    (void)alpha; /* transparent windows need wl_surface opaque region + ARGB buffers; not exposed */
}

void wlplat_bell(void) {
    W_GUARD();
    /* xdg-system-bell is not universally available; there is no core-protocol bell. */
}

/* ======================================================================
 * Clipboard
 * ====================================================================== */
/* Our own selection, if we still own one.  A source is only "ours" until the compositor cancels it,
 * which is exactly when another client takes the clipboard; source_cancelled() frees the text then, so
 * this cannot return text the user has already replaced. */
static char *clip_own_text(void) {
    /* Only the *current* selection.  A superseded source still exists until its slot is reused (the
     * compositor may not have cancelled it yet), and returning its text would hand back an older copy
     * than the one the user just made. */
    if (W.clip_current < 0) return NULL;
    struct clip_src *cs = &W.clip_srcs[W.clip_current];
    return cs->src && cs->text ? cs->text : NULL;
}

void wlplat_clipboard_set(const char *utf8) {
    W_GUARD();
    if (!wlplat_init()) return;
    if (!utf8) {
        /* Releasing the selection: the compositor sends cancelled, which frees the text.  Until then
         * there is nothing to hand out, so clear our own copies first. */
        for (size_t i = 0; i < sizeof W.clip_srcs / sizeof W.clip_srcs[0]; i++) {
            if (!W.clip_srcs[i].src) continue;
            if (W.data_device) wl_data_device_set_selection(W.data_device, NULL, W.input_serial);
            clip_src_free(&W.clip_srcs[i]);
            W.clip_current = -1;
        }
        wlplat_flush();
        return;
    }
    if (!W.data_device || !W.ddm) return;
    /* A wl_data_source may be submitted to set_selection exactly once; a second copy must use a new
     * one, so pick a free slot from the ring (all four are in use only after four copies with no
     * cancellation in between, which means the compositor is not answering: reuse the oldest). */
    struct clip_src *cs = NULL;
    for (size_t i = 0; i < sizeof W.clip_srcs / sizeof W.clip_srcs[0]; i++) {
        struct clip_src *c = &W.clip_srcs[(W.clip_next_src + (int)i) %
                                          (int)(sizeof W.clip_srcs / sizeof W.clip_srcs[0])];
        if (!c->src) {
            cs = c;
            break;
        }
    }
    if (!cs) cs = &W.clip_srcs[W.clip_next_src];
    W.clip_next_src = (int)((cs - W.clip_srcs) + 1) % (int)(sizeof W.clip_srcs / sizeof W.clip_srcs[0]);
    if (W.clip_current >= 0 && &W.clip_srcs[W.clip_current] == cs) W.clip_current = -1;
    clip_src_free(cs);
    cs->src = wl_data_device_manager_create_data_source(W.ddm);
    if (!cs->src) return;
    cs->text = strdup(utf8);
    wl_data_source_add_listener(cs->src, &source_listener, NULL);
    for (int i = 0; clip_text_mimes[i]; i++) wl_data_source_offer(cs->src, clip_text_mimes[i]);
    wl_data_device_set_selection(W.data_device, cs->src, W.input_serial);
    W.clip_current = (int)(cs - W.clip_srcs);
    wlplat_flush();
}

/* Reads the selection: accept the offer the compositor announced, then read the bytes the owner
 * writes into a pipe.  Wayland delivers that data as plain fd traffic, so this pumps the connection
 * itself until EOF, a short timeout or the size cap. */
char *wlplat_clipboard_get(void) {
    W_GUARD();
    if (!wlplat_init() || !W.data_device) return NULL;
    char *own = clip_own_text();
    if (own) return strdup(own);
    /* The type must be one this offer advertised; it is chosen per offer, so a replacement selection
     * cannot leave us asking the new owner for a type only the previous one had. */
    if (!W.clip_offer) return NULL;
    const char *mime = W.clip_offer_mime;
    if (!mime) mime = wl_data_offer_get_user_data(W.clip_offer);
    if (!mime) return NULL;
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return NULL;
    wl_data_offer_accept(W.clip_offer, W.input_serial, mime);
    wl_data_offer_receive(W.clip_offer, mime, p[1]);
    close(p[1]);
    wlplat_flush();

    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(p[0]);
        return NULL;
    }
    int64_t deadline = now_ms() + 1000; /* a selection that does not arrive in a second is not coming */
    for (;;) {
        int64_t rem = deadline - now_ms();
        if (rem <= 0) break;
        struct pollfd pf[2] = {{p[0], POLLIN, 0}, {W.fd, POLLIN, 0}};
        int r = poll(pf, 2, (int)rem);
        if (r <= 0) break;
        if (pf[1].revents) drain(); /* keep acks flowing; the owner may need them */
        if (pf[0].revents & (POLLIN | POLLHUP)) {
            if (n + 4096 > cap) {
                cap *= 2;
                char *nb = realloc(buf, cap);
                if (!nb) break;
                buf = nb;
            }
            ssize_t got = read(p[0], buf + n, cap - n - 1);
            if (got <= 0) break;
            n += (size_t)got;
            if (n > (1u << 20)) break; /* 1 MB cap: text only */
        }
    }
    close(p[0]);
    buf[n] = 0;
    if (!n) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* ======================================================================
 * System tray
 * ====================================================================== */
/* Wayland replaced XEmbed with the (unratified) StatusNotifierItem D-Bus protocol, which needs a
 * D-Bus connection and a host that publishes org.kde.StatusNotifierWatcher.  Reporting "no tray"
 * makes user32's Shell_NotifyIcon fall back cleanly instead of hanging. */
uint32_t wlplat_tray_add(int *icon_size) {
    if (icon_size) *icon_size = 0;
    return 0;
}
void wlplat_tray_remove(uint32_t win) { (void)win; }
void wlplat_tray_draw(uint32_t win, const uint32_t *argb, int w, int h) {
    (void)win; (void)argb; (void)w; (void)h;
}

/* Wayland grabs are implicit: an xdg_popup with grab() keeps pointer and keyboard until it is
 * destroyed, so there is nothing to request or release here.  Reporting success keeps user32's
 * SetCapture bookkeeping happy; the popup protocol does the real work. */
int wlplat_grab(uint32_t win, int on) {
    (void)win;
    (void)on;
    return W.state == 2;
}

/* ======================================================================
 * Backend vtable (plat.c dispatch)
 * ====================================================================== */
const aw_backend aw_backend_wayland = {
    .name = "wayland",
    .probe = wayland_probe,
    .init = wlplat_init,
    .fd = wlplat_fd,
    .window_create = wlplat_window_create,
    .window_destroy = wlplat_window_destroy,
    .window_show = wlplat_window_show,
    .window_move = wlplat_window_move,
    .window_set_title = wlplat_window_set_title,
    .window_set_icon = wlplat_window_set_icon,
    .window_set_resizable = wlplat_window_set_resizable,
    .window_set_size_limits = wlplat_window_set_size_limits,
    .window_activate = wlplat_window_activate,
    .window_minimize = wlplat_window_minimize,
    .window_maximize = wlplat_window_maximize,
    .window_set_frame = wlplat_window_set_frame,
    .window_get_pos = wlplat_window_get_pos,
    .put = wlplat_put,
    .window_set_content = wlplat_window_set_content,
    .flush = wlplat_flush,
    .poll = wlplat_poll,
    .wakeup = wlplat_wakeup,
    .add_fd_source = wlplat_add_fd_source,
    .cursor_pos = wlplat_cursor_pos,
    .keymap_held = wlplat_keymap_held,
    .raw_motion = wlplat_raw_motion,
    .screen_size = wlplat_screen_size,
    .set_cursor = wlplat_set_cursor,
    .grab = wlplat_grab,
    .clipboard_set = wlplat_clipboard_set,
    .clipboard_get = wlplat_clipboard_get,
    .tray_add = wlplat_tray_add,
    .tray_remove = wlplat_tray_remove,
    .tray_draw = wlplat_tray_draw,
    .bell = wlplat_bell,
    .confine_pointer = wlplat_confine_pointer,
    .warp_pointer = wlplat_warp_pointer,
    .window_set_opacity = wlplat_window_set_opacity,
    .cursor_create_argb = wlplat_cursor_create_argb,
    .cursor_free = wlplat_cursor_free,
    .set_cursor_id = wlplat_set_cursor_id,
    .child_create = wlplat_child_create,
    .window_bypass_compositor = wlplat_window_bypass_compositor,
    .child_configure = wlplat_child_configure,
    .sync = wlplat_sync,
    .root_visual = wlplat_root_visual,
};
