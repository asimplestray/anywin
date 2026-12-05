/* user32 core - X events to messages, activation/focus, capture, cursor, key state, hover (S5). */
#include "user32_int.h"
#include <unistd.h>

#define ERR_INVALID_WINDOW 1400
#define AW_HOVER_DEFAULT_MS 400
#define IDC_ARROW_ID 32512
#define TME_HOVER_FLAG 0x00000001
#define TME_LEAVE_FLAG 0x00000002
#define TME_CANCEL_FLAG 0x80000000u

/* aw_key_state is the key state of the message being processed (GetKeyState, GetKeyboardState): it is
 * copied from each input message when the message is retrieved, as on Windows.  aw_key_live is the state
 * as the X events left it (GetAsyncKeyState); it runs ahead of the messages when they queue up. */
uint8_t aw_key_state[256];   /* bit 0x80: down; bit 0x01: toggled (CAPSLOCK, NUMLOCK, SCROLL) */
uint8_t aw_key_live[256];
static int g_cursor_count;
extern int aw_tray_handle_event(aw_plat_event *ev) __attribute__((weak));

static aw_win *from(HWND h) { return aw_win_from_hwnd(h); }

static aw_queue *cur_q(void) { return aw_queue_current(); }

/* queue of the thread that owns w (messages for w are queued there) */
static aw_queue *queue_of(aw_win *w)
{
    aw_queue *q = aw_queue_for_tid(w->tid);
    return q ? q : cur_q();
}

static uint32_t now_ms(void) { return aw_tick_ms(); }

void aw_key_set(int vk, int down, int toggled)
{
    if (vk < 0 || vk > 255)
        return;
    aw_key_live[vk] = (uint8_t)((down ? 0x80 : 0) | (toggled ? 0x01 : 0));
}

int aw_is_alt_down(void) { return (aw_key_state[0x12] & 0x80) != 0; }

/* ------------------------------------------------------------------ cursor */
int aw_cursor_force_hidden;

void aw_apply_cursor(aw_win *w)
{
    if (!w) return;
    aw_win *top = aw_top_ancestor(w);
    if (!top || !top->xwin)
        return;
    int idc = IDC_ARROW_ID;
    HCURSOR cur = w->cursor ? w->cursor : (w->cls ? w->cls->cursor : NULL);
    int hidden = w->cursor_hidden || g_cursor_count < 0 || aw_cursor_force_hidden > 0;
    if (!hidden && !cur) { /* no cursor of its own: the thread's current cursor (SetCursor) */
        aw_queue *q = aw_queue_for_tid(w->tid);
        if (q && q->cursor_set) {
            cur = q->cursor;
            hidden = cur == NULL;
        }
    }
    if (hidden) { /* SetCursor(NULL), ShowCursor(FALSE), an exclusive DirectInput mouse */
        plat_set_cursor(top->xwin, PLAT_CURSOR_HIDDEN);
        return;
    }
    aw_icon *ic = aw_icon_from_handle(cur);
    if (ic && ic->idc)
        idc = ic->idc;
    else if (ic && ic->argb && ic->w > 0) { /* cursor image (CreateIconIndirect, LoadCursor from a resource) */
        if (!ic->xcursor)
            ic->xcursor = plat_cursor_create_argb(ic->argb, ic->w, ic->h, ic->hotx, ic->hoty);
        if (ic->xcursor) {
            plat_set_cursor_id(top->xwin, ic->xcursor);
            return;
        }
    }
    plat_set_cursor(top->xwin, idc);
}

/* ------------------------------------------------------------------ capture */
/* X window holding the pointer grab taken for a popup's capture. The grab is released by what was
 * grabbed, not by what the window's style says at release time: a style change in between must not
 * leave the whole display grabbed. */
static uint32_t g_grab_xwin;

void aw_capture_set(HWND h)
{
    aw_queue *q = cur_q();
    HWND old = q->capture;
    if (old == h)
        return;
    q->capture = h;
    if (g_grab_xwin) {
        plat_grab(g_grab_xwin, 0);
        g_grab_xwin = 0;
    }
    aw_win *ow = from(old);
    if (ow)
        aw_call_proc(ow, WM_CAPTURECHANGED, 0, (LPARAM)h, ow->unicode);
    aw_win *nw = from(h);
    if (nw && q->capture == h) { /* WM_CAPTURECHANGED may have moved the capture again */
        aw_win *nt = aw_top_ancestor(nw);
        if (nt && nt->xwin && aw_window_kind(nt) == PLAT_WIN_POPUP) {
            plat_grab(nt->xwin, 1);
            g_grab_xwin = nt->xwin;
        }
    }
}

API(user32, HWND, SetCapture, (HWND h))
{
    aw_win *w = from(h);
    if (!w) return NULL;
    HWND prev = cur_q()->capture;
    aw_capture_set(h);
    return prev;
}
API(user32, BOOL, ReleaseCapture, (void))
{
    aw_capture_set(NULL);
    return TRUE;
}
API(user32, HWND, GetCapture, (void)) { return cur_q()->capture; }

/* ------------------------------------------------------------------ activation and focus */
/* WM_ACTIVATEAPP goes to every top-level window of the thread whose activation state changes, as on
 * Windows: the thread gains or loses the active window to one outside it. The list is taken first,
 * so a window procedure may create or destroy windows. */
static void send_activate_app(DWORD tid, BOOL active)
{
    HWND list[256];
    int n = 0;
    for (int i = 0; i < aw_win_limit && n < 256; i++) {
        aw_win *w = aw_win_slot(i);
        if (!w || !w->used || w->destroyed || w->is_desktop || w->is_message || w->parent || w->tid != tid)
            continue;
        list[n++] = w->hwnd;
    }
    for (int i = 0; i < n; i++) {
        aw_win *w = from(list[i]);
        if (w && !w->destroyed)
            aw_call_proc(w, WM_ACTIVATEAPP, (WPARAM)active, 0, w->unicode);
    }
}

/* Makes top the active top-level (or deactivates it), sending WM_ACTIVATEAPP / WM_ACTIVATE /
 * WM_SETFOCUS / WM_KILLFOCUS. A switch between two windows of the thread sends no WM_ACTIVATEAPP. */
void aw_activate_top(aw_win *top, int active)
{
    if (!top || top->parent || top->is_desktop || top->destroyed)
        return;
    aw_queue *q = queue_of(top);
    if (active) {
        if (q->active == top->hwnd)
            return;
        if (aw_hook_mask & AW_HOOK_BIT(5)) { /* WH_CBT HCBT_ACTIVATE may veto the activation */
            struct { BOOL fMouse; HWND hWndActive; } ca = {FALSE, q->active};
            HWND th = top->hwnd;
            if (aw_hook_cbt(5 /* HCBT_ACTIVATE */, (WPARAM)th, (LPARAM)&ca) || !(top = from(th)) || q->active == th)
                return;
        }
        HWND oldh = q->active;
        if (oldh) {
            aw_win *old = from(oldh);
            if (old) {
                old->active = 0;
                if (q->focus) {
                    aw_win *of = from(q->focus);
                    if (of) aw_call_proc(of, WM_KILLFOCUS, 0, 0, of->unicode);
                }
                aw_win *o2 = from(oldh);
                if (o2) aw_call_proc(o2, WM_ACTIVATE, 0, 0, o2->unicode);
            }
        }
        q->active = top->hwnd;
        top->active = 1;
        HWND f = (top->last_focus && from(top->last_focus)) ? top->last_focus : top->hwnd;
        q->focus = f;
        HWND th = top->hwnd;
        if (!oldh) /* the thread had no active window: the activation comes from outside it */
            send_activate_app(top->tid, TRUE);
        aw_win *t2 = from(th);
        if (t2) aw_call_proc(t2, WM_ACTIVATE, 1 /* WA_ACTIVE */, 0, t2->unicode);
        aw_win *fw = from(f);
        if (fw) aw_call_proc(fw, WM_SETFOCUS, 0, 0, fw->unicode);
        return;
    }
    if (q->active != top->hwnd)
        return;
    if (q->focus) {
        aw_win *fw = from(q->focus);
        top->last_focus = q->focus;
        if (fw) aw_call_proc(fw, WM_KILLFOCUS, 0, 0, fw->unicode);
    }
    q->focus = NULL;
    q->active = NULL;
    top->active = 0;
    aw_win *t2 = from(top->hwnd);
    DWORD tid = top->tid;
    if (t2) aw_call_proc(t2, WM_ACTIVATE, 0 /* WA_INACTIVE */, 0, t2->unicode);
    send_activate_app(tid, FALSE); /* after WM_ACTIVATE, as Windows orders them */
}

/* X focus loss is applied after a short delay: window managers move the focus away and back
 * within a few milliseconds when they restack or fullscreen a window, and a program that minimizes
 * itself on WM_KILLFOCUS (fullscreen games do) would otherwise minimize on every such burst. A focus
 * gain arriving in the meantime cancels the loss without any message. */
#define AW_FOCUS_OUT_DELAY_MS 200
static HWND g_focus_out_hwnd;
static uint32_t g_focus_out_due;

static void focus_out_later(aw_win *top)
{
    g_focus_out_hwnd = top->hwnd;
    g_focus_out_due = now_ms() + AW_FOCUS_OUT_DELAY_MS;
}

/* milliseconds until a pending focus loss is due, -1 with none */
int aw_focus_idle_ms(void)
{
    if (!g_focus_out_hwnd)
        return -1;
    int32_t left = (int32_t)(g_focus_out_due - now_ms());
    return left < 0 ? 0 : left;
}

void aw_focus_idle(void)
{
    if (!g_focus_out_hwnd || (int32_t)(now_ms() - g_focus_out_due) < 0)
        return;
    aw_win *w = from(g_focus_out_hwnd);
    if (w && queue_of(w) != cur_q())
        return; /* the owning thread applies it from its own message loop */
    g_focus_out_hwnd = NULL;
    if (w)
        aw_activate_top(w, 0);
}

API(user32, HWND, SetFocus, (HWND h))
{
    aw_queue *q = cur_q();
    HWND prev = q->focus;
    if (!h) {
        if (aw_hook_cbt(9 /* HCBT_SETFOCUS */, 0, (LPARAM)prev))
            return NULL;
        aw_win *old = from(prev);
        if (q->active && old) {
            q->focus = NULL;
            aw_call_proc(old, WM_KILLFOCUS, 0, 0, old->unicode);
        }
        return prev;
    }
    aw_win *w = from(h);
    if (!w) {
        aw_set_last_error(ERR_INVALID_WINDOW);
        return NULL;
    }
    if (!w->enabled)
        return NULL;
    if (h != prev && (aw_hook_mask & AW_HOOK_BIT(5))) {
        if (aw_hook_cbt(9 /* HCBT_SETFOCUS */, (WPARAM)h, (LPARAM)prev) || !(w = from(h)))
            return NULL;
        prev = q->focus;
    }
    aw_win *top = aw_top_ancestor(w);
    if (top != w)
        top->last_focus = h;
    if (!top->active || q->active != top->hwnd) {
        /* not active yet: the focus window is restored at activation */
        return prev;
    }
    if (prev == h)
        return prev;
    q->focus = h;
    aw_win *old = from(prev);
    if (old) aw_call_proc(old, WM_KILLFOCUS, (WPARAM)h, 0, old->unicode);
    aw_win *nw = from(h);
    if (nw) aw_call_proc(nw, WM_SETFOCUS, (WPARAM)prev, 0, nw->unicode);
    return prev;
}

API(user32, HWND, GetFocus, (void))
{
    aw_queue *q = cur_q();
    ITRACE("focus: GetFocus -> %p (active %p)", (void *)q->focus, (void *)q->active);
    return q->active ? q->focus : NULL;
}

API(user32, HWND, GetActiveWindow, (void)) { return cur_q()->active; }

API(user32, HWND, SetActiveWindow, (HWND h))
{
    aw_queue *q = cur_q();
    HWND prev = q->active;
    aw_win *w = from(h);
    if (!w) return NULL;
    aw_win *top = aw_top_ancestor(w);
    aw_activate_top(top, 1);
    return prev;
}

API(user32, HWND, GetForegroundWindow, (void))
{
    ITRACE("focus: GetForegroundWindow -> %p", (void *)cur_q()->active);
    return cur_q()->active;
}

API(user32, BOOL, SetForegroundWindow, (HWND h))
{
    aw_win *w = from(h);
    if (!w) return FALSE;
    aw_win *top = aw_top_ancestor(w);
    if (top->xwin)
        plat_window_activate(top->xwin);
    aw_activate_top(top, 1);
    return TRUE;
}

API(user32, BOOL, FlashWindow, (HWND h, BOOL invert))
{
    (void)h; (void)invert;
    return TRUE;
}

/* ------------------------------------------------------------------ cursor API */
/* The cursor is the thread's: it stays over the thread's windows until changed (a window whose class
 * has a cursor restores it in WM_SETCURSOR). With the pointer over none of them, the thread's active
 * window takes it, so it is right when the pointer comes in. */
API(user32, HCURSOR, SetCursor, (HCURSOR c))
{
    aw_queue *q = cur_q();
    HCURSOR prev = q->cursor_set ? q->cursor : NULL;
    q->cursor = c;
    q->cursor_set = 1;
    aw_win *hw = from(q->hover);
    if (hw) {
        hw->cursor = c;
        hw->cursor_hidden = c == NULL;
        aw_apply_cursor(hw);
    } else if ((hw = from(q->active ? q->active : q->focus))) {
        aw_apply_cursor(hw);
    }
    return prev;
}

API(user32, HCURSOR, GetCursor, (void))
{
    aw_queue *q = cur_q();
    if (q->cursor_set)
        return q->cursor;
    aw_win *hw = from(q->hover);
    return hw ? hw->cursor : NULL;
}

API(user32, int, ShowCursor, (BOOL show))
{
    g_cursor_count += show ? 1 : -1;
    aw_win *hw = from(cur_q()->hover);
    if (hw)
        aw_apply_cursor(hw); /* the display count decides whether the pointer is drawn */
    return g_cursor_count;
}

API(user32, BOOL, GetCursorPos, (POINT *pt))
{
    if (!pt) return FALSE;
    int x = 0, y = 0;
    if (aw_display)
        plat_cursor_pos(&x, &y);
    pt->x = x;
    pt->y = y;
    ITRACE("cursor: GetCursorPos -> %d,%d", x, y);
    return TRUE;
}

API(user32, BOOL, SetCursorPos, (int x, int y))
{
    ITRACE("cursor: SetCursorPos %d,%d", x, y);
    if (!aw_display)
        return FALSE;
    plat_warp_pointer(x, y);
    return TRUE;
}

/* ------------------------------------------------------------------ keyboard / mouse state */
static int is_toggle_vk(int vk) { return vk == 0x14 || vk == 0x90 || vk == 0x91; }

API(user32, SHORT, GetAsyncKeyState, (int vk))
{
    ITRACE("keystate: GetAsyncKeyState vk=%#x -> %04x", vk, vk >= 0 && vk <= 255 ? (aw_key_live[vk] & 0x80 ? 0x8000 : 0) : 0);
    if (vk < 0 || vk > 255) return 0;
    return (aw_key_live[vk] & 0x80) ? (SHORT)0x8000 : 0;
}

API(user32, SHORT, GetKeyState, (int vk))
{
    if (vk < 0 || vk > 255) return 0;
    SHORT r = (aw_key_state[vk] & 0x80) ? (SHORT)0x8000 : 0;
    if (is_toggle_vk(vk) && (aw_key_state[vk] & 0x01))
        r |= 1;
    return r;
}

API(user32, BOOL, GetKeyboardState, (BYTE *buf))
{
    if (!buf) return FALSE;
    for (int i = 0; i < 256; i++)
        buf[i] = aw_key_state[i];
    return TRUE;
}

API(user32, BOOL, SetKeyboardState, (BYTE *buf))
{
    if (!buf) return FALSE;
    for (int i = 0; i < 256; i++)
        aw_key_state[i] = aw_key_live[i] = buf[i];
    return TRUE;
}

API(user32, UINT, GetDoubleClickTime, (void)) { return 500; }

/* ------------------------------------------------------------------ tracking */
API(user32, BOOL, TrackMouseEvent, (TRACKMOUSEEVENT *tme))
{
    if (!tme || tme->cbSize < sizeof(TRACKMOUSEEVENT)) return FALSE;
    aw_win *w = from(tme->hwndTrack);
    if (!w) return FALSE;
    aw_queue *q = queue_of(w);
    if (tme->dwFlags & TME_CANCEL_FLAG) {
        w->tracking_leave = 0;
        w->tracking_hover = 0;
        return TRUE;
    }
    if (tme->dwFlags & TME_LEAVE_FLAG) {
        if (q->hover != w->hwnd) {
            /* pointer is not over the window: the leave is reported at once */
            aw_call_proc(w, WM_MOUSELEAVE, 0, 0, w->unicode);
        } else {
            w->tracking_leave = 1;
        }
    }
    if (tme->dwFlags & TME_HOVER_FLAG) {
        w->tracking_hover = 1;
        q->hover_tick = now_ms();
        q->hover_x = q->last_pt.x;
        q->hover_y = q->last_pt.y;
    }
    return TRUE;
}

/* Idle check: WM_MOUSEHOVER when the pointer stayed over a tracking window long enough. */
void aw_hover_idle(void)
{
    aw_queue *q = cur_q();
    aw_win *w = from(q->hover);
    if (!w || !w->tracking_hover)
        return;
    if (now_ms() - q->hover_tick < AW_HOVER_DEFAULT_MS)
        return;
    w->tracking_hover = 0;
    int cx, cy;
    aw_screen_client_pos(w, &cx, &cy);
    aw_post_input(w, WM_MOUSEHOVER, 0, MAKELONG(q->hover_x - cx, q->hover_y - cy), now_ms(), q->hover_x, q->hover_y);
}

/* ------------------------------------------------------------------ hit testing (surface coords) */
static aw_win *child_hit(aw_win *p, int sx, int sy)
{
    for (int guard = 0; guard < 64; guard++) {
        aw_win *hit = NULL;
        for (HWND c = p->first_child; c;) {
            aw_win *cw = from(c);
            if (!cw) break;
            if (cw->visible) {
                RECT r;
                aw_win_surf_rect(cw, &r);
                if (sx >= r.left && sx < r.right && sy >= r.top && sy < r.bottom) {
                    /* a window that answers HTTRANSPARENT (a group box) does not take the mouse */
                    LRESULT ht = aw_call_proc(cw, WM_NCHITTEST, 0, MAKELONG(sx, sy), cw->unicode);
                    if (ht != HTTRANSPARENT) {
                        hit = cw;
                        break;
                    }
                }
            }
            c = cw->next_sib;
        }
        if (!hit)
            return p;
        p = hit;
    }
    return p;
}

static uint32_t mk_keys(uint32_t mods)
{
    uint32_t k = 0;
    if (mods & AW_MOD_LBUTTON) k |= 0x0001;
    if (mods & AW_MOD_RBUTTON) k |= 0x0002;
    if (mods & AW_MOD_SHIFT) k |= 0x0004;
    if (mods & AW_MOD_CTRL) k |= 0x0008;
    if (mods & AW_MOD_MBUTTON) k |= 0x0010;
    return k;
}

static UINT button_msg(int btn, int down, int dbl)
{
    if (btn == 1) return dbl ? WM_LBUTTONDBLCLK : down ? WM_LBUTTONDOWN : WM_LBUTTONUP;
    if (btn == 3) return dbl ? WM_RBUTTONDBLCLK : down ? WM_RBUTTONDOWN : WM_RBUTTONUP;
    if (btn == 2) return dbl ? WM_MBUTTONDBLCLK : down ? WM_MBUTTONDOWN : WM_MBUTTONUP;
    return dbl ? WM_XBUTTONDBLCLK : down ? WM_XBUTTONDOWN : WM_XBUTTONUP;
}

static void key_message(aw_plat_event *ev, int down)
{
    aw_win *xw = aw_win_from_xwin(ev->win);
    if (!xw) return;
    aw_win *top = aw_top_ancestor(xw);
    aw_queue *q = queue_of(top);
    if (!q->active)
        aw_activate_top(top, 1);
    HWND target = q->focus && from(q->focus) ? q->focus : top->hwnd;
    aw_win *tw = from(target);
    if (!tw) return;
    int sys = (ev->mods & AW_MOD_ALT) || ev->vk == 0x79 /* VK_F10 */;
    UINT msg = down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP);
    LPARAM lp = 1;
    lp |= (LPARAM)(ev->scancode & 0xFF) << 16;
    if (ev->scancode & 0x100) lp |= (LPARAM)1 << 24;
    if (ev->mods & AW_MOD_ALT) lp |= (LPARAM)1 << 29;
    if (!down) lp |= ((LPARAM)1 << 30) | ((LPARAM)1 << 31);
    else if (ev->is_repeat) lp |= (LPARAM)1 << 30;
    aw_key_set(ev->vk, down, 0);
    ITRACE("key: %s vk=%#x scan=%#x to %p", down ? "down" : "up", ev->vk, ev->scancode, (void *)target);
    if (ev->vk == 0x14 || ev->vk == 0x90 || ev->vk == 0x91) {
        int tog = (ev->vk == 0x14) ? (ev->mods & AW_MOD_CAPSLOCK) != 0
                : (ev->vk == 0x90) ? (ev->mods & AW_MOD_NUMLOCK) != 0 : 0;
        aw_key_set(ev->vk, down, tog);
    }
    aw_post_input_text(tw, msg, (WPARAM)ev->vk, lp, ev->time, 0, 0, down ? ev->text : NULL);
}

static void button_event(aw_plat_event *ev, int down)
{
    aw_win *top = aw_win_from_xwin(ev->win);
    if (!top) return;
    top = aw_top_ancestor(top);
    if (!top || top->destroyed) return;
    int btn = ev->button;
    /* button -> VK_LBUTTON (1), VK_MBUTTON (4), VK_RBUTTON (2), VK_XBUTTON1 (5), VK_XBUTTON2 (6) */
    int vk = btn == 1 ? 1 : btn == 2 ? 4 : btn == 3 ? 2 : (btn == 4 ? 5 : btn == 5 ? 6 : 0);
    if (vk) aw_key_set(vk, down, 0);
    aw_queue *q = queue_of(top);
    if (down) {
        if (!q->active || q->active != top->hwnd)
            aw_activate_top(top, 1);
    }
    /* non-client: the menu bar belongs to menu.c */
    int sx = ev->x, sy = ev->y;
    /* MSG.pt is in screen coordinates; ev->x/y are relative to the top-level's X window */
    int psx = sx + top->rect.left, psy = sy + top->rect.top;
    aw_win *cap = from(q->capture);
    if (!cap && top->menu && !top->parent && sy < top->client.top) {
        if (down)
            aw_menubar_track(top->hwnd, top->menu, sx, sy, 0);
        return;
    }
    aw_win *target = cap ? cap : child_hit(top, sx, sy);
    if (!target || !target->enabled) return;
    /* scroll bars are in the non-client area: they get WM_NCLBUTTONDOWN with the hit code */
    if (down && btn == 1) {
        int ox, oy;
        aw_screen_pos(target, &ox, &oy);
        int hit = aw_scroll_hit(target, psx - ox, psy - oy);
        if (hit) {
            aw_post_input(target, WM_NCLBUTTONDOWN, (WPARAM)hit, MAKELONG(psx, psy), ev->time, psx, psy);
            return;
        }
    }
    int cx0, cy0;
    aw_win_client_origin(target, &cx0, &cy0);
    int lx = sx - cx0, ly = sy - cy0;
    /* X reports the state before a press and including a release, Win32 wants the button that changed
     * as down during its WM_*BUTTONDOWN and up during its WM_*BUTTONUP */
    uint32_t keys = mk_keys(ev->mods);
    uint32_t bit = btn == 1 ? 0x0001 : btn == 3 ? 0x0002 : btn == 2 ? 0x0010 : btn == 4 ? 0x0020 : btn == 5 ? 0x0040 : 0;
    if (down) keys |= bit;
    else keys &= ~bit;
    WPARAM wp = keys;
    if (btn >= 4) wp |= (WPARAM)((btn == 4 ? 1 : 2) << 16); /* XBUTTON1 / XBUTTON2 in the high word */
    UINT msg = button_msg(btn, down, 0);
    /* double click: a second press of the same button close in time and space */
    int dbl = 0;
    if (down && btn < 4 && q->click_hwnd == target->hwnd && q->click_btn == btn &&
        ev->time - q->click_time <= 500 && abs(sx - q->click_x) <= AW_DBLCLK_PX &&
        abs(sy - q->click_y) <= AW_DBLCLK_PX && (target->cls && (target->cls->style & CS_DBLCLKS))) {
        dbl = 1;
        q->click_hwnd = NULL;
    } else if (down && btn < 4) {
        q->click_hwnd = target->hwnd;
        q->click_btn = btn;
        q->click_x = sx;
        q->click_y = sy;
        q->click_time = ev->time;
    }
    if (dbl) msg = button_msg(btn, 1, 1);
    aw_post_input(target, msg, wp, MAKELONG(lx, ly), ev->time, psx, psy);
}

static void motion_event(aw_plat_event *ev)
{
    aw_win *top = aw_win_from_xwin(ev->win);
    if (!top) return;
    top = aw_top_ancestor(top);
    aw_queue *q = queue_of(top);
    aw_win *cap = from(q->capture);
    int sx = ev->x, sy = ev->y;
    int psx = sx + top->rect.left, psy = sy + top->rect.top; /* screen coordinates for MSG.pt */
    aw_win *target = cap ? cap : child_hit(top, sx, sy);
    if (!target) return;
    if (!cap && q->hover != target->hwnd) {
        aw_win *old = from(q->hover);
        if (old) {
            old->tracking_hover = 0;
            if (old->tracking_leave) {
                old->tracking_leave = 0;
                aw_post_input(old, WM_MOUSELEAVE, 0, 0, ev->time, 0, 0);
            }
        }
        q->hover = target->hwnd;
        aw_call_proc(target, WM_SETCURSOR, (WPARAM)target->hwnd, MAKELONG(1 /* HTCLIENT */, WM_MOUSEMOVE),
                     target->unicode);
        target = from(q->hover);
        if (!target) return;
    }
    if (target->tracking_hover) {
        q->hover_tick = now_ms();
        q->hover_x = psx; /* screen coordinates: aw_hover_idle converts them to the window's client */
        q->hover_y = psy;
    }
    if (!target->enabled) return;
    int cx0, cy0;
    aw_win_client_origin(target, &cx0, &cy0);
    aw_post_input(target, WM_MOUSEMOVE, mk_keys(ev->mods), MAKELONG(sx - cx0, sy - cy0), ev->time, psx, psy);
}

static void leave_top(aw_win *top)
{
    aw_queue *q = queue_of(top);
    aw_win *old = from(q->hover);
    if (old && old->tracking_leave) {
        old->tracking_leave = 0;
        aw_post_input(old, WM_MOUSELEAVE, 0, 0, now_ms(), 0, 0);
    }
    if (old) old->tracking_hover = 0;
    q->hover = NULL;
}

static void wheel_event(aw_plat_event *ev)
{
    aw_win *top = aw_win_from_xwin(ev->win);
    if (!top) return;
    top = aw_top_ancestor(top);
    aw_queue *q = queue_of(top);
    aw_win *target = child_hit(top, ev->x, ev->y);
    if (!target) target = from(q->focus);
    if (!target) target = top;
    int sx = ev->root_x, sy = ev->root_y;
    WPARAM wp = (WPARAM)(uint32_t)((int32_t)ev->wheel_delta << 16) | mk_keys(ev->mods);
    aw_post_input(target, ev->wheel_horizontal ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, wp, MAKELONG(sx, sy), ev->time,
                  sx, sy);
}

/* ------------------------------------------------------------------ dispatch of one X event */
/* The keyboard's state after a focus change or the end of a grab (PEV_KEYMAP): the asynchronous
 * state of a modifier whose release went to another window (Alt after Alt+Tab, through the window
 * manager's grab) is released, and with no key held at all every key is. */
static void keymap_sync(void)
{
    uint8_t held[512];
    plat_keymap_held(held);
    static const struct { uint8_t vk, side; uint16_t sc; } mods[] = {
        {0x10, 0xA0, 0x2A}, {0x10, 0xA1, 0x36}, {0x11, 0xA2, 0x1D}, {0x11, 0xA3, 0x11D},
        {0x12, 0xA4, 0x38}, {0x12, 0xA5, 0x138}, {0x5B, 0x5B, 0x15B}, {0x5C, 0x5C, 0x15C},
    };
    int any = 0;
    for (int i = 0; i < 512; i++)
        any |= held[i];
    for (int vk = 3; vk < 256; vk++) /* not the mouse buttons (1, 2, 4, 5, 6) */
        if (!any && vk != 4 && vk != 5 && vk != 6 && (aw_key_live[vk] & 0x80))
            aw_key_live[vk] &= 0x01;
    for (size_t i = 0; i < sizeof mods / sizeof *mods; i++)
        if (!held[mods[i].sc])
            aw_key_live[mods[i].side] &= 0x01;
    for (size_t i = 0; i < sizeof mods / sizeof *mods; i += 2) /* Shift, Ctrl, Alt: down if either side is */
        if (!held[mods[i].sc] && !held[mods[i + 1].sc])
            aw_key_live[mods[i].vk] &= 0x01;
}

void aw_input_dispatch(aw_plat_event *ev)
{
    ITRACE("input: event %d win %#x x=%d y=%d root=%d,%d", ev->type, ev->win, ev->x, ev->y, ev->root_x, ev->root_y);
    if (aw_tray_handle_event && aw_tray_handle_event(ev))
        return;
    if (aw_hook_mask & (AW_HOOK_BIT(13) | AW_HOOK_BIT(14))) { /* low-level hooks see input first */
        if (ev->type == PEV_KEYDOWN || ev->type == PEV_KEYUP) {
            if ((aw_hook_mask & AW_HOOK_BIT(13)) && aw_hooks_ll_key(ev))
                return;
        } else if (ev->type == PEV_BUTTONDOWN || ev->type == PEV_BUTTONUP || ev->type == PEV_MOTION ||
                   ev->type == PEV_WHEEL) {
            if ((aw_hook_mask & AW_HOOK_BIT(14)) && aw_hooks_ll_mouse(ev))
                return;
        }
    }
    if (ev->type == PEV_KEYMAP)
        keymap_sync();
    if (ev->type == PEV_FOCUSOUT || ev->type == PEV_KEYMAP)
        aw_dinput_feed(ev, 0, 0); /* DirectInput releases held keys (all, or those no longer held) */
    if (aw_rawinput_event(ev)) /* WM_INPUT; RIDEV_NOLEGACY: no WM_MOUSE* / WM_KEY* */
        return;
    aw_win *w = aw_win_from_xwin(ev->win);
    switch (ev->type) {
    case PEV_EXPOSE:
        if (w && w->surf && !w->parent) {
            RECT r = {ev->x, ev->y, ev->x + ev->w, ev->y + ev->h};
            plat_put(w->xwin, w->surf, &r);
        }
        break;
    case PEV_CONFIGURE:
        if (w && !w->parent)
            aw_on_configure(w, ev->x, ev->y, ev->w, ev->h);
        break;
    case PEV_CLOSE:
        if (w)
            aw_post_input(w, WM_SYSCOMMAND, SC_CLOSE, 0, ev->time, 0, 0);
        break;
    case PEV_FOCUSIN:
        if (w) {
            g_focus_out_hwnd = NULL; /* a pending loss is cancelled, or superseded by this activation */
            aw_activate_top(aw_top_ancestor(w), 1);
        }
        break;
    case PEV_FOCUSOUT:
        if (w) focus_out_later(aw_top_ancestor(w));
        break;
    case PEV_WMSTATE:
        if (w && !w->parent)
            aw_on_wm_state(w, ev->x);
        break;
    case PEV_KEYDOWN:
    case PEV_KEYUP:
        key_message(ev, ev->type == PEV_KEYDOWN);
        break;
    case PEV_BUTTONDOWN:
        button_event(ev, 1);
        break;
    case PEV_BUTTONUP:
        button_event(ev, 0);
        break;
    case PEV_MOTION:
        motion_event(ev);
        break;
    case PEV_WHEEL:
        wheel_event(ev);
        break;
    case PEV_LEAVE:
        if (w) leave_top(aw_top_ancestor(w));
        break;
    default:
        break;
    }
}

/* ---- SendInput ---------------------------------------------------------------------------
 * Injects input into the runtime's own window manager: keyboard events go to the focused window
 * of the active top level, mouse events to the top-level window (and child) under the pointer, and
 * both update the live key state like X input does. Absolute coordinates are mapped over the
 * screen the way MOUSEEVENTF_ABSOLUTE specifies (0..65535). */
typedef struct {
    DWORD type;
    AW_PAD64(pad)
    union {
        struct {
            LONG dx, dy;
            DWORD data, flags, time;
            AW_PAD64(pad2)
            ULONG_PTR extra;
        } mouse;
        struct {
            WORD vk, scan;
            DWORD flags, time;
            AW_PAD64(pad3)
            ULONG_PTR extra;
        } key;
    } u;
} INPUT_L;
_Static_assert(sizeof(INPUT_L) == (AW_X86 ? 28 : 40), "INPUT layout");

#define INPUT_MOUSE 0
#define INPUT_KEYBOARD 1
#define INPUT_HARDWARE 2

UINT WINAPI __aw_user32_MapVirtualKeyA(UINT code, UINT type);
int WINAPI __aw_user32_ToAscii(UINT vk, UINT scancode, const BYTE *ks, WORD *buf, UINT flags);
HWND WINAPI __aw_user32_WindowFromPoint(POINT pt);

static uint32_t live_mods(void)
{
    uint32_t m = 0;
    if (aw_key_live[0x10] & 0x80)
        m |= AW_MOD_SHIFT;
    if ((aw_key_live[0x11] & 0x80) || (aw_key_live[0xA2] & 0x80) || (aw_key_live[0xA3] & 0x80))
        m |= AW_MOD_CTRL;
    if ((aw_key_live[0x12] & 0x80) || (aw_key_live[0xA4] & 0x80) || (aw_key_live[0xA5] & 0x80))
        m |= AW_MOD_ALT;
    if (aw_key_live[1] & 0x80)
        m |= AW_MOD_LBUTTON;
    if (aw_key_live[2] & 0x80)
        m |= AW_MOD_RBUTTON;
    if (aw_key_live[4] & 0x80)
        m |= AW_MOD_MBUTTON;
    return m;
}

static aw_win *active_top_window(void)
{
    aw_queue *q = cur_q();
    aw_win *w = from(q->active);
    return w ? aw_top_ancestor(w) : NULL;
}

static void send_key(const INPUT_L *in)
{
    DWORD flags = in->u.key.flags;
    int down = !(flags & KEYEVENTF_KEYUP);
    aw_win *top = active_top_window();
    aw_plat_event ev;
    memset(&ev, 0, sizeof ev);
    ev.time = now_ms();
    ev.mods = live_mods();
    if (flags & KEYEVENTF_UNICODE) {
        WCHAR text[2] = {(WCHAR)in->u.key.scan, 0};
        char *u = aw_w2u(text, -1);
        if (u) {
            if (strlen(u) < sizeof ev.text)
                memcpy(ev.text, u, strlen(u) + 1);
            free(u);
        }
        ev.vk = 0xE7; /* VK_PACKET: the character travels in the message, not in a key */
        ev.scancode = 0;
    } else {
        if (flags & KEYEVENTF_SCANCODE) { /* wVk is ignored: the key comes from the scan code */
            UINT sc = in->u.key.scan & 0xFF;
            ev.vk = (int)__aw_user32_MapVirtualKeyA((flags & KEYEVENTF_EXTENDEDKEY) ? 0xE000 | sc : sc, 3);
            ev.scancode = (int)sc;
        } else {
            ev.vk = in->u.key.vk;
            ev.scancode = in->u.key.scan ? in->u.key.scan : (int)__aw_user32_MapVirtualKeyA(ev.vk, 0);
        }
        if (flags & KEYEVENTF_EXTENDEDKEY)
            ev.scancode |= 0x100;
        WORD ch[2];
        BYTE ks[256];
        memcpy(ks, aw_key_live, sizeof ks);
        if (__aw_user32_ToAscii((UINT)ev.vk, (UINT)(ev.scancode & 0xFF), ks, ch, 0) == 1) {
            char *u = aw_w2u(ch, 1);
            if (u) {
                if (strlen(u) < sizeof ev.text)
                    memcpy(ev.text, u, strlen(u) + 1);
                free(u);
            }
        }
    }
    ev.type = down ? PEV_KEYDOWN : PEV_KEYUP;
    if (aw_hooks_ll_key_injected(&ev, in->u.key.extra)) /* a low-level hook swallowed it */
        return;
    top = active_top_window(); /* the hook may have changed the active window */
    if (!top || !top->xwin) { /* no window has focus: the input goes to the system */
        if (ev.vk)
            aw_key_set(ev.vk, down, 0);
        return;
    }
    ev.win = top->xwin;
    key_message(&ev, down);
}

static void move_pointer(const INPUT_L *in)
{
    int x = 0, y = 0;
    if (aw_display)
        plat_cursor_pos(&x, &y);
    if (in->u.mouse.flags & MOUSEEVENTF_ABSOLUTE) {
        int sw = 1024, sh = 768;
        if (aw_display)
            plat_screen_size(&sw, &sh);
        uint32_t nx = (uint32_t)in->u.mouse.dx & 0xFFFFu;
        uint32_t ny = (uint32_t)in->u.mouse.dy & 0xFFFFu;
        x = (int)((uint64_t)nx * (uint32_t)(sw - 1) / 65535u);
        y = (int)((uint64_t)ny * (uint32_t)(sh - 1) / 65535u);
    } else {
        x += in->u.mouse.dx;
        y += in->u.mouse.dy;
    }
    if (aw_display)
        plat_warp_pointer(x, y);
    aw_queue *q = cur_q();
    q->last_pt.x = x;
    q->last_pt.y = y;
}

static aw_win *window_at(int x, int y)
{
    POINT pt = {x, y};
    HWND h = __aw_user32_WindowFromPoint(pt);
    aw_win *w = from(h);
    return w ? aw_top_ancestor(w) : NULL;
}

static void mouse_event_at(const INPUT_L *in)
{
    int x, y;
    if (aw_display) {
        plat_cursor_pos(&x, &y);
    } else {
        aw_queue *q = cur_q();
        x = q->last_pt.x;
        y = q->last_pt.y;
    }
    aw_win *top = window_at(x, y);
    if (!top)
        top = active_top_window();
    /* without a window under the pointer only the low-level hooks see the input */
    int nowin = !top || !top->xwin;
    if (nowin && !(aw_hook_mask & AW_HOOK_BIT(14)))
        return;
    aw_plat_event ev;
    memset(&ev, 0, sizeof ev);
    ev.win = nowin ? 0 : top->xwin;
    ev.time = now_ms();
    ev.mods = live_mods();
    ev.x = nowin ? x : x - top->rect.left;
    ev.y = nowin ? y : y - top->rect.top;
    ev.root_x = x;
    ev.root_y = y;
    /* one INPUT may carry several actions (a click is often LEFTDOWN | LEFTUP): each flag is an
     * event of its own, in the order Windows processes them */
    DWORD f = in->u.mouse.flags;
    ULONG_PTR extra = in->u.mouse.extra;
    if (f & MOUSEEVENTF_MOVE) {
        ev.type = PEV_MOTION;
        if (!aw_hooks_ll_mouse_injected(&ev, extra) && !nowin)
            motion_event(&ev);
    }
    static const struct { DWORD flag; int btn, down; } acts[] = {
        {MOUSEEVENTF_LEFTDOWN, 1, 1},   {MOUSEEVENTF_LEFTUP, 1, 0},   {MOUSEEVENTF_RIGHTDOWN, 3, 1},
        {MOUSEEVENTF_RIGHTUP, 3, 0},    {MOUSEEVENTF_MIDDLEDOWN, 2, 1}, {MOUSEEVENTF_MIDDLEUP, 2, 0},
        {MOUSEEVENTF_XDOWN, 4, 1},      {MOUSEEVENTF_XUP, 4, 0},
    };
    for (size_t i = 0; i < sizeof acts / sizeof acts[0]; i++) {
        if (!(f & acts[i].flag))
            continue;
        int btn = acts[i].btn;
        if (btn == 4 && (in->u.mouse.data & 0x0002)) /* XBUTTON2 */
            btn = 5;
        ev.mods = live_mods(); /* X semantics: the state before this event */
        ev.button = btn;
        ev.type = acts[i].down ? PEV_BUTTONDOWN : PEV_BUTTONUP;
        if (!aw_hooks_ll_mouse_injected(&ev, extra) && !nowin)
            button_event(&ev, acts[i].down);
    }
    /* the wheel delta is mouseData itself, a signed multiple of WHEEL_DELTA (120) */
    if (f & MOUSEEVENTF_WHEEL) {
        ev.wheel_delta = (int)(LONG)in->u.mouse.data;
        ev.wheel_horizontal = 0;
        ev.type = PEV_WHEEL;
        if (!aw_hooks_ll_mouse_injected(&ev, extra) && !nowin)
            wheel_event(&ev);
    }
    if (f & MOUSEEVENTF_HWHEEL) {
        ev.wheel_delta = (int)(LONG)in->u.mouse.data;
        ev.wheel_horizontal = 1;
        ev.type = PEV_WHEEL;
        if (!aw_hooks_ll_mouse_injected(&ev, extra) && !nowin)
            wheel_event(&ev);
    }
}

API(user32, UINT, SendInput, (UINT count, const INPUT_L *inputs, int size))
{
    if (size != sizeof(INPUT_L) || (count && !inputs)) {
        aw_set_last_error(87);
        return 0;
    }
    for (UINT i = 0; i < count; i++) {
        const INPUT_L *in = &inputs[i];
        switch (in->type) {
        case INPUT_KEYBOARD:
            send_key(in);
            break;
        case INPUT_MOUSE:
            if (in->u.mouse.flags & MOUSEEVENTF_MOVE)
                move_pointer(in);
            mouse_event_at(in);
            break;
        case INPUT_HARDWARE:
            break;
        default:
            aw_set_last_error(87);
            return 0;
        }
    }
    return count;
}

/* ====================================================================== */
/* foreground permission, drag detection and key names                    */
/* ====================================================================== */
#define ERR_INVALID_PARAMETER 87
extern DWORD WINAPI __aw_kernel32_Sleep(DWORD ms);
extern int WINAPI __aw_user32_GetSystemMetrics(int idx);

API(user32, BOOL, AllowSetForegroundWindow, (DWORD pid))
{
    (void)pid;
    return TRUE; /* this process may always take the foreground here */
}

/* DragDetect: a modal loop over the mouse messages (which also keeps the input state current) until
 * the pointer leaves the SM_CXDRAG x SM_CYDRAG rectangle around pt (screen coordinates): TRUE, a drag;
 * or the left button is released or Esc pressed: FALSE. */
extern BOOL WINAPI __aw_user32_PeekMessageW(MSG *m, HWND h, UINT lo, UINT hi, UINT rm);

API(user32, BOOL, DragDetect, (HWND hwnd, POINT pt))
{
    (void)hwnd;
    if (!(aw_key_live[VK_LBUTTON] & 0x80))
        return FALSE;
    int cx = __aw_user32_GetSystemMetrics(68 /* SM_CXDRAG */);
    int cy = __aw_user32_GetSystemMetrics(69 /* SM_CYDRAG */);
    if (cx <= 0)
        cx = 4;
    if (cy <= 0)
        cy = 4;
    for (;;) {
        MSG m;
        while (__aw_user32_PeekMessageW(&m, NULL, 0x200 /* WM_MOUSEFIRST */, 0x20E /* WM_MOUSELAST */, 1 /* PM_REMOVE */))
            if (m.message == 0x202 /* WM_LBUTTONUP */)
                return FALSE;
        if (__aw_user32_PeekMessageW(&m, NULL, 0x100 /* WM_KEYDOWN */, 0x100, 0 /* PM_NOREMOVE */) &&
            m.wParam == 0x1B /* VK_ESCAPE */) {
            __aw_user32_PeekMessageW(&m, NULL, 0x100, 0x100, 1);
            return FALSE;
        }
        if (!(aw_key_live[VK_LBUTTON] & 0x80))
            return FALSE;
        POINT now;
        if (!__aw_user32_GetCursorPos(&now))
            return FALSE;
        if (now.x < pt.x - cx || now.x > pt.x + cx || now.y < pt.y - cy || now.y > pt.y + cy)
            return TRUE;
        __aw_kernel32_Sleep(5);
    }
}

/* keybd_event: the legacy form of SendInput with one keyboard INPUT */
API(user32, void, keybd_event, (BYTE vk, BYTE scan, DWORD flags, ULONG_PTR extra))
{
    INPUT_L in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.u.key.vk = vk;
    in.u.key.scan = scan;
    in.u.key.flags = flags;
    in.u.key.extra = extra;
    __aw_user32_SendInput(1, &in, sizeof in);
}

API(user32, BOOL, GetKeyboardLayoutNameW, (WCHAR *name))
{
    static const char klid[] = "00000409"; /* en-US */
    if (!name) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    for (int i = 0; i < (int)sizeof klid; i++)
        name[i] = (WCHAR)(unsigned char)klid[i];
    return TRUE;
}

/* Key names of the en-US layout by PC set-1 scancode (bits 16-23 of the key message's lParam);
 * `ext` is the E0 prefix (bit 24): the same scancode names another key with it. */
typedef struct {
    BYTE sc, ext;
    const char *name;
} keyname;

static const keyname key_names[] = {
    {0x01, 0, "Esc"}, {0x02, 0, "1"}, {0x03, 0, "2"}, {0x04, 0, "3"}, {0x05, 0, "4"}, {0x06, 0, "5"},
    {0x07, 0, "6"}, {0x08, 0, "7"}, {0x09, 0, "8"}, {0x0A, 0, "9"}, {0x0B, 0, "0"}, {0x0C, 0, "-"},
    {0x0D, 0, "="}, {0x0E, 0, "Backspace"}, {0x0F, 0, "Tab"}, {0x10, 0, "Q"}, {0x11, 0, "W"}, {0x12, 0, "E"},
    {0x13, 0, "R"}, {0x14, 0, "T"}, {0x15, 0, "Y"}, {0x16, 0, "U"}, {0x17, 0, "I"}, {0x18, 0, "O"},
    {0x19, 0, "P"}, {0x1A, 0, "["}, {0x1B, 0, "]"}, {0x1C, 0, "Enter"}, {0x1C, 1, "Num Enter"},
    {0x1D, 0, "Ctrl"}, {0x1D, 1, "Right Ctrl"}, {0x1E, 0, "A"}, {0x1F, 0, "S"}, {0x20, 0, "D"},
    {0x21, 0, "F"}, {0x22, 0, "G"}, {0x23, 0, "H"}, {0x24, 0, "J"}, {0x25, 0, "K"}, {0x26, 0, "L"},
    {0x27, 0, ";"}, {0x28, 0, "'"}, {0x29, 0, "`"}, {0x2A, 0, "Shift"}, {0x2B, 0, "\\"}, {0x2C, 0, "Z"},
    {0x2D, 0, "X"}, {0x2E, 0, "C"}, {0x2F, 0, "V"}, {0x30, 0, "B"}, {0x31, 0, "N"}, {0x32, 0, "M"},
    {0x33, 0, ","}, {0x34, 0, "."}, {0x35, 0, "/"}, {0x35, 1, "Num /"}, {0x36, 0, "Right Shift"},
    {0x37, 0, "Num *"}, {0x37, 1, "Prnt Scrn"}, {0x38, 0, "Alt"}, {0x38, 1, "Right Alt"}, {0x39, 0, "Space"},
    {0x3A, 0, "Caps Lock"}, {0x3B, 0, "F1"}, {0x3C, 0, "F2"}, {0x3D, 0, "F3"}, {0x3E, 0, "F4"},
    {0x3F, 0, "F5"}, {0x40, 0, "F6"}, {0x41, 0, "F7"}, {0x42, 0, "F8"}, {0x43, 0, "F9"}, {0x44, 0, "F10"},
    {0x45, 0, "Pause"}, {0x45, 1, "Num Lock"}, {0x46, 0, "Scroll Lock"}, {0x46, 1, "Break"},
    {0x47, 0, "Num 7"}, {0x47, 1, "Home"}, {0x48, 0, "Num 8"}, {0x48, 1, "Up"}, {0x49, 0, "Num 9"},
    {0x49, 1, "Page Up"}, {0x4A, 0, "Num -"}, {0x4B, 0, "Num 4"}, {0x4B, 1, "Left"}, {0x4C, 0, "Num 5"},
    {0x4D, 0, "Num 6"}, {0x4D, 1, "Right"}, {0x4E, 0, "Num +"}, {0x4F, 0, "Num 1"}, {0x4F, 1, "End"},
    {0x50, 0, "Num 2"}, {0x50, 1, "Down"}, {0x51, 0, "Num 3"}, {0x51, 1, "Page Down"}, {0x52, 0, "Num 0"},
    {0x52, 1, "Insert"}, {0x53, 0, "Num Del"}, {0x53, 1, "Delete"}, {0x54, 0, "Sys Req"}, {0x56, 0, "\\"},
    {0x57, 0, "F11"}, {0x58, 0, "F12"}, {0x5B, 1, "Left Windows"}, {0x5C, 1, "Right Windows"},
    {0x5D, 1, "Application"},
};

API(user32, int, GetKeyNameTextW, (LONG lParam, WCHAR *buf, int cch))
{
    if (!buf || cch <= 0) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    BYTE sc = (BYTE)(lParam >> 16);
    int ext = (lParam >> 24) & 1;
    const keyname *k = NULL;
    for (size_t i = 0; i < sizeof key_names / sizeof *key_names && !k; i++)
        if (key_names[i].sc == sc && key_names[i].ext == ext)
            k = &key_names[i];
    for (size_t i = 0; i < sizeof key_names / sizeof *key_names && !k; i++)
        if (key_names[i].sc == sc && !key_names[i].ext)
            k = &key_names[i];
    if (!k) {
        buf[0] = 0;
        return 0;
    }
    const char *name = k->name;
    if ((lParam & (1 << 25)) && !strncmp(name, "Right ", 6) && /* "don't care" bit: Ctrl, Shift, Alt */
        (!strcmp(name + 6, "Ctrl") || !strcmp(name + 6, "Shift") || !strcmp(name + 6, "Alt")))
        name += 6;
    int n = 0;
    for (; name[n] && n + 1 < cch; n++)
        buf[n] = (WCHAR)(unsigned char)name[n];
    buf[n] = 0;
    return n;
}
