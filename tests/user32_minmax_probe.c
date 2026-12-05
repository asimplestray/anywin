/* WM_GETMINMAXINFO: CreateWindow, SetWindowPos / MoveWindow (through DefWindowProc's
 * WM_WINDOWPOSCHANGING) and sizes set from outside (the window manager, here xdotool) keep a
 * window within ptMinTrackSize / ptMaxTrackSize; which windows are limited (overlapped or
 * WS_THICKFRAME); the defaults the message carries; WM_NCCALCSIZE during creation (wParam FALSE)
 * and during SetWindowPos (NCCALCSIZE_PARAMS with lppos). Built for x86 and x64
 * (tests/user32_minmax.sh). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static int n_minmax, create_cx, calc_create_seen, calc_create_wp = -1, calc_pos_ok, own_poschanging;
static MINMAXINFO first_defaults;
static LRESULT CALLBACK limited(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l;
        if (!n_minmax++)
            first_defaults = *mm;
        mm->ptMinTrackSize.x = 100;
        mm->ptMinTrackSize.y = 50;
        mm->ptMaxTrackSize.x = 500;
        mm->ptMaxTrackSize.y = 400;
        return 0;
    }
    case WM_NCCREATE:
        create_cx = ((CREATESTRUCTA *)l)->cx;
        break;
    case WM_NCCALCSIZE:
        if (!calc_create_seen) {
            calc_create_seen = 1;
            calc_create_wp = (int)w;
        } else if (w) {
            NCCALCSIZE_PARAMS *p = (NCCALCSIZE_PARAMS *)l;
            if (p->lppos && p->lppos->hwnd == h && p->rgrc[0].right - p->rgrc[0].left == p->lppos->cx)
                calc_pos_ok++;
        }
        break;
    case WM_WINDOWPOSCHANGING:
        if (own_poschanging)
            return 0; /* handled without DefWindowProc: no limits applied */
        break;
    }
    return DefWindowProcA(h, m, w, l);
}

static MINMAXINFO plain_defaults;
static int plain_seen;
static LRESULT CALLBACK plain(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_GETMINMAXINFO && !plain_seen++)
        plain_defaults = *(MINMAXINFO *)l;
    return DefWindowProcA(h, m, w, l);
}

static void size_of(HWND h, int *cx, int *cy)
{
    RECT r;
    GetWindowRect(h, &r);
    *cx = r.right - r.left;
    *cy = r.bottom - r.top;
}

static void pump(DWORD ms)
{
    DWORD t0 = GetTickCount();
    MSG m;
    do {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&m);
        Sleep(10);
    } while (GetTickCount() - t0 < ms);
}

int main(void)
{
    HINSTANCE hi = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = limited;
    wc.hInstance = hi;
    wc.lpszClassName = "MinMaxLimited";
    RegisterClassA(&wc);
    wc.lpfnWndProc = plain;
    wc.lpszClassName = "MinMaxPlain";
    RegisterClassA(&wc);
    int cx, cy;

    HWND h = CreateWindowA("MinMaxLimited", "minmax-probe-window", WS_OVERLAPPEDWINDOW, 30, 40, 600, 600, NULL, NULL, hi, NULL);
    CHK(h && n_minmax >= 1, "WM_GETMINMAXINFO during CreateWindow (%d)", n_minmax);
    size_of(h, &cx, &cy);
    CHK(cx == 500 && cy == 400, "created within the max track size: %dx%d", cx, cy);
    CHK(create_cx == 600, "CREATESTRUCT keeps the requested size (%d)", create_cx);
    CHK(calc_create_seen && calc_create_wp == 0, "WM_NCCALCSIZE during creation has wParam FALSE (%d)", calc_create_wp);
    RECT cr;
    GetClientRect(h, &cr);
    CHK(cr.right > 0 && cr.bottom > 0 && cr.right <= 500 && cr.bottom <= 400, "client rect %ldx%ld", cr.right, cr.bottom);
    CHK(first_defaults.ptMinTrackSize.x == GetSystemMetrics(SM_CXMINTRACK) && first_defaults.ptMinTrackSize.y == GetSystemMetrics(SM_CYMINTRACK),
        "default min track = SM_C[XY]MINTRACK (%ld,%ld)", first_defaults.ptMinTrackSize.x, first_defaults.ptMinTrackSize.y);
    CHK(first_defaults.ptMaxTrackSize.x >= GetSystemMetrics(SM_CXSCREEN) && first_defaults.ptMaxSize.x > 0, "default max track covers the screen (%ld)", first_defaults.ptMaxTrackSize.x);

    SetWindowPos(h, NULL, 0, 0, 700, 650, SWP_NOZORDER | SWP_NOMOVE);
    size_of(h, &cx, &cy);
    CHK(cx == 500 && cy == 400, "SetWindowPos clamped to max: %dx%d", cx, cy);
    MoveWindow(h, 30, 40, 10, 10, TRUE);
    size_of(h, &cx, &cy);
    CHK(cx == 100 && cy == 50, "MoveWindow clamped to min: %dx%d", cx, cy);
    CHK(calc_pos_ok >= 1, "WM_NCCALCSIZE NCCALCSIZE_PARAMS.lppos (%d)", calc_pos_ok);
    SetWindowPos(h, NULL, 0, 0, 300, 200, SWP_NOZORDER | SWP_NOMOVE);
    size_of(h, &cx, &cy);
    CHK(cx == 300 && cy == 200, "size within limits unchanged: %dx%d", cx, cy);
    own_poschanging = 1;
    SetWindowPos(h, NULL, 0, 0, 800, 700, SWP_NOZORDER | SWP_NOMOVE);
    size_of(h, &cx, &cy);
    CHK(cx == 800 && cy == 700, "WM_WINDOWPOSCHANGING handled by the window: no clamp (%dx%d)", cx, cy);
    own_poschanging = 0;
    SetWindowPos(h, NULL, 0, 0, 300, 200, SWP_NOZORDER | SWP_NOMOVE);

    /* a size set from outside (the window manager) */
    ShowWindow(h, SW_SHOW);
    pump(200);
    if (system("xdotool search --name minmax-probe-window windowsize 900 800 >/dev/null 2>&1") == 0) {
        pump(800);
        size_of(h, &cx, &cy);
        CHK(cx == 500 && cy == 400, "external resize kept within the max track size: %dx%d", cx, cy);
        system("xdotool search --name minmax-probe-window windowsize 20 20 >/dev/null 2>&1");
        pump(800);
        size_of(h, &cx, &cy);
        CHK(cx == 100 && cy == 50, "external resize kept within the min track size: %dx%d", cx, cy);
    } else {
        printf("skip external resize (no xdotool)\n");
    }
    DestroyWindow(h);

    /* which windows are limited */
    wc.lpfnWndProc = limited;
    n_minmax = 0;
    HWND pop = CreateWindowA("MinMaxLimited", "popup", WS_POPUP, 0, 0, 600, 600, NULL, NULL, hi, NULL);
    size_of(pop, &cx, &cy);
    CHK(cx == 600 && cy == 600 && n_minmax == 0, "WS_POPUP without WS_THICKFRAME is not limited (%dx%d, %d)", cx, cy, n_minmax);
    SetWindowPos(pop, NULL, 0, 0, 700, 700, SWP_NOZORDER | SWP_NOMOVE);
    size_of(pop, &cx, &cy);
    CHK(cx == 700, "popup SetWindowPos not limited (%d)", cx);
    HWND tpop = CreateWindowA("MinMaxLimited", "thick popup", WS_POPUP | WS_THICKFRAME, 0, 0, 600, 600, NULL, NULL, hi, NULL);
    size_of(tpop, &cx, &cy);
    CHK(cx == 500 && cy == 400, "WS_POPUP | WS_THICKFRAME is limited (%dx%d)", cx, cy);
    HWND child = CreateWindowA("MinMaxLimited", "child", WS_CHILD | WS_THICKFRAME, 0, 0, 20, 20, pop, NULL, hi, NULL);
    size_of(child, &cx, &cy);
    CHK(cx == 100 && cy == 50, "WS_CHILD | WS_THICKFRAME is limited (%dx%d)", cx, cy);
    HWND child2 = CreateWindowA("MinMaxLimited", "child2", WS_CHILD, 0, 0, 20, 20, pop, NULL, hi, NULL);
    size_of(child2, &cx, &cy);
    CHK(cx == 20 && cy == 20, "plain child is not limited (%dx%d)", cx, cy);
    DestroyWindow(pop);
    DestroyWindow(tpop);

    /* defaults without a handler: a captioned window has at least SM_CXMINTRACK x SM_CYMINTRACK */
    HWND p = CreateWindowA("MinMaxPlain", "plain", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, NULL, NULL, hi, NULL);
    size_of(p, &cx, &cy);
    CHK(plain_seen && cx == GetSystemMetrics(SM_CXMINTRACK) && cy == GetSystemMetrics(SM_CYMINTRACK), "default minimum %dx%d", cx, cy);
    CHK(plain_defaults.ptMaxTrackSize.x >= plain_defaults.ptMinTrackSize.x, "max track >= min track");
    DestroyWindow(p);
    printf("user32_minmax: %d failures\n", fails);
    return fails != 0;
}
