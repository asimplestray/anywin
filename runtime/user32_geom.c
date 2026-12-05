/* user32 core - geometry, visibility, z-order, show/hide, coordinate mapping (S5).
 *
 * Coordinates:
 *   - top-level rect: screen coords; its surface covers the whole rect, origin (0,0).
 *   - child rect: client coords of its parent.
 *   - client rect: relative to the window's own top-left.
 *   - "surface" coords: top-level back-buffer pixels; every drawing region is in these. */
#include "user32_int.h"
#include "aw_api.h"

/* opengl32.c / vulkan_1.c: keep the GL / Vulkan child X windows in step with the window tree (weak) */
extern void aw_gl_sync(HWND any) __attribute__((weak));
extern void aw_vk_sync(HWND any) __attribute__((weak));


#define ERR_INVALID_WINDOW 1400

static aw_win *from(HWND h) { return aw_win_from_hwnd(h); }

void aw_win_origin(const aw_win *w, int *x, int *y)
{
    *x = 0;
    *y = 0;
    if (!w->parent)
        return;
    aw_win *p = from(w->parent);
    if (!p)
        return;
    int cx, cy;
    aw_win_client_origin(p, &cx, &cy);
    *x = cx + w->rect.left;
    *y = cy + w->rect.top;
}

void aw_win_client_origin(const aw_win *w, int *x, int *y)
{
    int ox, oy;
    aw_win_origin(w, &ox, &oy);
    *x = ox + w->client.left;
    *y = oy + w->client.top;
}

void aw_win_surf_rect(const aw_win *w, RECT *r)
{
    int ox, oy;
    aw_win_origin(w, &ox, &oy);
    r->left = ox;
    r->top = oy;
    r->right = ox + (w->rect.right - w->rect.left);
    r->bottom = oy + (w->rect.bottom - w->rect.top);
}

void aw_win_client_surf_rect(const aw_win *w, RECT *r)
{
    int ox, oy;
    aw_win_origin(w, &ox, &oy);
    r->left = ox + w->client.left;
    r->top = oy + w->client.top;
    r->right = ox + w->client.right;
    r->bottom = oy + w->client.bottom;
    if (r->right < r->left) r->right = r->left;
    if (r->bottom < r->top) r->bottom = r->top;
}

/* Screen position of the window's top-left corner. */
void aw_screen_pos(const aw_win *w, int *x, int *y)
{
    if (!w->parent) {
        *x = w->rect.left;
        *y = w->rect.top;
        return;
    }
    aw_win *p = from(w->parent);
    if (!p) {
        *x = w->rect.left;
        *y = w->rect.top;
        return;
    }
    int px, py;
    aw_screen_pos(p, &px, &py);
    *x = px + p->client.left + w->rect.left;
    *y = py + p->client.top + w->rect.top;
}

void aw_screen_client_pos(const aw_win *w, int *x, int *y)
{
    aw_screen_pos(w, x, y);
    *x += w->client.left;
    *y += w->client.top;
}

/* Intersect g (surface coords) with the client areas of the ancestors of w and subtract the
 * siblings stacked above w.  Children of w itself are not handled here. */
void aw_clip_chain(const aw_win *w, aw_region *g)
{
    const aw_win *cur = w;
    for (int guard = 0; guard < AW_MAX_WINDOWS && cur->parent; guard++) {
        aw_win *p = from(cur->parent);
        if (!p)
            break;
        RECT pc;
        aw_win_client_surf_rect(p, &pc);
        rgn_intersect_rect(g, &pc);
        /* siblings above cur hide it only when cur has WS_CLIPSIBLINGS (as on Windows: dialog controls
         * do not have it, so a transparent group box stacked above its controls does not hide them) */
        for (HWND s = p->first_child; s && s != cur->hwnd && (cur->style & WS_CLIPSIBLINGS);) {
            aw_win *sw = from(s);
            if (!sw)
                break;
            if (sw->visible) {
                RECT sr;
                aw_win_surf_rect(sw, &sr);
                rgn_subtract_rect(g, &sr);
            }
            s = sw->next_sib;
        }
        cur = p;
    }
}

int aw_is_visible(const aw_win *w)
{
    for (int guard = 0; w && guard < AW_MAX_WINDOWS; guard++) {
        if (!w->visible)
            return 0;
        if (!w->parent)
            return 1;
        w = from(w->parent);
    }
    return 0;
}

/* Visible part of w's client area, surface coords (children are always clipped out). */
void aw_visible_region(const aw_win *w, aw_region *out)
{
    rgn_clear(out);
    if (!aw_is_visible(w))
        return;
    RECT cr;
    aw_win_client_surf_rect(w, &cr);
    rgn_set_rect(out, &cr);
    aw_clip_chain(w, out);
    /* children are excluded only with WS_CLIPCHILDREN: otherwise the parent's background shows under
     * its transparent children (group boxes, static text), and the children paint over it */
    if (!(w->style & WS_CLIPCHILDREN))
        return;
    for (HWND c = w->first_child; c;) {
        aw_win *cw = from(c);
        if (!cw)
            break;
        if (cw->visible) {
            RECT r;
            aw_win_surf_rect(cw, &r);
            rgn_subtract_rect(out, &r);
        }
        c = cw->next_sib;
    }
}

/* ------------------------------------------------------------------ show / hide */
enum {
    SWC_HIDE = 0, SWC_SHOWNORMAL = 1, SWC_SHOWMINIMIZED = 2, SWC_SHOWMAXIMIZED = 3, SWC_SHOWNOACTIVATE = 4,
    SWC_SHOW = 5, SWC_MINIMIZE = 6, SWC_SHOWMINNOACTIVE = 7, SWC_SHOWNA = 8, SWC_RESTORE = 9,
    SWC_SHOWDEFAULT = 10, SWC_FORCEMINIMIZE = 11
};

/* A child's visible area changed (shown, hidden, moved, raised): siblings overlapping `area`
 * (parent-client coords) may now be exposed or covered, so they repaint. */
static void invalidate_siblings(aw_win *w, const RECT *area)
{
    if (!w->parent)
        return;
    aw_win *p = from(w->parent);
    if (!p)
        return;
    for (HWND s = p->first_child; s;) {
        aw_win *sw = from(s);
        if (!sw)
            break;
        if (sw != w && sw->visible) {
            const RECT *r = &sw->rect;
            if (r->left < area->right && area->left < r->right && r->top < area->bottom && area->top < r->bottom)
                aw_invalidate(sw, NULL, 1);
        }
        s = sw->next_sib;
    }
}

/* WM_SIZE of a minimize or a restore: a minimized window has an empty client area, as on Windows */
static void send_min_size(aw_win *w)
{
    if (w->minimized) {
        aw_call_proc(w, WM_SIZE, SIZE_MINIMIZED, 0, w->unicode);
        return;
    }
    int cw = w->client.right - w->client.left, ch = w->client.bottom - w->client.top;
    aw_call_proc(w, WM_SIZE, w->maximized ? SIZE_MAXIMIZED : SIZE_RESTORED, MAKELONG(cw, ch), w->unicode);
    aw_win *cur = from(w->hwnd);
    if (cur)
        aw_invalidate(cur, NULL, 1);
}

/* The window manager changed the ICCCM state of a top-level (the user minimized it, or restored it
 * from the task bar or with Alt+Tab): the window follows, and its program is told as on Windows. */
void aw_on_wm_state(aw_win *w, int state)
{
    if (w->destroyed || w->parent || !w->visible)
        return;
    if (state == 3 /* IconicState */ && !w->minimized) {
        w->minimized = 1;
        send_min_size(w);
    } else if (state == 1 /* NormalState */ && w->minimized) {
        w->minimized = 0;
        send_min_size(w);
    } else {
        return;
    }
    if (aw_gl_sync)
        aw_gl_sync(w->hwnd);
    if (aw_vk_sync)
        aw_vk_sync(w->hwnd);
}

/* A frameless top-level (WS_POPUP without a caption) has no window-manager decorations; one that
 * covers the whole screen is a fullscreen window for the window manager. */
static int x_frame_decorated(const aw_win *w)
{
    return !(w->style & WS_POPUP) || (w->style & WS_CAPTION) == WS_CAPTION;
}

static int x_frame_fullscreen(const aw_win *w)
{
    if (x_frame_decorated(w) || !w->visible)
        return 0;
    int sw = 0, sh = 0;
    plat_screen_size(&sw, &sh);
    return sw > 0 && sh > 0 && w->rect.left <= 0 && w->rect.top <= 0 && w->rect.right >= sw &&
           w->rect.bottom >= sh;
}

void aw_update_x_frame(aw_win *w)
{
    if (!w || w->parent || !w->xwin || w->destroyed)
        return;
    plat_window_set_frame(w->xwin, x_frame_decorated(w), x_frame_fullscreen(w));
}

/* The display mode changed (ChangeDisplaySettings): every top-level X window is placed again for the
 * new screen (the windows keep their Windows rects, as on Windows), and WM_DISPLAYCHANGE is posted to
 * them (bpp in wParam, the new size in lParam). */
void aw_display_mode_changed(int w_, int h_)
{
    for (int i = 0; i < aw_win_limit; i++) {
        aw_win *w = aw_win_slot(i);
        if (!w || !w->used || w->parent || w->destroyed || !w->xwin)
            continue;
        int fs = x_frame_fullscreen(w);
        if (!fs)
            aw_update_x_frame(w);
        int cw = w->rect.right - w->rect.left, ch = w->rect.bottom - w->rect.top;
        plat_window_move(w->xwin, w->rect.left, w->rect.top, cw > 0 ? cw : 1, ch > 0 ? ch : 1);
        if (fs)
            aw_update_x_frame(w);
        if (aw_gl_sync)
            aw_gl_sync(w->hwnd);
        if (aw_vk_sync)
            aw_vk_sync(w->hwnd);
    }
    plat_flush();
    for (int i = 0; i < aw_win_limit; i++) {
        aw_win *w = aw_win_slot(i);
        if (w && w->used && !w->parent && !w->destroyed && !w->is_message)
            __aw_user32_PostMessageW(w->hwnd, WM_DISPLAYCHANGE, 32, (LPARAM)(uint32_t)((h_ & 0xffff) << 16 | (w_ & 0xffff)));
    }
}

static BOOL aw_show_window_impl(aw_win *w, int cmd);
BOOL aw_show_window(aw_win *w, int cmd)
{
    aw_geom_gen++;
    BOOL r = aw_show_window_impl(w, cmd);
    aw_geom_gen++;
    return r;
}
/* WH_CBT HCBT_MINMAX for a command that changes the minimized / maximized state; a veto shows the
 * window without changing that state */
static int minmax_vetoed(aw_win *w, int cmd)
{
    if (!(aw_hook_mask & AW_HOOK_BIT(5)))
        return 0;
    int change;
    switch (cmd) {
    case SWC_SHOWMINIMIZED: case SWC_MINIMIZE: case SWC_SHOWMINNOACTIVE: case SWC_FORCEMINIMIZE:
        change = !w->minimized;
        break;
    case SWC_SHOWMAXIMIZED:
        change = !w->maximized;
        break;
    case SWC_HIDE: case SWC_SHOWNOACTIVATE: case SWC_SHOWNA: case SWC_SHOW:
        change = 0;
        break;
    default: /* SW_SHOWNORMAL, SW_RESTORE, SW_SHOWDEFAULT */
        change = w->minimized || w->maximized;
        break;
    }
    return change && aw_hook_cbt(1 /* HCBT_MINMAX */, (WPARAM)w->hwnd, (LPARAM)cmd);
}

static BOOL aw_show_window_impl(aw_win *w, int cmd)
{
    if (w->is_desktop)
        return FALSE;
    int keep_state = 0;
    if (minmax_vetoed(w, cmd)) {
        HWND h = w->hwnd;
        if (!(w = from(h)))
            return FALSE;
        keep_state = 1;
        cmd = SWC_SHOWNA;
    }
    int saved_min = w->minimized, saved_max = w->maximized;
    int was = w->visible;
    int was_min = w->minimized;
    int want = 1;
    int activate = 0;
    switch (cmd) {
    case SWC_HIDE:
        want = 0;
        break;
    case SWC_SHOWMINIMIZED:
    case SWC_MINIMIZE:
    case SWC_SHOWMINNOACTIVE:
    case SWC_FORCEMINIMIZE:
        w->minimized = 1;
        w->maximized = 0;
        break;
    case SWC_SHOWMAXIMIZED:
        w->maximized = 1;
        w->minimized = 0;
        activate = 1;
        break;
    case SWC_SHOWNOACTIVATE:
    case SWC_SHOWNA:
        w->minimized = 0;
        break;
    default: /* SW_SHOWNORMAL, SW_SHOW, SW_RESTORE, SW_SHOWDEFAULT */
        w->minimized = 0;
        w->maximized = 0;
        activate = 1;
        break;
    }
    if (keep_state) {
        w->minimized = saved_min;
        w->maximized = saved_max;
    }
    w->visible = want ? 1 : 0;
    if (!w->parent && w->xwin) {
        aw_update_x_frame(w); /* before the map: the window manager reads it when it maps */
        if (want) {
            /* minimizing a window that is already minimized must not map it (which restores it) */
            if (!(w->minimized && was && was_min))
                plat_window_show(w->xwin, 1);
            if (w->minimized) {
                if (!(was && was_min))
                    plat_window_minimize(w->xwin);
            } else if (w->maximized) {
                plat_window_maximize(w->xwin, 1);
            }
        } else {
            plat_window_show(w->xwin, 0);
        }
    }
    if (want && !was) {
        int first_show = !w->shown_once;
        w->shown_once = 1;
        w->nc_invalid = 1;
        aw_invalidate(w, NULL, 1);
        if (w->parent) {
            aw_win *p = from(w->parent);
            if (p) {
                /* the child covers part of the parent: the parent may have to repaint under it */
                aw_invalidate(p, &w->rect, 0);
            }
            invalidate_siblings(w, &w->rect);
        }
        if (first_show) {
            /* the size and position reach the window when it first appears (as on Windows);
             * WM_SIZE carries the client area size, never the outer size */
            int cw = w->client.right - w->client.left, ch = w->client.bottom - w->client.top;
            aw_call_proc(w, WM_SIZE, SIZE_RESTORED, MAKELONG(cw, ch), w->unicode);
            aw_call_proc(w, WM_MOVE, 0, MAKELONG(w->rect.left, w->rect.top), w->unicode);
        }
    }
    if (!want && was && w->parent) {
        aw_win *p = from(w->parent);
        if (p)
            aw_invalidate(p, &w->rect, 1);
        invalidate_siblings(w, &w->rect);
    }
    if (want && was && was_min != w->minimized)
        send_min_size(w);
    if (!w->parent && want && activate && w->xwin)
        aw_activate_top(w, 1);
    if (was != want) {
        aw_call_proc(w, WM_SHOWWINDOW, (WPARAM)want, 0, w->unicode);
    }
    if (aw_gl_sync)
        aw_gl_sync(w->hwnd);
    if (aw_vk_sync)
        aw_vk_sync(w->hwnd);
    return was ? TRUE : FALSE;
}

API(user32, BOOL, ShowWindow, (HWND h, int cmd))
{
    aw_win *w = from(h);
    if (!w) {
        aw_set_last_error(ERR_INVALID_WINDOW);
        return FALSE;
    }
    return aw_show_window(w, cmd);
}

API(user32, BOOL, ShowWindowAsync, (HWND h, int cmd))
{
    aw_win *w = from(h);
    if (!w) return FALSE;
    return aw_show_window(w, cmd);
}

API(user32, BOOL, IsWindowVisible, (HWND h))
{
    aw_win *w = from(h);
    return w ? aw_is_visible(w) : 0;
}
API(user32, BOOL, IsIconic, (HWND h))
{
    aw_win *w = from(h);
    return w ? w->minimized : 0;
}
API(user32, BOOL, IsZoomed, (HWND h))
{
    aw_win *w = from(h);
    return w ? w->maximized : 0;
}

/* ------------------------------------------------------------------ geometry */
/* Applies a new rect (WINDOWPOS semantics) and the side effects of size/position changes. */
static void apply_geometry_impl(aw_win *w, int x, int y, int cx, int cy, UINT flags, int from_x);
static void apply_geometry(aw_win *w, int x, int y, int cx, int cy, UINT flags, int from_x)
{
    aw_geom_gen++;
    apply_geometry_impl(w, x, y, cx, cy, flags, from_x);
    aw_geom_gen++;
}
static void apply_geometry_impl(aw_win *w, int x, int y, int cx, int cy, UINT flags, int from_x)
{
    RECT old = w->rect;
    RECT oldclient = w->client;
    int oldw = old.right - old.left, oldh = old.bottom - old.top;
    int nx = (flags & SWP_NOMOVE) ? old.left : x;
    int ny = (flags & SWP_NOMOVE) ? old.top : y;
    int nw = (flags & SWP_NOSIZE) ? oldw : cx;
    int nh = (flags & SWP_NOSIZE) ? oldh : cy;
    if (nw < 0) nw = 0;
    if (nh < 0) nh = 0;
    int moved = nx != old.left || ny != old.top;
    int sized = nw != oldw || nh != oldh;
    w->rect.left = nx;
    w->rect.top = ny;
    w->rect.right = nx + nw;
    w->rect.bottom = ny + nh;
    if (!w->parent && w->xwin) {
        if (sized && w->surf && nw > 0 && nh > 0)
            surface_resize(w->surf, nw, nh);
        if (moved || sized) {
            /* a window leaving fullscreen drops the state before the move (the window manager
             * ignores moves of a fullscreen window); one entering it asks after the move */
            int fs = x_frame_fullscreen(w);
            if (!fs)
                aw_update_x_frame(w);
            if (!from_x)
                plat_window_move(w->xwin, nx, ny, nw > 0 ? nw : 1, nh > 0 ? nh : 1);
            if (fs)
                aw_update_x_frame(w);
        }
    }
    aw_nc_calc(w);
    if (sized || (flags & SWP_FRAMECHANGED)) {
        /* rgrc: the new window rect, the old window rect, the old client rect (parent coordinates),
         * and the WINDOWPOS of the change */
        NCCALCSIZE_PARAMS p;
        WINDOWPOS wpos;
        memset(&p, 0, sizeof p);
        memset(&wpos, 0, sizeof wpos);
        wpos.hwnd = w->hwnd;
        wpos.x = nx;
        wpos.y = ny;
        wpos.cx = nw;
        wpos.cy = nh;
        wpos.flags = flags;
        p.rgrc[0] = w->rect;
        p.rgrc[1] = old;
        p.rgrc[2].left = old.left + oldclient.left;
        p.rgrc[2].top = old.top + oldclient.top;
        p.rgrc[2].right = old.left + oldclient.right;
        p.rgrc[2].bottom = old.top + oldclient.bottom;
        p.lppos = &wpos;
        aw_call_proc(w, WM_NCCALCSIZE, 1, (LPARAM)&p, w->unicode);
        aw_win *ww = from(w->hwnd);
        if (!ww)
            return;
        ww->client.left = p.rgrc[0].left - ww->rect.left;
        ww->client.top = p.rgrc[0].top - ww->rect.top;
        ww->client.right = p.rgrc[0].right - ww->rect.left;
        ww->client.bottom = p.rgrc[0].bottom - ww->rect.top;
    }
    aw_win *cur = from(w->hwnd);
    if (!cur)
        return;
    if (sized || (flags & SWP_FRAMECHANGED))
        cur->nc_invalid = 1;
    if (cur->parent) {
        aw_win *p = from(cur->parent);
        if (p && (moved || sized))
            aw_invalidate(p, &old, 1); /* where the child was, the parent repaints */
        if (moved)
            aw_invalidate(cur, NULL, 1); /* a moved child paints itself at its new place */
        if (moved || sized) {
            invalidate_siblings(cur, &old);
            invalidate_siblings(cur, &cur->rect);
        }
    }
    if (sized) {
        int ncw = cur->client.right - cur->client.left, nch = cur->client.bottom - cur->client.top;
        int ocw = oldclient.right - oldclient.left, och = oldclient.bottom - oldclient.top;
        int redraw_all = (cur->cls && (cur->cls->style & CS_HREDRAW) && ncw != ocw) ||
                         (cur->cls && (cur->cls->style & CS_VREDRAW) && nch != och);
        if (redraw_all) {
            aw_invalidate(cur, NULL, 1);
        } else {
            RECT r;
            if (ncw > ocw) { /* newly exposed right strip */
                r.left = ocw; r.top = 0; r.right = ncw; r.bottom = nch;
                aw_invalidate(cur, &r, 1);
            }
            if (nch > och) { /* newly exposed bottom strip */
                r.left = 0; r.top = och; r.right = ncw; r.bottom = nch;
                aw_invalidate(cur, &r, 1);
            }
        }
    }
    if (aw_gl_sync)
        aw_gl_sync(cur->hwnd);
    if (aw_vk_sync)
        aw_vk_sync(cur->hwnd);
}

void aw_set_pos(aw_win *w, int x, int y, int cx, int cy, UINT flags)
{
    apply_geometry(w, x, y, cx, cy, flags, 0);
}

/* X window moved or resized by the window manager (or the server). */
void aw_on_configure(aw_win *w, int x, int y, int cx, int cy)
{
    if (w->destroyed || w->parent)
        return;
    int oldx = w->rect.left, oldy = w->rect.top;
    int oldw = w->rect.right - w->rect.left, oldh = w->rect.bottom - w->rect.top;
    if (x == oldx && y == oldy && cx == oldw && cy == oldh)
        return;
    /* WH_CBT HCBT_MOVESIZE: a hook may refuse a move or size made with the window manager */
    if (aw_hook_mask & AW_HOOK_BIT(5)) {
        HWND h = w->hwnd;
        RECT nr = {x, y, x + cx, y + cy};
        LRESULT veto = aw_hook_cbt(0 /* HCBT_MOVESIZE */, (WPARAM)h, (LPARAM)&nr);
        if (!(w = from(h)))
            return;
        if (veto) {
            if (w->xwin)
                plat_window_move(w->xwin, oldx, oldy, oldw > 0 ? oldw : 1, oldh > 0 ? oldh : 1);
            return;
        }
        x = nr.left, y = nr.top, cx = nr.right - nr.left, cy = nr.bottom - nr.top;
    }
    /* a size the user chose with the window manager stays within the track limits (when the window
     * manager ignored the size hints, the X window is put back to the allowed size) */
    if ((cx != oldw || cy != oldh) && aw_minmax_applies(w->style) && !w->minimized) {
        HWND h = w->hwnd;
        int ncx = cx, ncy = cy;
        if (!aw_minmax_clamp(w, &ncx, &ncy) || !(w = from(h)))
            return;
        if (ncx != cx || ncy != cy) {
            cx = ncx;
            cy = ncy;
            if (w->xwin)
                plat_window_move(w->xwin, x, y, cx > 0 ? cx : 1, cy > 0 ? cy : 1);
            if (x == oldx && y == oldy && cx == oldw && cy == oldh)
                return;
        }
    }
    apply_geometry(w, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE, 1);
    WINDOWPOS wp;
    memset(&wp, 0, sizeof wp);
    wp.hwnd = w->hwnd;
    wp.x = x;
    wp.y = y;
    wp.cx = cx;
    wp.cy = cy;
    wp.flags = SWP_NOZORDER | SWP_NOACTIVATE | ((x == oldx && y == oldy) ? SWP_NOMOVE : 0) |
               ((cx == oldw && cy == oldh) ? SWP_NOSIZE : 0);
    aw_call_proc(w, WM_WINDOWPOSCHANGED, 0, (LPARAM)&wp, w->unicode);
}

API(user32, BOOL, SetWindowPos, (HWND h, HWND after, int x, int y, int cx, int cy, UINT flags))
{
    aw_win *w = from(h);
    if (!w || w->is_desktop) {
        aw_set_last_error(ERR_INVALID_WINDOW);
        return FALSE;
    }
    WINDOWPOS wp;
    memset(&wp, 0, sizeof wp);
    wp.hwnd = h;
    wp.hwndInsertAfter = after;
    wp.x = x;
    wp.y = y;
    wp.cx = cx;
    wp.cy = cy;
    wp.flags = flags;
    if (flags & SWP_NOMOVE) {
        wp.x = w->rect.left;
        wp.y = w->rect.top;
    }
    if (flags & SWP_NOSIZE) {
        wp.cx = w->rect.right - w->rect.left;
        wp.cy = w->rect.bottom - w->rect.top;
    }
    aw_call_proc(w, WM_WINDOWPOSCHANGING, 0, (LPARAM)&wp, w->unicode);
    w = from(h);
    if (!w)
        return FALSE;
    TRACE("SetWindowPos(%p, after %p, %d,%d %dx%d, flags %#x) -> %d,%d %dx%d flags %#x", (void *)h, (void *)after, x,
          y, cx, cy, flags, wp.x, wp.y, wp.cx, wp.cy, wp.flags);
    flags = wp.flags;
    RECT oldrect = w->rect;
    int old_vis = w->visible;
    int ocw = w->client.right - w->client.left, och = w->client.bottom - w->client.top;
    int zchanged = 0;
    apply_geometry(w, wp.x, wp.y, wp.cx, wp.cy, flags, 0);
    w = from(h);
    if (!w)
        return FALSE;
    /* the client area may change size without the window size changing (a scroll bar appears
     * or vanishes): WM_SIZE is sent whenever the client size changes, even with SWP_NOSIZE */
    int client_changed = w->client.right - w->client.left != ocw || w->client.bottom - w->client.top != och;
    /* as on Windows, WM_WINDOWPOSCHANGED reports an unchanged position or size as SWP_NOMOVE /
     * SWP_NOSIZE, so DefWindowProc sends WM_MOVE / WM_SIZE only for what really changed */
    if (w->rect.left == oldrect.left && w->rect.top == oldrect.top)
        flags |= SWP_NOMOVE;
    if (w->rect.right - w->rect.left == oldrect.right - oldrect.left &&
        w->rect.bottom - w->rect.top == oldrect.bottom - oldrect.top)
        flags |= SWP_NOSIZE;
    if (client_changed)
        flags &= ~(UINT)SWP_NOSIZE;
    wp.flags = flags;
    if (!(flags & SWP_NOZORDER) && w->parent) {
        aw_win *p = from(w->parent);
        if (p) {
            aw_unlink_child(w);
            aw_link_child(p, w, wp.hwndInsertAfter);
            aw_invalidate(w, NULL, 1);
            invalidate_siblings(w, &w->rect);
            zchanged = 1;
        }
    }
    if ((flags & SWP_SHOWWINDOW) && !w->visible)
        aw_show_window(w, SWC_SHOW);
    else if ((flags & SWP_HIDEWINDOW) && w->visible)
        aw_show_window(w, SWC_HIDE);
    if (!(flags & SWP_NOACTIVATE) && !w->parent && (flags & SWP_SHOWWINDOW) && w->xwin)
        aw_activate_top(w, 1);
    wp.flags = flags;
    /* WM_WINDOWPOSCHANGED means that the position, size or Z order changed: a window procedure
     * that calls SetWindowPos in response to WM_SIZE would otherwise recurse until the stack ends. */
    if (memcmp(&oldrect, &w->rect, sizeof oldrect) || old_vis != w->visible || zchanged ||
        client_changed || (flags & SWP_FRAMECHANGED))
        aw_call_proc(w, WM_WINDOWPOSCHANGED, 0, (LPARAM)&wp, w->unicode);
    return TRUE;
}

API(user32, BOOL, MoveWindow, (HWND h, int x, int y, int cx, int cy, BOOL repaint))
{
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | (repaint ? 0 : SWP_NOREDRAW);
    return __aw_user32_SetWindowPos(h, NULL, x, y, cx, cy, flags);
}

API(user32, BOOL, BringWindowToTop, (HWND h))
{
    aw_win *w = from(h);
    if (!w) return FALSE;
    if (!w->parent) {
        if (w->xwin) {
            plat_window_activate(w->xwin);
        }
        return TRUE;
    }
    return __aw_user32_SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

/* ------------------------------------------------------------------ rects and points */
API(user32, BOOL, GetWindowRect, (HWND h, RECT *rc))
{
    aw_win *w = from(h);
    if (!w || !rc) return FALSE;
    int x, y;
    aw_screen_pos(w, &x, &y);
    rc->left = x;
    rc->top = y;
    rc->right = x + (w->rect.right - w->rect.left);
    rc->bottom = y + (w->rect.bottom - w->rect.top);
    return TRUE;
}

API(user32, BOOL, GetClientRect, (HWND h, RECT *rc))
{
    aw_win *w = from(h);
    if (!w || !rc) return FALSE;
    rc->left = 0;
    rc->top = 0;
    rc->right = w->client.right - w->client.left;
    rc->bottom = w->client.bottom - w->client.top;
    if (rc->right < 0) rc->right = 0;
    if (rc->bottom < 0) rc->bottom = 0;
    return TRUE;
}

API(user32, BOOL, ClientToScreen, (HWND h, POINT *pt))
{
    aw_win *w = from(h);
    if (!w || !pt) return FALSE;
    int x, y;
    aw_screen_client_pos(w, &x, &y);
    pt->x += x;
    pt->y += y;
    return TRUE;
}

API(user32, BOOL, ScreenToClient, (HWND h, POINT *pt))
{
    aw_win *w = from(h);
    if (!w || !pt) return FALSE;
    int x, y;
    aw_screen_client_pos(w, &x, &y);
    pt->x -= x;
    pt->y -= y;
    return TRUE;
}

API(user32, int, MapWindowPoints, (HWND hf, HWND ht, POINT *pts, UINT n))
{
    aw_win *f = hf ? from(hf) : NULL;
    aw_win *t = ht ? from(ht) : NULL;
    int dx = 0, dy = 0;
    if (f) { int x, y; aw_screen_client_pos(f, &x, &y); dx += x; dy += y; }
    if (t) { int x, y; aw_screen_client_pos(t, &x, &y); dx -= x; dy -= y; }
    for (UINT i = 0; pts && i < n; i++) {
        pts[i].x += dx;
        pts[i].y += dy;
    }
    return MAKELONG(dx, dy);
}

/* Child hit testing: topmost visible child containing (x,y) in parent-client coords. */
static aw_win *child_at(aw_win *p, int x, int y, int skip_disabled)
{
    for (HWND c = p->first_child; c;) {
        aw_win *cw = from(c);
        if (!cw)
            break;
        if (cw->visible && !(skip_disabled && !cw->enabled)) {
            if (x >= cw->rect.left && x < cw->rect.right && y >= cw->rect.top && y < cw->rect.bottom)
                return cw;
        }
        c = cw->next_sib;
    }
    return NULL;
}

API(user32, HWND, ChildWindowFromPoint, (HWND p, POINT pt))
{
    aw_win *w = from(p);
    if (!w) return NULL;
    aw_win *c = child_at(w, pt.x - w->client.left, pt.y - w->client.top, 0);
    return c ? c->hwnd : p;
}

API(user32, HWND, ChildWindowFromPointEx, (HWND p, POINT pt, UINT flags))
{
    aw_win *w = from(p);
    if (!w) return NULL;
    aw_win *c = child_at(w, pt.x - w->client.left, pt.y - w->client.top, flags & 1);
    return c ? c->hwnd : p;
}

API(user32, HWND, WindowFromPoint, (POINT pt))
{
    for (int i = 0; i < aw_win_limit; i++) {
        aw_win *t = aw_win_slot(i);
        if (!t->used || t->destroyed || t->parent || t->is_desktop || t->is_message || !t->visible)
            continue;
        if (pt.x < t->rect.left || pt.x >= t->rect.right || pt.y < t->rect.top || pt.y >= t->rect.bottom)
            continue;
        /* deepest child under the point, using screen coords for each child */
        aw_win *cur = t;
        for (int guard = 0; guard < 64; guard++) {
            aw_win *hit = NULL;
            for (HWND c = cur->first_child; c;) {
                aw_win *cw = from(c);
                if (!cw) break;
                if (cw->visible) {
                    int sx, sy;
                    aw_screen_pos(cw, &sx, &sy);
                    if (pt.x >= sx && pt.x < sx + (cw->rect.right - cw->rect.left) && pt.y >= sy &&
                        pt.y < sy + (cw->rect.bottom - cw->rect.top)) {
                        hit = cw;
                        break;
                    }
                }
                c = cw->next_sib;
            }
            if (!hit) break;
            cur = hit;
        }
        return cur->hwnd;
    }
    return NULL;
}

/* ------------------------------------------------------------------ WM_GETMINMAXINFO */
static void adjust_rect(RECT *rc, DWORD style, BOOL menu, DWORD ex);
extern int WINAPI __aw_user32_GetSystemMetrics(int idx);

/* The window's size limits, as Wine's WINPOS_GetMinMaxInfo computes them: defaults from the
 * parent's client area and the frame, then WM_GETMINMAXINFO lets the window change them. The
 * maximum track size is never below the minimum. A top-level that can be resized by the user tells
 * the window manager its limits through the X size hints. */
void aw_get_minmax(aw_win *w, MINMAXINFO *mm)
{
    RECT rc = {0, 0, 1024, 768};
    aw_win *p = w->parent ? from(w->parent) : NULL;
    if (p) {
        rc.right = p->client.right - p->client.left;
        rc.bottom = p->client.bottom - p->client.top;
    } else if (aw_display) {
        int sw = 1024, sh = 768;
        plat_screen_size(&sw, &sh);
        rc.right = sw;
        rc.bottom = sh;
    }
    DWORD style = w->style;
    DWORD adj = (style & WS_CAPTION) == WS_CAPTION ? style & ~(DWORD)WS_BORDER : style;
    adjust_rect(&rc, adj, (style & WS_POPUP) && w->menu, w->exstyle);
    int xinc = -rc.left, yinc = -rc.top;
    memset(mm, 0, sizeof *mm);
    mm->ptReserved.x = w->rect.left;
    mm->ptReserved.y = w->rect.top;
    mm->ptMaxSize.x = rc.right - rc.left;
    mm->ptMaxSize.y = rc.bottom - rc.top;
    if (style & (WS_DLGFRAME | WS_BORDER)) {
        mm->ptMinTrackSize.x = __aw_user32_GetSystemMetrics(34 /* SM_CXMINTRACK */);
        mm->ptMinTrackSize.y = __aw_user32_GetSystemMetrics(35 /* SM_CYMINTRACK */);
    } else {
        mm->ptMinTrackSize.x = 2 * xinc;
        mm->ptMinTrackSize.y = 2 * yinc;
    }
    /* SM_CXMAXTRACK: the screen plus the frame */
    mm->ptMaxTrackSize.x = mm->ptMaxSize.x + 2 * xinc;
    mm->ptMaxTrackSize.y = mm->ptMaxSize.y + 2 * yinc;
    mm->ptMaxPosition.x = -xinc;
    mm->ptMaxPosition.y = -yinc;
    POINT def_max = mm->ptMaxTrackSize;
    HWND h = w->hwnd;
    aw_call_proc(w, WM_GETMINMAXINFO, 0, (LPARAM)mm, w->unicode);
    if (mm->ptMaxTrackSize.x < mm->ptMinTrackSize.x)
        mm->ptMaxTrackSize.x = mm->ptMinTrackSize.x;
    if (mm->ptMaxTrackSize.y < mm->ptMinTrackSize.y)
        mm->ptMaxTrackSize.y = mm->ptMinTrackSize.y;
    w = from(h);
    if (w && !w->parent && w->xwin && aw_minmax_applies(w->style)) {
        int changed = mm->ptMaxTrackSize.x != def_max.x || mm->ptMaxTrackSize.y != def_max.y;
        plat_window_set_size_limits(w->xwin, mm->ptMinTrackSize.x, mm->ptMinTrackSize.y,
                                    changed ? mm->ptMaxTrackSize.x : 0, changed ? mm->ptMaxTrackSize.y : 0);
    }
}

/* The windows whose size Windows keeps within the track limits: resizable ones and overlapped
 * top-levels (WINPOS_HandleWindowPosChanging and CreateWindowEx use this test). */
int aw_minmax_applies(DWORD style)
{
    return (style & WS_THICKFRAME) || !(style & (WS_POPUP | WS_CHILD));
}

/* *cx, *cy kept within the window's track limits (the minimum is not applied to a minimized
 * window); returns 0 when the window went away during WM_GETMINMAXINFO */
int aw_minmax_clamp(aw_win *w, int *cx, int *cy)
{
    HWND h = w->hwnd;
    MINMAXINFO mm;
    aw_get_minmax(w, &mm);
    w = from(h);
    if (!w)
        return 0;
    if (*cx > mm.ptMaxTrackSize.x) *cx = mm.ptMaxTrackSize.x;
    if (*cy > mm.ptMaxTrackSize.y) *cy = mm.ptMaxTrackSize.y;
    if (!w->minimized) {
        if (*cx < mm.ptMinTrackSize.x) *cx = mm.ptMinTrackSize.x;
        if (*cy < mm.ptMinTrackSize.y) *cy = mm.ptMinTrackSize.y;
    }
    return 1;
}

/* ------------------------------------------------------------------ AdjustWindowRect */
/* Non-client insets of a window with these styles.  Managed top-levels get only the menu bar (the
 * X window manager draws the frame outside the X window); everything else gets its border. */
void aw_style_insets(DWORD style, DWORD exstyle, int menu_h, int *l, int *t, int *r, int *b)
{
    int managed_top = !(style & WS_CHILD) && (!(style & WS_POPUP) || (style & WS_CAPTION) == WS_CAPTION);
    int bw = 0;
    if (!managed_top) {
        if (exstyle & WS_EX_CLIENTEDGE) bw = 2;
        else if (style & WS_BORDER) bw = 1;
    }
    *l = *r = bw;
    *t = bw + ((!(style & WS_CHILD)) ? menu_h : 0);
    *b = bw;
}

static void adjust_rect(RECT *rc, DWORD style, BOOL menu, DWORD ex)
{
    int l, t, r, b;
    aw_style_insets(style, ex, menu ? 20 /* SM_CYMENU */ : 0, &l, &t, &r, &b);
    rc->left -= l;
    rc->top -= t;
    rc->right += r;
    rc->bottom += b;
}

API(user32, BOOL, AdjustWindowRect, (RECT *rc, DWORD style, BOOL menu))
{
    if (!rc) return FALSE;
    adjust_rect(rc, style, menu, 0);
    return TRUE;
}
API(user32, BOOL, AdjustWindowRectEx, (RECT *rc, DWORD style, BOOL menu, DWORD ex))
{
    if (!rc) return FALSE;
    adjust_rect(rc, style, menu, ex);
    return TRUE;
}
API(user32, BOOL, AdjustWindowRectExForDpi, (RECT *rc, DWORD style, BOOL menu, DWORD ex, UINT dpi))
{
    (void)dpi;
    if (!rc) return FALSE;
    adjust_rect(rc, style, menu, ex);
    return TRUE;
}
