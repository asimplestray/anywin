/* Display modes and the virtual display mode (runtime/stk_user.c, runtime/x11.c), run on a 1920x1080
 * X screen by tests/user32_display_modes.sh:
 *  - EnumDisplaySettings lists the standard modes that fit, ascending, the screen's own size last, and
 *    ends; ENUM_CURRENT_SETTINGS / ENUM_REGISTRY_SETTINGS are the screen's size;
 *  - ChangeDisplaySettings: CDS_TEST changes nothing, an unlisted size is DISP_CHANGE_BADMODE, a listed
 *    one is set: the metrics, the monitor, the work area and the current settings report it, and
 *    WM_DISPLAYCHANGE reaches the top-level windows;
 *  - a frameless window over the virtual screen: the script checks that its X window covers the X screen
 *    and that cursor positions are scaled both ways (SetCursorPos / GetCursorPos against the X pointer);
 *  - ChangeDisplaySettings(NULL) goes back to the screen's own mode.
 * Handshake with the script: the probe prints "ready1", the script checks and creates "step2", ... */
#include <windows.h>
#include <stdio.h>

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static LPARAM g_dispchange;
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DISPLAYCHANGE)
        g_dispchange = l;
    return DefWindowProcA(h, m, w, l);
}

static void pump(int ms)
{
    DWORD end = GetTickCount() + ms;
    MSG msg;
    do {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        Sleep(10);
    } while ((int)(end - GetTickCount()) > 0);
}

static void wait_step(const char *file)
{
    for (int i = 0; i < 300 && GetFileAttributesA(file) == INVALID_FILE_ATTRIBUTES; i++)
        pump(20);
}

int main(void)
{
    DEVMODEA dm = {.dmSize = sizeof dm};
    int n = 0, sorted = 1, has800 = 0, has1024 = 0, pw = 0, ph = 0, lw = 0, lh = 0;
    while (EnumDisplaySettingsA(NULL, n, &dm)) {
        if (dm.dmPelsWidth < (DWORD)pw || (dm.dmPelsWidth == (DWORD)pw && dm.dmPelsHeight <= (DWORD)ph))
            sorted = 0;
        pw = dm.dmPelsWidth, ph = dm.dmPelsHeight;
        has800 |= pw == 800 && ph == 600;
        has1024 |= pw == 1024 && ph == 768;
        if (dm.dmBitsPerPel != 32)
            sorted = 0;
        lw = pw, lh = ph;
        n++;
        if (n > 100)
            break;
    }
    check(n >= 3 && n < 100, "EnumDisplaySettings lists several modes and ends");
    check(sorted, "the modes are ascending, 32 bpp");
    check(has800 && has1024, "800x600 and 1024x768 are listed");
    check(lw == 1920 && lh == 1080, "the last mode is the screen's own size");
    check(EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmPelsWidth == 1920 && dm.dmPelsHeight == 1080,
          "ENUM_CURRENT_SETTINGS is the screen's size");

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "anywin_modes";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);

    DEVMODEA want = {.dmSize = sizeof want};
    want.dmPelsWidth = 800;
    want.dmPelsHeight = 600;
    want.dmBitsPerPel = 32;
    want.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    check(ChangeDisplaySettingsA(&want, CDS_TEST) == DISP_CHANGE_SUCCESSFUL && GetSystemMetrics(SM_CXSCREEN) == 1920,
          "CDS_TEST accepts 800x600 and changes nothing");
    DEVMODEA bad = want;
    bad.dmPelsWidth = 1000;
    bad.dmPelsHeight = 700;
    check(ChangeDisplaySettingsA(&bad, CDS_FULLSCREEN) == DISP_CHANGE_BADMODE, "an unlisted size is DISP_CHANGE_BADMODE");

    HWND hwnd = CreateWindowExA(0, "anywin_modes", "anywin modes probe", WS_POPUP, 0, 0, 800, 600, NULL, NULL,
                                wc.hInstance, NULL);
    check(ChangeDisplaySettingsA(&want, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL, "ChangeDisplaySettings(800x600)");
    check(GetSystemMetrics(SM_CXSCREEN) == 800 && GetSystemMetrics(SM_CYSCREEN) == 600, "the metrics report 800x600");
    check(EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmPelsWidth == 800 && dm.dmPelsHeight == 600,
          "ENUM_CURRENT_SETTINGS reports 800x600");
    check(EnumDisplaySettingsA(NULL, ENUM_REGISTRY_SETTINGS, &dm) && dm.dmPelsWidth == 1920,
          "ENUM_REGISTRY_SETTINGS stays the screen's size");
    MONITORINFO mi = {.cbSize = sizeof mi};
    GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    check(mi.rcMonitor.right == 800 && mi.rcMonitor.bottom == 600, "the monitor is 800x600");
    RECT wa;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    check(wa.right == 800 && wa.bottom == 600, "the work area is 800x600");

    ShowWindow(hwnd, SW_SHOW);
    pump(300);
    check(g_dispchange == MAKELPARAM(800, 600), "WM_DISPLAYCHANGE reports 800x600");
    RECT cr;
    GetClientRect(hwnd, &cr);
    check(cr.right == 800 && cr.bottom == 600, "the window keeps its 800x600 client area");
    SetCursorPos(400, 300);
    pump(100);
    POINT pt;
    GetCursorPos(&pt);
    check(pt.x == 400 && pt.y == 300, "GetCursorPos after SetCursorPos(400, 300)");
    printf("ready1\n");
    fflush(stdout);
    wait_step("step2"); /* the script checked the X window and moved the X pointer to (240, 0) */
    GetCursorPos(&pt);
    check(pt.x == 0 && pt.y == 0, "the X pointer at the image's top-left corner is (0, 0)");
    pump(100);

    check(ChangeDisplaySettingsA(NULL, 0) == DISP_CHANGE_SUCCESSFUL && GetSystemMetrics(SM_CXSCREEN) == 1920,
          "ChangeDisplaySettings(NULL) returns to 1920x1080");
    pump(300);
    check(g_dispchange == MAKELPARAM(1920, 1080), "WM_DISPLAYCHANGE reports 1920x1080");
    printf("ready3\n");
    fflush(stdout);
    wait_step("step4"); /* the script checked that the X window is 800x600 again */
    DestroyWindow(hwnd);
    printf("done fails=%d\n", fails);
    return fails != 0;
}
