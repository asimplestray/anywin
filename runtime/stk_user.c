/* anywin: USER32 / IMM32 / SHELL32 pieces needed by SDL2's Windows video, events and input layers
 * (SuperTuxKart bring-up, worker wC).
 *
 *  - display enumeration: one adapter "\\.\DISPLAY1", one monitor, one mode (the X screen size,
 *    32 bpp, 60 Hz); ChangeDisplaySettingsEx accepts only that mode (no mode switching)
 *  - ClipCursor / GetClipCursor: pointer confinement with an X pointer grab (plat_confine_pointer)
 *  - raw input: user32_rawinput.c
 *  - icons: CreateIconIndirect, CreateIconFromResource, CopyImage
 *  - IMM32: no input method, "nothing" answers; SHELL32 drag and drop: accepted, never delivered
 */
#include "user32_int.h"
#include "gdi_int.h"
#include "aw_api.h"

#define E_INVALID_HANDLE 6
#define E_NOT_SUPPORTED 50
#define E_INVALID_PARAMETER 87

extern unsigned aw_clip_seq; /* user32_clip.c */
extern HBITMAP WINAPI __aw_gdi32_CreateCompatibleBitmap(HDC, int, int);
extern HANDLE WINAPI __aw_user32_MonitorFromPoint(POINT, DWORD);

static void wset(WCHAR *dst, size_t cap, const char *ascii)
{
    size_t i = 0;
    for (; ascii[i] && i + 1 < cap; i++)
        dst[i] = (WCHAR)(unsigned char)ascii[i];
    dst[i] = 0;
}

static int wmatch(const WCHAR *w, const char *ascii)
{
    for (; *ascii; w++, ascii++) {
        WCHAR a = *w, b = (WCHAR)(unsigned char)*ascii;
        if (a >= 'a' && a <= 'z') a = (WCHAR)(a - 32);
        if (b >= 'a' && b <= 'z') b = (WCHAR)(b - 32);
        if (a != b) return 0;
    }
    return *w == 0;
}

/* ====================================================================== */
/* display devices, modes and monitors                                     */
/* ====================================================================== */

#define DISPLAY_DEVICE_ATTACHED_TO_DESKTOP 0x1
#define DISPLAY_DEVICE_PRIMARY_DEVICE 0x4
#define DM_POSITION 0x20
#define DM_DISPLAYORIENTATION 0x80
#define DM_BITSPERPEL 0x40000
#define DM_PELSWIDTH 0x80000
#define DM_PELSHEIGHT 0x100000
#define DM_DISPLAYFLAGS 0x200000
#define DM_DISPLAYFREQUENCY 0x400000
#define ENUM_CURRENT_SETTINGS ((DWORD)-1)
#define ENUM_REGISTRY_SETTINGS ((DWORD)-2)
#define DISP_CHANGE_SUCCESSFUL 0
#define DISP_CHANGE_BADMODE (-2)
#define DISP_CHANGE_BADFLAGS (-4)
#define DISP_CHANGE_BADPARAM (-5)
#define CDS_TEST 0x2

#define ADAPTER_NAME "\\\\.\\DISPLAY1"

static void screen_size(int *w, int *h)
{
    *w = aw_system_metric(0);
    *h = aw_system_metric(1);
}

/* `dev` NULL or empty = the primary display; otherwise it must name the adapter (or its monitor) */
static int is_our_device(const WCHAR *dev)
{
    if (!dev || !*dev)
        return 1;
    if (wmatch(dev, ADAPTER_NAME) || wmatch(dev, "DISPLAY"))
        return 1;
    /* "\\.\DISPLAY1\Monitor0" */
    static const char pre[] = ADAPTER_NAME "\\";
    size_t n = strlen(pre);
    for (size_t i = 0; i < n; i++) {
        WCHAR a = dev[i], b = (WCHAR)(unsigned char)pre[i];
        if (a >= 'a' && a <= 'z') a = (WCHAR)(a - 32);
        if (b >= 'a' && b <= 'z') b = (WCHAR)(b - 32);
        if (a != b)
            return 0;
    }
    return 1;
}

API(user32, BOOL, EnumDisplayDevicesW, (LPCWSTR dev, DWORD num, DISPLAY_DEVICEW *dd, DWORD flags))
{
    (void)flags;
    { char *d = dev ? aw_w2u(dev, -1) : NULL; TRACE("EnumDisplayDevicesW(%s, %u, cb=%u)\n", d ? d : "NULL", num, dd ? dd->cb : 0); free(d); }
    if (!dd || dd->cb < sizeof(DISPLAY_DEVICEW)) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    if (num != 0 || !is_our_device(dev)) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD cb = dd->cb;
    memset(dd, 0, sizeof *dd);
    dd->cb = cb;
    if (!dev || !*dev || wmatch(dev, "DISPLAY")) {
        /* the adapter */
        wset(dd->DeviceName, 32, ADAPTER_NAME);
        wset(dd->DeviceString, 128, "anywin virtual display adapter");
        dd->StateFlags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE;
        wset(dd->DeviceID, 128, "PCI\\VEN_0000&DEV_0000");
        wset(dd->DeviceKey, 128, "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Video\\{00000000-0000-0000-0000-000000000000}\\0000");
    } else {
        /* the monitor attached to that adapter */
        wset(dd->DeviceName, 32, ADAPTER_NAME "\\Monitor0");
        wset(dd->DeviceString, 128, "Generic PnP Monitor");
        dd->StateFlags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP;
        wset(dd->DeviceID, 128, "MONITOR\\Default_Monitor\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000");
        wset(dd->DeviceKey, 128, "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Class\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000");
    }
    return TRUE;
}

API(user32, BOOL, EnumDisplaySettingsW, (LPCWSTR dev, DWORD mode, DEVMODEW *dm))
{
    { char *d = dev ? aw_w2u(dev, -1) : NULL; TRACE("EnumDisplaySettingsW(%s, %d, size=%u)\n", d ? d : "NULL", (int)mode, dm ? dm->dmSize : 0); free(d); }
    if (!dm || !is_our_device(dev) || (wmatch(dev ? dev : u"", ADAPTER_NAME "\\Monitor0"))) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    if (mode != 0 && mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS)
        return FALSE; /* only one mode */
    int w, h;
    screen_size(&w, &h);
    WORD size = dm->dmSize;
    (void)size;
    memset(dm, 0, sizeof *dm);
    wset(dm->dmDeviceName, 32, ADAPTER_NAME);
    dm->dmSpecVersion = 0x0401;
    dm->dmDriverVersion = 0x0401;
    dm->dmSize = sizeof(DEVMODEW);
    dm->dmFields = DM_POSITION | DM_DISPLAYORIENTATION | DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                   DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY;
    dm->dmPositionX = 0;
    dm->dmPositionY = 0;
    dm->dmBitsPerPel = 32;
    dm->dmPelsWidth = (DWORD)w;
    dm->dmPelsHeight = (DWORD)h;
    dm->dmDisplayFrequency = 60;
    return TRUE;
}

API(user32, LONG, ChangeDisplaySettingsExW, (LPCWSTR dev, DEVMODEW *dm, HWND hwnd, DWORD flags, LPVOID param))
{
    (void)hwnd;
    (void)param;
    if (flags & ~(0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x100u | 0x200u | 0x10000000u | 0x20000000u | 0x40000000u |
                  0x80000000u))
        return DISP_CHANGE_BADFLAGS;
    if (!is_our_device(dev))
        return DISP_CHANGE_BADPARAM;
    if (!dm)
        return DISP_CHANGE_SUCCESSFUL; /* back to the registry (= the current, only) mode */
    if (dm->dmSize < 188) /* up to dmDisplayFrequency */
        return DISP_CHANGE_BADPARAM;
    int w, h;
    screen_size(&w, &h);
    if ((dm->dmFields & DM_PELSWIDTH) && dm->dmPelsWidth != (DWORD)w)
        return DISP_CHANGE_BADMODE;
    if ((dm->dmFields & DM_PELSHEIGHT) && dm->dmPelsHeight != (DWORD)h)
        return DISP_CHANGE_BADMODE;
    if ((dm->dmFields & DM_BITSPERPEL) && dm->dmBitsPerPel != 32)
        return DISP_CHANGE_BADMODE;
    if ((dm->dmFields & DM_DISPLAYFREQUENCY) && dm->dmDisplayFrequency != 60 && dm->dmDisplayFrequency > 1)
        return DISP_CHANGE_BADMODE;
    return DISP_CHANGE_SUCCESSFUL;
}

typedef BOOL(AWCALL *MONITORENUMPROC)(HMONITOR, HDC, RECT *, LPARAM);

API(user32, BOOL, EnumDisplayMonitors, (HDC hdc, const RECT *clip, MONITORENUMPROC proc, LPARAM data))
{
    if (!proc) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    int w, h;
    screen_size(&w, &h);
    RECT r = {0, 0, w, h};
    if (clip) {
        r.left = r.left > clip->left ? r.left : clip->left;
        r.top = r.top > clip->top ? r.top : clip->top;
        r.right = r.right < clip->right ? r.right : clip->right;
        r.bottom = r.bottom < clip->bottom ? r.bottom : clip->bottom;
        if (r.left >= r.right || r.top >= r.bottom)
            return TRUE; /* the monitor does not intersect the clip: nothing to enumerate */
    }
    HMONITOR mon = __aw_user32_MonitorFromPoint((POINT){0, 0}, 1);
    proc(mon, hdc, &r, data);
    return TRUE;
}

/* ====================================================================== */
/* pointer confinement                                                     */
/* ====================================================================== */

static RECT g_clip;
static int g_clip_set;

/* The ClipCursor rectangle, for the pointer motion handling (an X grab confines the pointer to a
 * window only: a smaller rectangle is kept by warping the pointer back into it). */
int aw_clip_cursor_rect(RECT *r)
{
    if (!g_clip_set)
        return 0;
    *r = g_clip;
    return 1;
}

API(user32, BOOL, GetClipCursor, (RECT *r))
{
    if (!r) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    if (g_clip_set) {
        *r = g_clip;
    } else {
        int w, h;
        screen_size(&w, &h);
        *r = (RECT){0, 0, w, h};
    }
    return TRUE;
}

/* The visible top-level window whose client area contains `r` (the window SDL clips to). */
static aw_win *window_for_clip(const RECT *r)
{
    for (int i = 0; i < aw_win_limit; i++) {
        aw_win *w = aw_win_slot(i);
        if (!w || !w->used || w->parent || w->destroyed || !w->xwin || !w->visible || w->minimized)
            continue;
        int x, y;
        aw_screen_client_pos(w, &x, &y);
        int cw = w->client.right - w->client.left, ch = w->client.bottom - w->client.top;
        if (r->left >= x && r->top >= y && r->right <= x + cw && r->bottom <= y + ch)
            return w;
    }
    return NULL;
}

API(user32, BOOL, ClipCursor, (const RECT *r))
{
    aw_user_init();
    if (!r) {
        g_clip_set = 0;
        if (aw_display)
            plat_confine_pointer(1, 0);
        return TRUE;
    }
    if (r->left >= r->right || r->top >= r->bottom) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    g_clip = *r;
    g_clip_set = 1;
    if (aw_display) {
        aw_win *w = window_for_clip(r);
        /* the X pointer can be confined to a window, not to an arbitrary rectangle: the grab uses
         * the window holding the rectangle; with none, the rectangle is only recorded */
        if (w)
            plat_confine_pointer(w->xwin, 1);
        else
            plat_confine_pointer(0, 0);
    }
    return TRUE;
}

/* raw input lives in user32_rawinput.c */

/* ====================================================================== */
/* hooks, device notifications, thread input, misc                          */
/* ====================================================================== */

/* Windows hooks live in user32_hook.c */

typedef struct {
    uint32_t magic;
} aw_devnotify;
#define DEVNOTIFY_MAGIC 0x4e564544u

API(user32, HANDLE, RegisterDeviceNotificationW, (HANDLE recipient, void *filter, DWORD flags))
{
    (void)recipient;
    (void)filter;
    (void)flags;
    aw_devnotify *n = calloc(1, sizeof *n);
    if (!n)
        return NULL;
    n->magic = DEVNOTIFY_MAGIC; /* device arrival / removal is never reported */
    return n;
}

API(user32, BOOL, UnregisterDeviceNotification, (HANDLE h))
{
    aw_devnotify *n = h;
    if (!n || n->magic != DEVNOTIFY_MAGIC) {
        aw_set_last_error(E_INVALID_HANDLE);
        return FALSE;
    }
    n->magic = 0;
    free(n);
    return TRUE;
}

API(user32, BOOL, AttachThreadInput, (DWORD from, DWORD to, BOOL attach))
{
    (void)attach;
    /* One shared input state exists already (the X focus); attaching changes nothing. */
    if (from == to) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

API(user32, DWORD, GetClipboardSequenceNumber, (void)) { return aw_clip_seq; }

API(user32, HMENU, GetMenu, (HWND h))
{
    aw_win *w = aw_win_from_hwnd(h);
    if (!w) {
        aw_set_last_error(1400 /* ERROR_INVALID_WINDOW_HANDLE */);
        return NULL;
    }
    return w->parent ? NULL : w->menu;
}

#define LWA_COLORKEY 1
#define LWA_ALPHA 2

API(user32, BOOL, SetLayeredWindowAttributes, (HWND h, COLORREF key, BYTE alpha, DWORD flags))
{
    (void)key;
    aw_win *w = aw_win_from_hwnd(h);
    if (!w || !(w->exstyle & 0x80000 /* WS_EX_LAYERED */)) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    if (!(flags & LWA_ALPHA)) {
        /* a colour key would need per-pixel shaping, which the X core protocol cannot do */
        aw_set_last_error(E_NOT_SUPPORTED);
        return FALSE;
    }
    aw_win *top = aw_top_ancestor(w);
    if (top && top->xwin && aw_display)
        plat_window_set_opacity(top->xwin, alpha);
    return TRUE;
}

/* ====================================================================== */
/* icons and cursors                                                       */
/* ====================================================================== */

/* gdi_int.h: gdi_bitmap_surface(); a monochrome mask is stored as 0 / 0xFFFFFF pixels */
API(user32, HICON, CreateIconIndirect, (ICONINFO *ii))
{
    if (!ii) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    aw_surface *color = gdi_bitmap_surface(ii->hbmColor);
    aw_surface *mask = gdi_bitmap_surface(ii->hbmMask);
    if (!color && !mask) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    int w, h;
    if (color) {
        w = color->w;
        h = color->h;
    } else { /* monochrome icon: the mask holds AND mask (top) and XOR image (bottom) */
        w = mask->w;
        h = mask->h / 2;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    aw_icon *ic = aw_icon_alloc(w, h, !ii->fIcon);
    if (!ic)
        return NULL;
    int any_alpha = 0;
    if (color)
        for (int y = 0; y < h && !any_alpha; y++) {
            const uint32_t *row = surface_row(color, y);
            for (int x = 0; x < w; x++)
                if (row[x] >> 24) {
                    any_alpha = 1;
                    break;
                }
        }
    for (int y = 0; y < h; y++) {
        uint32_t *dst = ic->argb + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            uint32_t px;
            int opaque = 1;
            if (color) {
                uint32_t c = surface_row(color, y)[x];
                if (any_alpha) {
                    dst[x] = c;
                    continue;
                }
                px = c & 0x00FFFFFFu;
                if (mask && x < mask->w && y < mask->h)
                    opaque = (surface_row(mask, y)[x] & 0x00FFFFFFu) == 0; /* AND bit 0: image shows */
            } else {
                int andbit = (surface_row(mask, y)[x] & 0x00FFFFFFu) != 0;
                int xorbit = (surface_row(mask, y + h)[x] & 0x00FFFFFFu) != 0;
                px = xorbit ? 0x00FFFFFFu : 0;
                opaque = !(andbit && !xorbit); /* AND 1 / XOR 0: transparent; AND 1 / XOR 1: inverted (shown white) */
            }
            dst[x] = (opaque ? 0xFF000000u : 0) | px;
        }
    }
    ic->hotx = ii->fIcon ? w / 2 : (int)ii->xHotspot;
    ic->hoty = ii->fIcon ? h / 2 : (int)ii->yHotspot;
    return (HICON)ic;
}

API(user32, HICON, CreateIconFromResource, (BYTE *bits, DWORD size, BOOL icon, DWORD ver))
{
    (void)ver;
    if (!bits || size < 4 + 40) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    int hx = 0, hy = 0;
    if (!icon) { /* cursor resources start with the hot spot */
        hx = bits[0] | (bits[1] << 8);
        hy = bits[2] | (bits[3] << 8);
        bits += 4;
        size -= 4;
    }
    aw_icon *ic = aw_icon_from_dib(bits, size, !icon, 0, 0, 1);
    if (!ic) {
        aw_set_last_error(E_INVALID_PARAMETER); /* PNG-compressed entries are not decoded */
        return NULL;
    }
    if (!icon) {
        ic->hotx = hx;
        ic->hoty = hy;
    }
    return (HICON)ic;
}

#define IMAGE_BITMAP 0
#define IMAGE_ICON 1
#define IMAGE_CURSOR 2

static void scale_argb(const uint32_t *src, int sw, int sh, uint32_t *dst, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        int sy = (int)(((int64_t)y * 2 + 1) * sh / ((int64_t)dh * 2));
        for (int x = 0; x < dw; x++) {
            int sx = (int)(((int64_t)x * 2 + 1) * sw / ((int64_t)dw * 2));
            dst[(size_t)y * (size_t)dw + (size_t)x] = src[(size_t)sy * (size_t)sw + (size_t)sx];
        }
    }
}

API(user32, HANDLE, CopyImage, (HANDLE h, UINT type, int cx, int cy, UINT flags))
{
    if (type == IMAGE_ICON || type == IMAGE_CURSOR) {
        aw_icon *src = aw_icon_from_handle(h);
        if (!src) {
            aw_set_last_error(E_INVALID_HANDLE);
            return NULL;
        }
        int dw = cx > 0 ? cx : (src->w > 0 ? src->w : 32), dh = cy > 0 ? cy : (src->h > 0 ? src->h : 32);
        if (flags & LR_COPYRETURNORG && (src->w == dw && src->h == dh))
            return h;
        aw_icon *ic = aw_icon_alloc(src->argb ? dw : 0, src->argb ? dh : 0, src->is_cursor);
        if (!ic)
            return NULL;
        if (src->argb && ic->argb) {
            if (dw == src->w && dh == src->h)
                memcpy(ic->argb, src->argb, (size_t)dw * (size_t)dh * 4);
            else
                scale_argb(src->argb, src->w, src->h, ic->argb, dw, dh);
        }
        ic->hotx = src->w > 0 ? src->hotx * dw / src->w : src->hotx;
        ic->hoty = src->h > 0 ? src->hoty * dh / src->h : src->hoty;
        ic->idc = src->idc;
        if (flags & LR_COPYDELETEORG)
            aw_icon_free(src);
        return ic;
    }
    if (type == IMAGE_BITMAP) {
        aw_surface *src = gdi_bitmap_surface(h);
        if (!src) {
            aw_set_last_error(E_INVALID_HANDLE);
            return NULL;
        }
        int dw = cx > 0 ? cx : src->w, dh = cy > 0 ? cy : src->h;
        if (flags & LR_COPYRETURNORG && (src->w == dw && src->h == dh))
            return h;
        HBITMAP nb = __aw_gdi32_CreateCompatibleBitmap(NULL, dw, dh);
        aw_surface *d = gdi_bitmap_surface(nb);
        if (!d)
            return NULL;
        for (int y = 0; y < dh; y++) {
            int sy = (int)(((int64_t)y * 2 + 1) * src->h / ((int64_t)dh * 2));
            for (int x = 0; x < dw; x++) {
                int sx = (int)(((int64_t)x * 2 + 1) * src->w / ((int64_t)dw * 2));
                surface_row(d, y)[x] = surface_row(src, sy)[sx];
            }
        }
        if (flags & LR_COPYDELETEORG)
            __aw_gdi32_DeleteObject(h);
        return nb;
    }
    aw_set_last_error(E_INVALID_PARAMETER);
    return NULL;
}

/* ====================================================================== */
/* IMM32: no input method                                                  */
/* ====================================================================== */

API(imm32, HANDLE, ImmAssociateContext, (HWND hwnd, HANDLE himc))
{
    (void)hwnd;
    (void)himc;
    return NULL; /* the previous context: there never was one */
}

API(imm32, DWORD, ImmGetCandidateListW, (HANDLE himc, DWORD index, void *list, DWORD len))
{
    (void)himc;
    (void)index;
    (void)list;
    (void)len;
    return 0; /* no candidate list */
}

API(imm32, UINT, ImmGetIMEFileNameA, (HANDLE hkl, LPSTR buf, UINT len))
{
    (void)hkl;
    if (buf && len)
        buf[0] = 0;
    return 0; /* no IME file */
}

API(imm32, BOOL, ImmNotifyIME, (HANDLE himc, DWORD action, DWORD index, DWORD value))
{
    (void)himc;
    (void)action;
    (void)index;
    (void)value;
    return FALSE;
}

API(imm32, BOOL, ImmSetCandidateWindow, (HANDLE himc, void *form))
{
    (void)himc;
    (void)form;
    return FALSE;
}

API(imm32, BOOL, ImmSetCompositionStringW, (HANDLE himc, DWORD index, void *comp, DWORD clen, void *read, DWORD rlen))
{
    (void)himc;
    (void)index;
    (void)comp;
    (void)clen;
    (void)read;
    (void)rlen;
    return FALSE;
}

/* ====================================================================== */
/* SHELL32: drag and drop is accepted and never delivered                   */
/* ====================================================================== */

API(shell32, void, DragAcceptFiles, (HWND hwnd, BOOL accept))
{
    (void)hwnd;
    (void)accept;
}

API(shell32, UINT, DragQueryFileW, (HANDLE hdrop, UINT index, LPWSTR buf, UINT len))
{
    (void)hdrop;
    (void)index;
    if (buf && len)
        buf[0] = 0;
    return 0; /* no dropped files (WM_DROPFILES is never sent) */
}

API(shell32, void, DragFinish, (HANDLE hdrop)) { (void)hdrop; }
