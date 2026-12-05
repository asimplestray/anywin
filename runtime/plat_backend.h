/* Backend interface between plat.c (the gui.h plat_* dispatcher) and the two platform implementations.
 * Native SysV ABI, internal to the runtime.  Not part of gui.h: only plat.c includes this. */
#ifndef AW_PLAT_BACKEND_H
#define AW_PLAT_BACKEND_H
#include "gui.h"

typedef struct aw_backend {
    const char *name;
    /* probe: 1 when this backend can connect right now (used to pick Wayland without failing hard) */
    int (*probe)(void);
    int (*init)(void);
    int (*fd)(void);
    uint32_t (*window_create)(int x, int y, int w, int h, int kind, uint32_t owner);
    void (*window_destroy)(uint32_t win);
    void (*window_show)(uint32_t win, int show);
    void (*window_move)(uint32_t win, int x, int y, int w, int h);
    void (*window_set_title)(uint32_t win, const char *utf8);
    void (*window_set_icon)(uint32_t win, const uint32_t *argb, int w, int h);
    void (*window_set_resizable)(uint32_t win, int resizable);
    void (*window_set_size_limits)(uint32_t win, int minw, int minh, int maxw, int maxh);
    void (*window_activate)(uint32_t win);
    void (*window_minimize)(uint32_t win);
    void (*window_maximize)(uint32_t win, int on);
    void (*window_set_frame)(uint32_t win, int decorated, int fullscreen);
    void (*window_get_pos)(uint32_t win, int *x, int *y);
    void (*put)(uint32_t win, const aw_surface *s, const RECT *r);
    void (*window_set_content)(uint32_t win, const aw_surface *s, const RECT *r);
    void (*flush)(void);
    int (*poll)(aw_plat_event *ev, int timeout_ms);
    void (*wakeup)(void);
    void (*add_fd_source)(int (*fill)(struct pollfd *, int), void (*ready)(struct pollfd *, int));
    void (*cursor_pos)(int *x, int *y);
    void (*keymap_held)(uint8_t held[512]);
    int (*raw_motion)(int on);
    void (*screen_size)(int *w, int *h);
    void (*set_cursor)(uint32_t win, int idc);
    int (*grab)(uint32_t win, int on);
    void (*clipboard_set)(const char *utf8);
    char *(*clipboard_get)(void);
    uint32_t (*tray_add)(int *icon_size);
    void (*tray_remove)(uint32_t win);
    void (*tray_draw)(uint32_t win, const uint32_t *argb, int w, int h);
    void (*bell)(void);
    int (*confine_pointer)(uint32_t win, int on);
    void (*warp_pointer)(int x, int y);
    void (*window_set_opacity)(uint32_t win, int alpha);
    uint32_t (*cursor_create_argb)(const uint32_t *argb, int w, int h, int hotx, int hoty);
    void (*cursor_free)(uint32_t cid);
    void (*set_cursor_id)(uint32_t win, uint32_t cid);
    uint32_t (*child_create)(uint32_t parent, int x, int y, int w, int h, int visible);
    void (*window_bypass_compositor)(uint32_t win, int mode);
    void (*child_configure)(uint32_t win, int x, int y, int w, int h, int visible);
    void (*sync)(void);
    uint32_t (*root_visual)(void);
} aw_backend;

extern const aw_backend aw_backend_x11;
extern const aw_backend aw_backend_wayland;

int aw_backend_wayland_try(void);   /* 1 when a Wayland compositor is reachable now */
const char *plat_backend_name(void);/* "wayland" / "x11", for diagnostics */

/* x11.c / wayland.c entry points (the vtable points into these). */
int  x11plat_init(void);
int  x11plat_fd(void);
uint32_t x11plat_window_create(int x, int y, int w, int h, int kind, uint32_t owner);
void x11plat_window_destroy(uint32_t win);
void x11plat_window_show(uint32_t win, int show);
void x11plat_window_move(uint32_t win, int x, int y, int w, int h);
void x11plat_window_set_title(uint32_t win, const char *utf8);
void x11plat_window_set_icon(uint32_t win, const uint32_t *argb, int w, int h);
void x11plat_window_set_resizable(uint32_t win, int resizable);
void x11plat_window_set_size_limits(uint32_t win, int minw, int minh, int maxw, int maxh);
void x11plat_window_activate(uint32_t win);
void x11plat_window_minimize(uint32_t win);
void x11plat_window_maximize(uint32_t win, int on);
void x11plat_window_set_frame(uint32_t win, int decorated, int fullscreen);
void x11plat_window_get_pos(uint32_t win, int *x, int *y);
void x11plat_put(uint32_t win, const aw_surface *s, const RECT *r);
void x11plat_window_set_content(uint32_t win, const aw_surface *s, const RECT *r);
void x11plat_flush(void);
int  x11plat_poll(aw_plat_event *ev, int timeout_ms);
void x11plat_wakeup(void);
void x11plat_add_fd_source(int (*fill)(struct pollfd *, int), void (*ready)(struct pollfd *, int));
void x11plat_cursor_pos(int *x, int *y);
void x11plat_keymap_held(uint8_t held[512]);
int  x11plat_raw_motion(int on);
void x11plat_screen_size(int *w, int *h);
void x11plat_set_cursor(uint32_t win, int idc);
int  x11plat_grab(uint32_t win, int on);
void x11plat_clipboard_set(const char *utf8);
char *x11plat_clipboard_get(void);
uint32_t x11plat_tray_add(int *icon_size);
void x11plat_tray_remove(uint32_t win);
void x11plat_tray_draw(uint32_t win, const uint32_t *argb, int w, int h);
void x11plat_bell(void);
int  x11plat_confine_pointer(uint32_t win, int on);
void x11plat_warp_pointer(int x, int y);
void x11plat_window_set_opacity(uint32_t win, int alpha);
uint32_t x11plat_cursor_create_argb(const uint32_t *argb, int w, int h, int hotx, int hoty);
void x11plat_cursor_free(uint32_t cid);
void x11plat_set_cursor_id(uint32_t win, uint32_t cid);
uint32_t x11plat_child_create(uint32_t parent, int x, int y, int w, int h, int visible);
void x11plat_window_bypass_compositor(uint32_t win, int mode);
void x11plat_child_configure(uint32_t win, int x, int y, int w, int h, int visible);
void x11plat_sync(void);
uint32_t x11plat_root_visual(void);

int  wlplat_init(void);
int  wlplat_fd(void);
uint32_t wlplat_window_create(int x, int y, int w, int h, int kind, uint32_t owner);
void wlplat_window_destroy(uint32_t win);
void wlplat_window_show(uint32_t win, int show);
void wlplat_window_move(uint32_t win, int x, int y, int w, int h);
void wlplat_window_set_title(uint32_t win, const char *utf8);
void wlplat_window_set_icon(uint32_t win, const uint32_t *argb, int w, int h);
void wlplat_window_set_resizable(uint32_t win, int resizable);
void wlplat_window_set_size_limits(uint32_t win, int minw, int minh, int maxw, int maxh);
void wlplat_window_activate(uint32_t win);
void wlplat_window_minimize(uint32_t win);
void wlplat_window_maximize(uint32_t win, int on);
void wlplat_window_set_frame(uint32_t win, int decorated, int fullscreen);
void wlplat_window_get_pos(uint32_t win, int *x, int *y);
void wlplat_put(uint32_t win, const aw_surface *s, const RECT *r);
void wlplat_window_set_content(uint32_t win, const aw_surface *s, const RECT *r);
void wlplat_flush(void);
int  wlplat_poll(aw_plat_event *ev, int timeout_ms);
void wlplat_wakeup(void);
void wlplat_add_fd_source(int (*fill)(struct pollfd *, int), void (*ready)(struct pollfd *, int));
void wlplat_cursor_pos(int *x, int *y);
void wlplat_keymap_held(uint8_t held[512]);
int  wlplat_raw_motion(int on);
void wlplat_screen_size(int *w, int *h);
void wlplat_set_cursor(uint32_t win, int idc);
int  wlplat_grab(uint32_t win, int on);
void wlplat_clipboard_set(const char *utf8);
char *wlplat_clipboard_get(void);
uint32_t wlplat_tray_add(int *icon_size);
void wlplat_tray_remove(uint32_t win);
void wlplat_tray_draw(uint32_t win, const uint32_t *argb, int w, int h);
void wlplat_bell(void);
int  wlplat_confine_pointer(uint32_t win, int on);
void wlplat_warp_pointer(int x, int y);
void wlplat_window_set_opacity(uint32_t win, int alpha);
uint32_t wlplat_cursor_create_argb(const uint32_t *argb, int w, int h, int hotx, int hoty);
void wlplat_cursor_free(uint32_t cid);
void wlplat_set_cursor_id(uint32_t win, uint32_t cid);
uint32_t wlplat_child_create(uint32_t parent, int x, int y, int w, int h, int visible);
void wlplat_window_bypass_compositor(uint32_t win, int mode);
void wlplat_child_configure(uint32_t win, int x, int y, int w, int h, int visible);
void wlplat_sync(void);
uint32_t wlplat_root_visual(void);

#endif
