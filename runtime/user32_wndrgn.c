/* anywin user32: window regions. SetWindowRgn hands a region to the system (the window owns it
 * from then on and deletes it when it is replaced or the window is destroyed); GetWindowRgn copies
 * it into a caller's region and GetWindowRgnBox returns its bounding box, both in coordinates
 * relative to the window's top-left corner, with the GDI region type as the result (ERROR when the
 * window has no region). The region is kept for these queries only: the X window is not shaped
 * (the platform layer does not speak the Shape extension), so the window still shows and receives
 * input over its whole rectangle. */
#include "user32_int.h"

#define ERR_INVALID_WINDOW_HANDLE 1400
#define RGN_ERROR 0
#define RGN_COPY_ 5

extern int WINAPI __aw_gdi32_CombineRgn(HRGN dst, HRGN a, HRGN b, int mode);
extern int WINAPI __aw_gdi32_GetRgnBox(HRGN rgn, RECT *rc);
extern BOOL WINAPI __aw_gdi32_DeleteObject(HGDIOBJ o);

API(user32, int, SetWindowRgn, (HWND h, HRGN rgn, BOOL redraw))
{
    aw_win *w = aw_win_from_hwnd(h);
    if (!w || w->is_desktop) {
        aw_set_last_error(ERR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    if (rgn) {
        RECT box;
        if (__aw_gdi32_GetRgnBox(rgn, &box) == RGN_ERROR) /* not a region */
            return 0;
    }
    HRGN old = w->wnd_rgn;
    w->wnd_rgn = rgn;
    if (old && old != rgn)
        __aw_gdi32_DeleteObject(old);
    if (redraw)
        aw_invalidate(w, NULL, 1);
    return 1;
}

API(user32, int, GetWindowRgn, (HWND h, HRGN rgn))
{
    aw_win *w = aw_win_from_hwnd(h);
    if (!w) {
        aw_set_last_error(ERR_INVALID_WINDOW_HANDLE);
        return RGN_ERROR;
    }
    if (!w->wnd_rgn || !rgn)
        return RGN_ERROR;
    return __aw_gdi32_CombineRgn(rgn, w->wnd_rgn, NULL, RGN_COPY_);
}

API(user32, int, GetWindowRgnBox, (HWND h, RECT *rc))
{
    aw_win *w = aw_win_from_hwnd(h);
    if (!w) {
        aw_set_last_error(ERR_INVALID_WINDOW_HANDLE);
        return RGN_ERROR;
    }
    if (!w->wnd_rgn || !rc)
        return RGN_ERROR;
    return __aw_gdi32_GetRgnBox(w->wnd_rgn, rc);
}

/* aw_win_free: the window's region goes with it */
void aw_wndrgn_free(aw_win *w)
{
    if (w->wnd_rgn) {
        __aw_gdi32_DeleteObject(w->wnd_rgn);
        w->wnd_rgn = NULL;
    }
}
