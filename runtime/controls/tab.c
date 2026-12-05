/* anywin runtime - SysTabControl32 (tab control, WC_TABCONTROL).
 *
 * Items hold a caption, an image index, a state (TCIS_*) and cbExtra bytes of application data
 * (TCM_SETITEMEXTRA; an LPARAM by default). TCITEM is read and written as the A or W message
 * says (the caption is converted; ANSI is UTF-8 in this runtime). The selection follows the
 * comctl32 rules Wine implements: TCM_SETCURSEL sends no notification, a click or an arrow key
 * sends TCN_SELCHANGING (a nonzero answer keeps the old tab) and TCN_SELCHANGE, a release sends
 * NM_CLICK. Tabs are laid out along the top (TCS_MULTILINE wraps them into rows, without moving
 * the selected row next to the panel); TCS_BOTTOM / TCS_VERTICAL placements are drawn at the top.
 * TCS_OWNERDRAWFIXED tabs are drawn by the parent through WM_DRAWITEM (ODT_TAB, itemData = the
 * item's first LPARAM of data). Images are kept but not drawn. */
#include "ctl.h"
#include <stdlib.h>
#include <string.h>

#define TAB_PAD_X 6         /* default TCM_SETPADDING */
#define TAB_PAD_Y 3
#define TAB_MIN_W 54        /* default minimum tab width */
#define TAB_BORDER 2        /* control border and display area padding (TCM_ADJUSTRECT) */
#define TAB_DISPLAY_PAD 2
#define TAB_SEL_INFLATE 2   /* the selected tab is drawn this much larger */

#ifndef WM_STYLECHANGED
#define WM_STYLECHANGED 0x007D
#endif

typedef struct {
    NMHDR hdr;
    WORD wVKey;
    UINT flags;
} NMTCKEYDOWN_;

typedef struct {
    WCHAR *text;      /* owned, NULL = none */
    int image;
    DWORD state;      /* TCIS_*; TCM_SETCURSEL and the user's selection move TCIS_BUTTONPRESSED */
    BYTE *extra;      /* cbextra bytes */
    RECT rc;          /* layout: client coordinates, unselected size */
} tab_item;

typedef struct {
    HWND hwnd;
    tab_item *items;
    int n, cap;
    int cursel, focus;
    int cbextra;
    int fixed_w, fixed_h;
    int pad_x, pad_y;
    int min_w;        /* -1: default */
    int rows, tab_h;
    DWORD exstyle;
    HIMAGELIST il;
    HWND tooltips;
    int unicode_fmt;
} tab_t;

static tab_t *tab_of(HWND hwnd) { return (tab_t *)ctl_get(hwnd); }
static DWORD tab_style(tab_t *t) { return (DWORD)__aw_user32_GetWindowLongW(t->hwnd, GWL_STYLE); }

/* ------------------------------------------------------------------ layout */
static void tab_layout(tab_t *t)
{
    HDC hdc = __aw_user32_GetDC(t->hwnd);
    HFONT font = ctl_font(t->hwnd);
    DWORD style = tab_style(t);
    RECT cr;
    __aw_user32_GetClientRect(t->hwnd, &cr);
    int fh = ctl_font_height(t->hwnd);
    t->tab_h = t->fixed_h > 0 ? t->fixed_h : fh + 2 * t->pad_y + 1;
    int minw = t->min_w < 0 ? TAB_MIN_W : t->min_w;
    int x = TAB_SEL_INFLATE, row = 0;
    int maxx = cr.right - TAB_SEL_INFLATE;
    for (int i = 0; i < t->n; i++) {
        tab_item *it = &t->items[i];
        int w;
        if ((style & (TCS_FIXEDWIDTH | TCS_OWNERDRAWFIXED)) && t->fixed_w > 0) {
            w = t->fixed_w;
        } else {
            SIZE sz = {0, 0};
            if (hdc && it->text)
                ctl_get_text_size(hdc, font, it->text, -1, &sz);
            w = sz.cx + 2 * t->pad_x;
            if (w < minw)
                w = minw;
        }
        if ((style & TCS_MULTILINE) && x > TAB_SEL_INFLATE && x + w > maxx) {
            row++;
            x = TAB_SEL_INFLATE;
        }
        it->rc.left = x;
        it->rc.right = x + w;
        it->rc.top = TAB_SEL_INFLATE + row * t->tab_h;
        it->rc.bottom = it->rc.top + t->tab_h;
        x += w;
    }
    t->rows = t->n ? row + 1 : 0;
    if (hdc)
        __aw_user32_ReleaseDC(t->hwnd, hdc);
}

static void tab_changed(tab_t *t)
{
    tab_layout(t);
    __aw_user32_InvalidateRect(t->hwnd, NULL, TRUE);
}

static int tab_hit(tab_t *t, POINT pt, UINT *flags)
{
    for (int i = 0; i < t->n; i++) {
        RECT r = t->items[i].rc;
        if (i == t->cursel) {
            r.left -= TAB_SEL_INFLATE;
            r.right += TAB_SEL_INFLATE;
            r.top -= TAB_SEL_INFLATE;
        }
        if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom) {
            if (flags)
                *flags = TCHT_ONITEMLABEL;
            return i;
        }
    }
    if (flags)
        *flags = TCHT_NOWHERE;
    return -1;
}

/* ------------------------------------------------------------------ items */
static LRESULT tab_notify(tab_t *t, UINT code)
{
    NMHDR n;
    n.hwndFrom = t->hwnd;
    n.idFrom = (UINT_PTR)__aw_user32_GetDlgCtrlID(t->hwnd);
    n.code = code;
    return ctl_send_parent(t->hwnd, WM_NOTIFY, (WPARAM)n.idFrom, (LPARAM)&n);
}

static void item_set_text(tab_item *it, const void *text, int unicode)
{
    ctl_wfree(it->text);
    it->text = NULL;
    if (!text)
        return;
    it->text = unicode ? ctl_wdup((const WCHAR *)text) : ctl_wstr((const char *)text);
}

/* TCM_SETITEM / TCM_INSERTITEM: the members the mask names */
static void item_apply(tab_t *t, tab_item *it, const TCITEMW *ti, int unicode)
{
    if (ti->mask & TCIF_TEXT)
        item_set_text(it, ti->pszText, unicode);
    if (ti->mask & TCIF_IMAGE)
        it->image = ti->iImage;
    if (ti->mask & TCIF_PARAM)
        memcpy(it->extra, &ti->lParam, (size_t)t->cbextra);
    if (ti->mask & TCIF_STATE)
        it->state = (it->state & ~ti->dwStateMask) | (ti->dwState & ti->dwStateMask);
}

static LRESULT tab_insert(tab_t *t, int at, const TCITEMW *ti, int unicode)
{
    if (!ti || at < 0)
        return -1;
    if (at > t->n)
        at = t->n;
    if (t->n == t->cap) {
        int nc = t->cap ? t->cap * 2 : 8;
        tab_item *ni = realloc(t->items, (size_t)nc * sizeof *ni);
        if (!ni)
            return -1;
        t->items = ni;
        t->cap = nc;
    }
    tab_item it;
    memset(&it, 0, sizeof it);
    it.image = -1;
    it.extra = calloc(1, t->cbextra > 0 ? (size_t)t->cbextra : 1);
    if (!it.extra)
        return -1;
    item_apply(t, &it, ti, unicode);
    memmove(&t->items[at + 1], &t->items[at], (size_t)(t->n - at) * sizeof *t->items);
    t->items[at] = it;
    t->n++;
    if (t->n == 1) { /* the first tab of an empty control is selected */
        t->cursel = 0;
        t->focus = 0;
    } else {
        if (t->cursel >= at)
            t->cursel++;
        if (t->focus >= at)
            t->focus++;
    }
    tab_changed(t);
    return at;
}

static void item_free(tab_item *it)
{
    ctl_wfree(it->text);
    free(it->extra);
    it->text = NULL;
    it->extra = NULL;
}

static BOOL tab_delete(tab_t *t, int i)
{
    if (i < 0 || i >= t->n)
        return FALSE;
    item_free(&t->items[i]);
    memmove(&t->items[i], &t->items[i + 1], (size_t)(t->n - i - 1) * sizeof *t->items);
    t->n--;
    if (t->cursel == i)
        t->cursel = -1;
    else if (t->cursel > i)
        t->cursel--;
    if (t->focus == i)
        t->focus = -1;
    else if (t->focus > i)
        t->focus--;
    tab_changed(t);
    return TRUE;
}

static void tab_clear(tab_t *t)
{
    for (int i = 0; i < t->n; i++)
        item_free(&t->items[i]);
    t->n = 0;
    t->cursel = -1;
    t->focus = -1;
}

/* TCM_GETITEM (TAB_GetItemT) */
static BOOL tab_get(tab_t *t, int i, TCITEMW *ti, int unicode)
{
    if (!ti)
        return FALSE;
    if (i < 0 || i >= t->n)
        return FALSE;
    const tab_item *it = &t->items[i];
    if (ti->mask & TCIF_IMAGE)
        ti->iImage = it->image;
    if (ti->mask & TCIF_PARAM)
        memcpy(&ti->lParam, it->extra, (size_t)t->cbextra);
    if (ti->mask & TCIF_STATE)
        ti->dwState = it->state & ti->dwStateMask;
    if ((ti->mask & TCIF_TEXT) && ti->pszText && ti->cchTextMax > 0) {
        const WCHAR *s = it->text ? it->text : ctl_empty_w;
        if (unicode) {
            int n = ctl_wlen(s);
            if (n > ti->cchTextMax - 1)
                n = ti->cchTextMax - 1;
            memcpy(ti->pszText, s, (size_t)n * sizeof(WCHAR));
            ti->pszText[n] = 0;
        } else {
            char *u = aw_w2u(s, -1);
            char *dst = (char *)ti->pszText;
            int n = u ? (int)strlen(u) : 0;
            if (n > ti->cchTextMax - 1)
                n = ti->cchTextMax - 1;
            if (u)
                memcpy(dst, u, (size_t)n);
            dst[n] = 0;
            free(u);
        }
    }
    return TRUE;
}

/* moves the selection (and TCIS_BUTTONPRESSED, as Wine's TAB_SetCurSel does) */
static void tab_set_sel(tab_t *t, int i)
{
    if (t->cursel >= 0 && t->cursel < t->n)
        t->items[t->cursel].state &= ~(DWORD)TCIS_BUTTONPRESSED;
    t->cursel = i >= 0 && i < t->n ? i : -1;
    t->focus = t->cursel;
    if (t->cursel >= 0)
        t->items[t->cursel].state |= TCIS_BUTTONPRESSED;
    __aw_user32_InvalidateRect(t->hwnd, NULL, TRUE);
}

/* selection by the user: TCN_SELCHANGING may refuse it */
static void tab_user_select(tab_t *t, int i)
{
    if (i < 0 || i >= t->n || i == t->cursel)
        return;
    HWND h = t->hwnd;
    if (tab_notify(t, TCN_SELCHANGING))
        return;
    if (!(t = tab_of(h)) || i >= t->n)
        return;
    tab_set_sel(t, i);
    tab_notify(t, TCN_SELCHANGE);
}

static void tab_adjust_rect(tab_t *t, BOOL larger, RECT *rc)
{
    int tabs = t->tab_h * t->rows;
    int in = TAB_BORDER + TAB_DISPLAY_PAD;
    if (larger) {
        rc->top -= tabs;
        rc->left -= in;
        rc->top -= in;
        rc->right += in;
        rc->bottom += in;
    } else {
        rc->left += in;
        rc->top += in;
        rc->right -= in;
        rc->bottom -= in;
        rc->top += tabs;
    }
}

/* ------------------------------------------------------------------ painting */
static void edge(HDC hdc, const RECT *r, int sel, int open_bottom)
{
    COLORREF hi = __aw_user32_GetSysColor(COLOR_BTNHIGHLIGHT);
    COLORREF sh = __aw_user32_GetSysColor(COLOR_BTNSHADOW);
    COLORREF dk = __aw_user32_GetSysColor(COLOR_3DDKSHADOW);
    (void)sel;
    ctl_hline(hdc, r->left + 1, r->right - 1, r->top, hi);
    ctl_vline(hdc, r->left, r->top + 1, r->bottom, hi);
    ctl_vline(hdc, r->right - 1, r->top + 1, r->bottom, dk);
    ctl_vline(hdc, r->right - 2, r->top + 1, r->bottom, sh);
    if (!open_bottom)
        ctl_hline(hdc, r->left, r->right, r->bottom - 1, sh);
}

static void tab_paint(tab_t *t)
{
    PAINTSTRUCT ps;
    HWND hwnd = t->hwnd;
    HDC hdc = __aw_user32_BeginPaint(hwnd, &ps);
    if (!hdc)
        return;
    RECT cr;
    __aw_user32_GetClientRect(t->hwnd, &cr);
    DWORD style = tab_style(t);
    HBRUSH face = __aw_user32_GetSysColorBrush(COLOR_BTNFACE);
    if (face)
        __aw_user32_FillRect(hdc, &cr, face);
    /* the display area below the tabs */
    RECT panel = cr;
    panel.top = TAB_SEL_INFLATE + t->rows * t->tab_h;
    if (panel.bottom > panel.top) {
        COLORREF hi = __aw_user32_GetSysColor(COLOR_BTNHIGHLIGHT);
        COLORREF sh = __aw_user32_GetSysColor(COLOR_BTNSHADOW);
        COLORREF dk = __aw_user32_GetSysColor(COLOR_3DDKSHADOW);
        ctl_hline(hdc, panel.left, panel.right, panel.top, hi);
        ctl_vline(hdc, panel.left, panel.top, panel.bottom, hi);
        ctl_vline(hdc, panel.right - 1, panel.top, panel.bottom, dk);
        ctl_vline(hdc, panel.right - 2, panel.top + 1, panel.bottom - 1, sh);
        ctl_hline(hdc, panel.left, panel.right, panel.bottom - 1, dk);
        ctl_hline(hdc, panel.left + 1, panel.right - 1, panel.bottom - 2, sh);
    }
    HFONT font = ctl_font(t->hwnd);
    int focused = __aw_user32_GetFocus() == t->hwnd;
    UINT id = (UINT)__aw_user32_GetDlgCtrlID(t->hwnd);
    for (int pass = 0; pass < 2; pass++) { /* the selected tab last, over its neighbours */
        for (int i = 0; i < t->n; i++) {
            int sel = i == t->cursel;
            if (sel != pass)
                continue;
            tab_item *it = &t->items[i];
            RECT r = it->rc;
            if (sel) {
                r.left -= TAB_SEL_INFLATE;
                r.right += TAB_SEL_INFLATE;
                r.top -= TAB_SEL_INFLATE;
                r.bottom += 1; /* joins the panel */
            }
            if (face)
                __aw_user32_FillRect(hdc, &r, face);
            edge(hdc, &r, sel, 1);
            RECT tr = it->rc;
            tr.left += 1;
            tr.right -= 2;
            tr.top += 1;
            if (style & TCS_OWNERDRAWFIXED) {
                DRAWITEMSTRUCT dis;
                memset(&dis, 0, sizeof dis);
                dis.CtlType = ODT_TAB;
                dis.CtlID = id;
                dis.itemID = (UINT)i;
                dis.itemAction = ODA_DRAWENTIRE;
                dis.itemState = sel ? ODS_SELECTED : 0;
                if (sel && focused)
                    dis.itemState |= ODS_FOCUS;
                dis.hwndItem = t->hwnd;
                dis.hDC = hdc;
                dis.rcItem = tr;
                LPARAM data = 0;
                memcpy(&data, it->extra, (size_t)(t->cbextra < (int)sizeof data ? t->cbextra : (int)sizeof data));
                dis.itemData = (DWORD_PTR)data;
                ctl_send_parent(hwnd, WM_DRAWITEM, id, (LPARAM)&dis);
                if (!(t = tab_of(hwnd))) { /* destroyed by the parent */
                    __aw_user32_EndPaint(hwnd, &ps);
                    return;
                }
            } else if (it->text) {
                ctl_text(hdc, font, it->text, tr, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX,
                         __aw_user32_GetSysColor((it->state & TCIS_HIGHLIGHTED) ? COLOR_HIGHLIGHT : COLOR_BTNTEXT));
            }
            if (sel && focused && !(style & TCS_OWNERDRAWFIXED)) {
                RECT fr = tr;
                fr.left += 2;
                fr.right -= 1;
                fr.top += 1;
                fr.bottom -= 2;
                ctl_draw_focus(hdc, &fr);
            }
        }
    }
    __aw_user32_EndPaint(t->hwnd, &ps);
}

/* ------------------------------------------------------------------ messages */
static LRESULT tab_msg(HWND hwnd, tab_t *t, UINT msg, WPARAM wp, LPARAM lp, int *handled)
{
    *handled = 1;
    switch (msg) {
    case TCM_GETITEMCOUNT:
        return t->n;
    case TCM_GETITEMA:
    case TCM_GETITEMW:
        return tab_get(t, (int)wp, (TCITEMW *)lp, msg == TCM_GETITEMW);
    case TCM_SETITEMA:
    case TCM_SETITEMW:
        if (!lp || (int)wp < 0 || (int)wp >= t->n)
            return FALSE;
        item_apply(t, &t->items[(int)wp], (const TCITEMW *)lp, msg == TCM_SETITEMW);
        tab_changed(t);
        return TRUE;
    case TCM_INSERTITEMA:
    case TCM_INSERTITEMW:
        return tab_insert(t, (int)wp, (const TCITEMW *)lp, msg == TCM_INSERTITEMW);
    case TCM_DELETEITEM:
        return tab_delete(t, (int)wp);
    case TCM_DELETEALLITEMS:
        tab_clear(t);
        tab_changed(t);
        return TRUE;
    case TCM_GETITEMRECT:
        if ((int)wp < 0 || (int)wp >= t->n || !lp)
            return FALSE;
        *(RECT *)lp = t->items[(int)wp].rc;
        return TRUE;
    case TCM_GETCURSEL:
        return t->cursel;
    case TCM_SETCURSEL: {
        int prev = t->cursel, i = (int)wp;
        if (i >= t->n)
            return -1;
        if (i != prev)
            tab_set_sel(t, i);
        return prev;
    }
    case TCM_HITTEST: {
        TCHITTESTINFO *hi = (TCHITTESTINFO *)lp;
        return hi ? tab_hit(t, hi->pt, &hi->flags) : -1;
    }
    case TCM_SETITEMEXTRA:
        if (t->n || (int)wp < 0)
            return FALSE;
        t->cbextra = (int)wp;
        return TRUE;
    case TCM_ADJUSTRECT:
        if (lp)
            tab_adjust_rect(t, (BOOL)wp, (RECT *)lp);
        return 0;
    case TCM_SETITEMSIZE: {
        LRESULT old = MAKELONG(t->fixed_w > 0 ? t->fixed_w : 0, t->tab_h);
        t->fixed_w = (short)LOWORD(lp);
        t->fixed_h = (short)HIWORD(lp);
        tab_changed(t);
        return old;
    }
    case TCM_REMOVEIMAGE:
        for (int i = 0; i < t->n; i++) {
            if (t->items[i].image == (int)wp)
                t->items[i].image = -1;
            else if (t->items[i].image > (int)wp)
                t->items[i].image--;
        }
        __aw_user32_InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    case TCM_SETPADDING:
        t->pad_x = (short)LOWORD(lp);
        t->pad_y = (short)HIWORD(lp);
        tab_changed(t);
        return 0;
    case TCM_GETROWCOUNT:
        return t->rows;
    case TCM_GETTOOLTIPS:
        return (LRESULT)(uintptr_t)t->tooltips;
    case TCM_SETTOOLTIPS:
        t->tooltips = (HWND)wp;
        return 0;
    case TCM_GETCURFOCUS:
        return t->focus;
    case TCM_SETCURFOCUS: {
        int i = (int)wp;
        if (i < 0) {
            t->focus = -1;
            if (t->cursel != -1) {
                tab_set_sel(t, -1);
                tab_notify(t, TCN_SELCHANGE);
            }
        } else if (i < t->n) {
            if (tab_style(t) & TCS_BUTTONS) {
                t->focus = i;
                __aw_user32_InvalidateRect(hwnd, NULL, TRUE);
            } else {
                tab_user_select(t, i);
            }
        }
        return 0;
    }
    case TCM_SETMINTABWIDTH: {
        int old = t->min_w < 0 ? TAB_MIN_W : t->min_w;
        t->min_w = (int)lp < 0 ? -1 : (int)lp;
        tab_changed(t);
        return old;
    }
    case TCM_DESELECTALL:
        for (int i = 0; i < t->n; i++)
            if (!wp || i != t->cursel)
                t->items[i].state &= ~(DWORD)TCIS_BUTTONPRESSED;
        __aw_user32_InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    case TCM_HIGHLIGHTITEM:
        if ((int)wp < 0 || (int)wp >= t->n)
            return FALSE;
        if (LOWORD(lp))
            t->items[(int)wp].state |= TCIS_HIGHLIGHTED;
        else
            t->items[(int)wp].state &= ~(DWORD)TCIS_HIGHLIGHTED;
        __aw_user32_InvalidateRect(hwnd, NULL, TRUE);
        return TRUE;
    case TCM_SETEXTENDEDSTYLE: {
        DWORD old = t->exstyle, mask = wp ? (DWORD)wp : 0xffffffffu;
        t->exstyle = (t->exstyle & ~mask) | ((DWORD)lp & mask);
        return old;
    }
    case TCM_GETEXTENDEDSTYLE:
        return t->exstyle;
    case TCM_SETIMAGELIST: {
        HIMAGELIST old = t->il;
        t->il = (HIMAGELIST)lp;
        return (LRESULT)(uintptr_t)old;
    }
    case TCM_GETIMAGELIST:
        return (LRESULT)(uintptr_t)t->il;
    case CCM_SETUNICODEFORMAT: {
        int old = t->unicode_fmt;
        t->unicode_fmt = wp != 0;
        return old;
    }
    case CCM_GETUNICODEFORMAT:
        return t->unicode_fmt;
    case WM_PAINT:
        tab_paint(t);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
    case WM_STYLECHANGED:
        tab_changed(t);
        *handled = 0;
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
        int i = tab_hit(t, pt, NULL);
        DWORD style = tab_style(t);
        if (style & TCS_FOCUSONBUTTONDOWN)
            __aw_user32_SetFocus(hwnd);
        if (i >= 0)
            tab_user_select(t, i);
        return 0;
    }
    case WM_LBUTTONUP:
        tab_notify(t, NM_CLICK);
        return 0;
    case WM_RBUTTONUP:
        tab_notify(t, NM_RCLICK);
        return 0;
    case WM_KEYDOWN: {
        NMTCKEYDOWN_ k;
        k.hdr.hwndFrom = hwnd;
        k.hdr.idFrom = (UINT_PTR)__aw_user32_GetDlgCtrlID(hwnd);
        k.hdr.code = TCN_KEYDOWN;
        k.wVKey = (WORD)wp;
        k.flags = (UINT)lp;
        ctl_send_parent(hwnd, WM_NOTIFY, (WPARAM)k.hdr.idFrom, (LPARAM)&k);
        if (!(t = tab_of(hwnd)))
            return 0;
        int from = t->focus >= 0 ? t->focus : t->cursel;
        if (wp == VK_LEFT || wp == VK_UP)
            tab_user_select(t, from - 1);
        else if (wp == VK_RIGHT || wp == VK_DOWN)
            tab_user_select(t, from + 1);
        return 0;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        __aw_user32_InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    default:
        *handled = 0;
        return 0;
    }
}

LRESULT WINAPI aw_tab_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    tab_t *t = tab_of(hwnd);
    LRESULT res;
    int handled;
    if (msg == WM_CREATE) {
        t = ctl_alloc(hwnd, sizeof(tab_t));
        if (!t)
            return -1;
        t->hwnd = hwnd;
        t->cursel = -1;
        t->focus = -1;
        t->cbextra = (int)sizeof(LPARAM);
        t->pad_x = TAB_PAD_X;
        t->pad_y = TAB_PAD_Y;
        t->min_w = -1;
        t->unicode_fmt = 1;
        tab_layout(t);
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        if (t) {
            tab_clear(t);
            free(t->items);
        }
        ctl_free(hwnd);
        return __aw_user32_DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!t)
        return __aw_user32_DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_SETFONT) {
        ctl_common_msg(hwnd, msg, wp, lp, &res);
        tab_changed(t);
        return 0;
    }
    if (ctl_common_msg(hwnd, msg, wp, lp, &res))
        return res;
    res = tab_msg(hwnd, t, msg, wp, lp, &handled);
    if (handled)
        return res;
    return __aw_user32_DefWindowProcW(hwnd, msg, wp, lp);
}
