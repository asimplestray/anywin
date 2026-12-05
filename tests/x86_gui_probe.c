/* 32-bit (x86) GUI probe: window classes, child controls, messages, timers, GDI painting and
 * read-back, stdcall window/timer/enum callbacks. Closes itself; prints "ok/FAIL <name>" and
 * "done fails=N"; exit code = number of fails. Built with i686-w64-mingw32-gcc -mwindows. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        if (cond)                                                                                  \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            printf("FAIL %s (line %d)\n", name, __LINE__);                                         \
            fails++;                                                                               \
        }                                                                                          \
        fflush(stdout);                                                                            \
    } while (0)

#define WM_APP_PING (WM_APP + 1)
#define ID_EDIT 101
#define ID_BUTTON 102

static HWND main_wnd, edit_wnd, button_wnd;
static int created, painted, pings, timer_ticks, button_clicks, sizes;
static LPARAM ping_lparam;

static void CALLBACK timer_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD time)
{
    timer_ticks++;
    if (timer_ticks == 3) {
        KillTimer(hwnd, id);
        PostMessageA(hwnd, WM_APP_PING, 7, 0x12345678);
    }
}

static int child_count;
static BOOL CALLBACK enum_child(HWND h, LPARAM lp)
{
    child_count++;
    return lp == 0xabcd;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTA *cs = (CREATESTRUCTA *)lp;
        created = cs && cs->lpCreateParams == (LPVOID)0x5150 && !strcmp(cs->lpszName, "x86 probe");
        return 0;
    }
    case WM_SIZE:
        sizes++;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        HBRUSH red = CreateSolidBrush(RGB(255, 0, 0));
        RECT r = {10, 10, 60, 60};
        FillRect(dc, &r, red);
        DeleteObject(red);
        TextOutA(dc, 70, 10, "x86", 3);
        EndPaint(hwnd, &ps);
        painted++;
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_BUTTON && HIWORD(wp) == BN_CLICKED)
            button_clicks++;
        return 0;
    case WM_APP_PING:
        pings++;
        ping_lparam = lp;
        if (wp == 7)
            DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(42);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    printf("x86 gui probe\n");
    WNDCLASSEXA wc = {sizeof wc};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = "X86ProbeClass";
    wc.cbWndExtra = sizeof(LONG_PTR);
    ATOM atom = RegisterClassExA(&wc);
    CHECK("registerclass", atom != 0);

    main_wnd = CreateWindowExA(0, "X86ProbeClass", "x86 probe", WS_OVERLAPPEDWINDOW, 50, 50, 320, 240, NULL, NULL,
                               inst, (LPVOID)0x5150);
    CHECK("createwindow", main_wnd != NULL && created);
    SetWindowLongPtrA(main_wnd, 0, (LONG_PTR)0x7777);
    CHECK("windowlong", GetWindowLongPtrA(main_wnd, 0) == 0x7777 &&
                            (WNDPROC)GetWindowLongPtrA(main_wnd, GWLP_WNDPROC) == wnd_proc);

    edit_wnd = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 10, 80, 200, 24,
                               main_wnd, (HMENU)ID_EDIT, inst, NULL);
    button_wnd = CreateWindowExA(0, "BUTTON", "Push", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 10, 120, 80, 28, main_wnd,
                                 (HMENU)ID_BUTTON, inst, NULL);
    CHECK("controls", edit_wnd && button_wnd && GetDlgItem(main_wnd, ID_EDIT) == edit_wnd);

    SetWindowTextA(edit_wnd, "typed text");
    char txt[64] = {0};
    GetWindowTextA(edit_wnd, txt, sizeof txt);
    CHECK("edit_text", !strcmp(txt, "typed text") && GetWindowTextLengthA(edit_wnd) == 10);
    SendMessageA(button_wnd, BM_CLICK, 0, 0);
    CHECK("button_click", button_clicks == 1);

    EnumChildWindows(main_wnd, enum_child, 0xabcd);
    CHECK("enumchildwindows", child_count == 2);

    ShowWindow(main_wnd, SW_SHOW);
    UpdateWindow(main_wnd);
    CHECK("paint", painted >= 1 && sizes >= 1);

    RECT cr;
    GetClientRect(main_wnd, &cr);
    POINT pt = {0, 0};
    ClientToScreen(main_wnd, &pt);
    CHECK("geometry", cr.right > 100 && cr.bottom > 100 && pt.x >= 50 && pt.y >= 50);

    /* GDI read-back through a memory DC */
    HDC wdc = GetDC(main_wnd);
    HDC mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, 32, 32);
    HGDIOBJ old = SelectObject(mdc, bmp);
    HBRUSH blue = CreateSolidBrush(RGB(0, 0, 255));
    RECT br = {0, 0, 32, 32};
    FillRect(mdc, &br, blue);
    SetPixel(mdc, 5, 5, RGB(0, 255, 0));
    COLORREF c1 = GetPixel(mdc, 1, 1), c2 = GetPixel(mdc, 5, 5);
    CHECK("gdi_pixels", c1 == RGB(0, 0, 255) && c2 == RGB(0, 255, 0));
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = 32;
    bi.bmiHeader.biHeight = -32;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    DWORD bits[32 * 32];
    SelectObject(mdc, old);
    int lines = GetDIBits(mdc, bmp, 0, 32, bits, &bi, DIB_RGB_COLORS);
    CHECK("getdibits", lines == 32 && (bits[0] & 0xffffff) == 0x0000ff && (bits[5 * 32 + 5] & 0xffffff) == 0x00ff00);
    DeleteObject(blue);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(main_wnd, wdc);

    /* timer callback, posted message, destroy, quit */
    SetTimer(main_wnd, 1, 30, timer_proc);
    MSG msg;
    DWORD t0 = GetTickCount();
    int quit_code = -1;
    while (GetTickCount() - t0 < 10000) {
        BOOL r = GetMessageA(&msg, NULL, 0, 0);
        if (r == 0) {
            quit_code = (int)msg.wParam;
            break;
        }
        if (r < 0)
            break;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    CHECK("timer_proc", timer_ticks == 3);
    CHECK("posted_message", pings == 1 && ping_lparam == 0x12345678);
    CHECK("quit", quit_code == 42 && !IsWindow(main_wnd));

    printf("done fails=%d\n", fails);
    fflush(stdout);
    return fails;
}
