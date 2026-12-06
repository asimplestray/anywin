/* Platform backend selection: X11 (x11.c) or Wayland (wayland.c).
 *
 * gui.h declares one platform API (plat_*) that user32 and the controls call.  Two native backends
 * implement it: the raw X11 protocol client and the Wayland client.  This file owns the choice:
 *
 *   ANYWIN_BACKEND=x11|wayland   force one (it then fails instead of falling back)
 *   otherwise, when WAYLAND_DISPLAY (or XDG_SESSION_TYPE=wayland with a Wayland socket) is set and a
 *   compositor answers, Wayland; else X11 (DISPLAY).  A Wayland connection that cannot be made falls
 *   back to X11 so a program still starts (XWayland) on a broken Wayland setup.
 *
 * The backends export their entry points as x11plat_* and wlplat_*; nothing outside this file calls
 * them directly.  Window ids (gui.h "uint32_t win") are opaque: X window ids on X11, small indices
 * into the Wayland surface table on Wayland. */
#include "gui.h"
#include "plat_backend.h"
#include <pthread.h>

static const aw_backend *g_be;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static char g_name[16] = "";

/* A GL or Vulkan program presents through the host GPU driver, which needs an X drawable (GLX, or the
 * child window the Vulkan path makes); Wayland offers neither, so a compositor answering must not
 * take priority over the X server that keeps the program working.  The relinker defines
 * __aw_gpu_needs_x11 for exactly those images; without it (static link, plain program) there is
 * nothing to see. */
extern char __aw_gpu_needs_x11[] __attribute__((weak));

static int gpu_needs_x11(void) {
    const char *flag = __aw_gpu_needs_x11;
    return flag && *flag;
}

/* backend probe results are cached: plat_init() is called from every user32 entry point */
static void choose(void)
{
    const char *force = getenv("ANYWIN_BACKEND");
    if (force && *force) {
        if (!strcmp(force, "wayland")) {
            g_be = &aw_backend_wayland;
        } else if (!strcmp(force, "x11")) {
            g_be = &aw_backend_x11;
        } else {
            fprintf(stderr, "anywin: ANYWIN_BACKEND=%s: expected x11 or wayland, using X11\n", force);
            g_be = &aw_backend_x11;
        }
        return;
    }
    const char *xdisplay = getenv("DISPLAY");
    if (gpu_needs_x11() && xdisplay && *xdisplay) {
        g_be = &aw_backend_x11;
        return;
    }
    g_be = aw_backend_wayland_try() ? &aw_backend_wayland : &aw_backend_x11;
}

static const aw_backend *be(void)
{
    pthread_once(&g_once, choose);
    return g_be;
}

const char *plat_backend_name(void)
{
    const aw_backend *b = be();
    if (!g_name[0])
        snprintf(g_name, sizeof g_name, "%s", b == &aw_backend_wayland ? "wayland" : "x11");
    return g_name;
}

int plat_init(void) { return be()->init(); }
int plat_fd(void) { return be()->fd(); }
uint32_t plat_window_create(int x, int y, int w, int h, int kind, uint32_t owner)
{
    return be()->window_create(x, y, w, h, kind, owner);
}
void plat_window_destroy(uint32_t win) { be()->window_destroy(win); }
void plat_window_show(uint32_t win, int show) { be()->window_show(win, show); }
void plat_window_move(uint32_t win, int x, int y, int w, int h) { be()->window_move(win, x, y, w, h); }
void plat_window_set_title(uint32_t win, const char *utf8) { be()->window_set_title(win, utf8); }
void plat_window_set_icon(uint32_t win, const uint32_t *argb, int w, int h)
{
    be()->window_set_icon(win, argb, w, h);
}
void plat_window_set_resizable(uint32_t win, int resizable) { be()->window_set_resizable(win, resizable); }
void plat_window_set_size_limits(uint32_t win, int minw, int minh, int maxw, int maxh)
{
    be()->window_set_size_limits(win, minw, minh, maxw, maxh);
}
void plat_window_activate(uint32_t win) { be()->window_activate(win); }
void plat_window_minimize(uint32_t win) { be()->window_minimize(win); }
void plat_window_maximize(uint32_t win, int on) { be()->window_maximize(win, on); }
void plat_window_set_frame(uint32_t win, int decorated, int fullscreen)
{
    be()->window_set_frame(win, decorated, fullscreen);
}
void plat_window_get_pos(uint32_t win, int *x, int *y) { be()->window_get_pos(win, x, y); }
void plat_put(uint32_t win, const aw_surface *s, const RECT *r) { be()->put(win, s, r); }
void plat_window_set_content(uint32_t win, const aw_surface *s, const RECT *r)
{
    be()->window_set_content(win, s, r);
}
void plat_flush(void) { be()->flush(); }
int plat_poll(aw_plat_event *ev, int timeout_ms) { return be()->poll(ev, timeout_ms); }
void plat_wakeup(void) { be()->wakeup(); }
void plat_add_fd_source(int (*fill)(struct pollfd *, int), void (*ready)(struct pollfd *, int))
{
    be()->add_fd_source(fill, ready);
}
void plat_cursor_pos(int *x, int *y) { be()->cursor_pos(x, y); }
void plat_keymap_held(uint8_t held[512]) { be()->keymap_held(held); }
int plat_raw_motion(int on) { return be()->raw_motion(on); }
void plat_screen_size(int *w, int *h) { be()->screen_size(w, h); }
void plat_set_cursor(uint32_t win, int idc) { be()->set_cursor(win, idc); }
int plat_grab(uint32_t win, int on) { return be()->grab(win, on); }
void plat_clipboard_set(const char *utf8) { be()->clipboard_set(utf8); }
char *plat_clipboard_get(void) { return be()->clipboard_get(); }
uint32_t plat_tray_add(int *icon_size) { return be()->tray_add(icon_size); }
void plat_tray_remove(uint32_t win) { be()->tray_remove(win); }
void plat_tray_draw(uint32_t win, const uint32_t *argb, int w, int h) { be()->tray_draw(win, argb, w, h); }
void plat_bell(void) { be()->bell(); }
int plat_confine_pointer(uint32_t win, int on) { return be()->confine_pointer(win, on); }
void plat_warp_pointer(int x, int y) { be()->warp_pointer(x, y); }
void plat_window_set_opacity(uint32_t win, int alpha) { be()->window_set_opacity(win, alpha); }
uint32_t plat_cursor_create_argb(const uint32_t *argb, int w, int h, int hotx, int hoty)
{
    return be()->cursor_create_argb(argb, w, h, hotx, hoty);
}
void plat_cursor_free(uint32_t cid) { be()->cursor_free(cid); }
void plat_set_cursor_id(uint32_t win, uint32_t cid) { be()->set_cursor_id(win, cid); }
uint32_t plat_child_create(uint32_t parent, int x, int y, int w, int h, int visible)
{
    return be()->child_create(parent, x, y, w, h, visible);
}
void plat_window_bypass_compositor(uint32_t win, int mode) { be()->window_bypass_compositor(win, mode); }
void plat_child_configure(uint32_t win, int x, int y, int w, int h, int visible)
{
    be()->child_configure(win, x, y, w, h, visible);
}
void plat_sync(void) { be()->sync(); }
uint32_t plat_root_visual(void) { return be()->root_visual(); }
