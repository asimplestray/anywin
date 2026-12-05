/* Raw input probe (user32_rawinput.sh): RegisterRawInputDevices for the mouse (legacy messages kept)
 * and the keyboard (RIDEV_NOLEGACY), the device queries, WM_INPUT + GetRawInputData for the X input
 * the driver sends, and relative motion while ClipCursor holds the pointer in a tiny rectangle (the
 * way programs that read raw mouse motion keep the pointer still).
 *
 * Keys: 'C' clips the cursor to a 2x2 rectangle at (200,150) and starts summing the raw motion;
 * 'Q' prints the sum and the cursor position and quits. */
#include <windows.h>
#include <stdio.h>

static int fails, clipping, sum_dx, sum_dy, buffer_used;

#define CHECK(c, msg)                                                                                      \
    do {                                                                                                   \
        if (c)                                                                                             \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (err %lu)\n", msg, (unsigned long)GetLastError());                             \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

/* one raw record, already read */
static void on_raw(const RAWINPUT *ri, WPARAM wp)
{
    if (ri->header.dwType == RIM_TYPEMOUSE) {
        RAWMOUSE const *m = &ri->data.mouse;
        if (m->usButtonFlags)
            printf("raw mouse buttons=0x%x data=%d wparam=%d\n", m->usButtonFlags, (SHORT)m->usButtonData, (int)wp);
        if (clipping) {
            sum_dx += m->lLastX;
            sum_dy += m->lLastY;
        }
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD *k = &ri->data.keyboard;
        printf("raw key make=0x%x vk=0x%x flags=%u msg=0x%x\n", k->MakeCode, k->VKey, k->Flags, k->Message);
        if (k->VKey == 'V' && !(k->Flags & RI_KEY_BREAK)) {
            /* a buffer that fits no whole record is the Windows error, nothing is consumed;
             * wait for a record to be queued so the outcome does not depend on event timing */
            UINT need = 0;
            int tries = 100;
            while (GetRawInputBuffer(NULL, &need, sizeof(RAWINPUTHEADER)) == 0 && !need && tries--)
                Sleep(2);
            RAWINPUT tiny;
            UINT cap = sizeof(RAWINPUTHEADER);
            CHECK(need && GetRawInputBuffer(&tiny, &cap, sizeof(RAWINPUTHEADER)) == (UINT)-1 &&
                      GetLastError() == ERROR_INSUFFICIENT_BUFFER,
                  "GetRawInputBuffer rejects a tiny buffer");
        }
        if (k->VKey == 'C' && !(k->Flags & RI_KEY_BREAK)) {
            RECT r = {200, 150, 202, 152};
            CHECK(ClipCursor(&r), "ClipCursor tiny rectangle");
            clipping = 1;
            printf("clipped\n");
        }
        if (k->VKey == 'Q' && !(k->Flags & RI_KEY_BREAK)) {
            POINT pt;
            GetCursorPos(&pt);
            printf("clip sum %d %d cursor %ld %ld\n", sum_dx, sum_dy, pt.x, pt.y);
            ClipCursor(NULL);
            PostQuitMessage(0);
        }
    }
}

static void on_input(HRAWINPUT h, WPARAM wp)
{
    /* the needed size is the record's real size: header + keyboard or mouse data */
    UINT size = 0;
    if (GetRawInputData(h, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER)) != 0 || !size ||
        size > sizeof(RAWINPUT)) {
        printf("FAIL raw size %u\n", size);
        fails++;
        return;
    }
    RAWINPUT ri;
    UINT got = size;
    if (GetRawInputData(h, RID_INPUT, &ri, &got, sizeof(RAWINPUTHEADER)) != got ||
        got != sizeof(RAWINPUTHEADER) +
                   (ri.header.dwType == RIM_TYPEMOUSE ? sizeof(RAWMOUSE) : sizeof(RAWKEYBOARD))) {
        printf("FAIL raw read %u type %u\n", got, (unsigned)ri.header.dwType);
        fails++;
        return;
    }
    on_raw(&ri, wp);
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_INPUT:
        on_input((HRAWINPUT)lp, wp);
        return DefWindowProcW(h, m, wp, lp);
    case WM_LBUTTONDOWN:
        printf("legacy click %d %d\n", (short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_KEYDOWN:
    case WM_CHAR:
        printf("legacy key 0x%x\n", (unsigned)wp);
        return 0;
    case WM_TIMER:
        printf("timeout\n");
        PostQuitMessage(1);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev, (void)cmd, (void)show;
    setvbuf(stdout, NULL, _IONBF, 0);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = proc;
    wc.hInstance = hi;
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"RawInputProbe";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, L"RawInputProbe", L"Raw Input Probe", WS_POPUP | WS_VISIBLE, 0, 0, 400, 300, NULL,
                             NULL, hi, NULL);
    SetForegroundWindow(w);

    RAWINPUTDEVICE bad = {1, 2, RIDEV_INPUTSINK, NULL};
    CHECK(!RegisterRawInputDevices(&bad, 1, sizeof bad), "INPUTSINK without a window rejected");
    CHECK(!RegisterRawInputDevices(&bad, 1, 8), "wrong structure size rejected");
    RAWINPUTDEVICE rid[2] = {{1, 2, 0, w}, {1, 6, RIDEV_NOLEGACY, w}};
    CHECK(RegisterRawInputDevices(rid, 2, sizeof rid[0]), "RegisterRawInputDevices mouse + keyboard");
    UINT n = 0;
    CHECK(GetRegisteredRawInputDevices(NULL, &n, sizeof(RAWINPUTDEVICE)) == 0 && n == 2, "registered count");
    RAWINPUTDEVICE reg[2];
    n = 2;
    CHECK(GetRegisteredRawInputDevices(reg, &n, sizeof reg[0]) == 2 && reg[1].usUsage == 6 &&
              reg[1].dwFlags == RIDEV_NOLEGACY && reg[0].hwndTarget == w,
          "registered devices");
    n = 0;
    CHECK(GetRawInputDeviceList(NULL, &n, sizeof(RAWINPUTDEVICELIST)) == 0 && n == 2, "device count");
    RAWINPUTDEVICELIST list[2];
    CHECK(GetRawInputDeviceList(list, &n, sizeof list[0]) == 2 && list[0].dwType == RIM_TYPEMOUSE &&
              list[1].dwType == RIM_TYPEKEYBOARD,
          "device list");
    RID_DEVICE_INFO info;
    UINT isz = sizeof info;
    info.cbSize = sizeof info;
    CHECK(GetRawInputDeviceInfoA(list[0].hDevice, RIDI_DEVICEINFO, &info, &isz) == sizeof info &&
              info.dwType == RIM_TYPEMOUSE && info.mouse.dwNumberOfButtons >= 3,
          "mouse device info");
    UINT nsz = 0;
    CHECK(GetRawInputDeviceInfoW(list[1].hDevice, RIDI_DEVICENAME, NULL, &nsz) == 0 && nsz > 4,
          "keyboard device name length");
    UINT hsz = 64;
    RAWINPUT junk;
    CHECK(GetRawInputData((HRAWINPUT)(uintptr_t)0x1234, RID_INPUT, &junk, &hsz, sizeof(RAWINPUTHEADER)) == (UINT)-1,
          "unknown raw input handle rejected");
    printf("ready fails=%d\n", fails);

    SetTimer(w, 1, 8000, NULL);
    MSG msg;
    int rc = 1;
    for (;;) {
        /* drain every queued raw record through GetRawInputBuffer first, like a game would */
        UINT need = 0;
        if (GetRawInputBuffer(NULL, &need, sizeof(RAWINPUTHEADER)) == 0 && need) {
            static RAWINPUT buf[64];
            UINT cap = sizeof buf;
            UINT n = GetRawInputBuffer(buf, &cap, sizeof(RAWINPUTHEADER));
            if (n && n != (UINT)-1) {
                if (!buffer_used++)
                    printf("buffer drained %u\n", n);
                BYTE *p = (BYTE *)buf;
                for (UINT i = 0; i < n; i++) {
                    RAWINPUT *r = (RAWINPUT *)p;
                    if (r->header.dwSize < sizeof(RAWINPUTHEADER) ||
                        r->header.dwSize != sizeof(RAWINPUTHEADER) +
                                   (r->header.dwType == RIM_TYPEMOUSE ? sizeof(RAWMOUSE)
                                                                      : sizeof(RAWKEYBOARD))) {
                        printf("FAIL buffer record size %u type %u\n", (unsigned)r->header.dwSize, (unsigned)r->header.dwType);
                        fails++;
                        break;
                    }
                    on_raw(r, r->header.wParam);
                    p = (BYTE *)r + ((r->header.dwSize + 7) & ~7u); /* NEXTRAWINPUTBLOCK */
                }
            }
        }
        if (!GetMessageW(&msg, NULL, 0, 0))
            break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    rc = (int)msg.wParam;
    printf("exit rc=%d fails=%d\n", rc, fails);
    return rc || fails;
}
