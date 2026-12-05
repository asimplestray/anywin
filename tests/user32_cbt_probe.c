/* WH_CBT and low-level hooks: HCBT_CREATEWND (CBT_CREATEWND with CREATESTRUCTA for an A hook and
 * CREATESTRUCTW for a W hook, changed sizes honoured, veto), HCBT_DESTROYWND, HCBT_ACTIVATE
 * (CBTACTIVATESTRUCT), HCBT_MINMAX, HCBT_SETFOCUS and HCBT_SYSCOMMAND with their vetoes;
 * WH_KEYBOARD_LL / WH_MOUSE_LL installed with the exe's or a NULL hInstance and called for SendInput
 * input (LLKHF_INJECTED / LLMHF_INJECTED, dwExtraInfo is pointer-sized), a nonzero result
 * swallowing the input. Built for x86 and x64 (tests/user32_cbt.sh). Wine ignores a size changed in
 * the CREATESTRUCT by the HCBT_CREATEWND hook; Windows documents that the hook may set it. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static HHOOK ha, hw;
static int n_create_a, n_create_w, create_fields_ok, create_hwnd_ok, wide_ok, veto_name_seen;
static int n_destroy, veto_destroy, n_activate, veto_activate, n_minmax, veto_minmax, n_focus, veto_focus, n_syscmd, veto_syscmd;
static HWND act_wp, act_prev, focus_new, focus_old, minmax_hwnd, destroy_hwnd;
static LPARAM minmax_cmd;
static WPARAM syscmd;

static LRESULT CALLBACK cbt_a(int code, WPARAM w, LPARAM l)
{
    switch (code) {
    case HCBT_CREATEWND: {
        CBT_CREATEWNDA *c = (CBT_CREATEWNDA *)l;
        const char *name = c->lpcs->lpszName;
        if (name && !strcmp(name, "cbt-target")) {
            n_create_a++;
            create_fields_ok = c->lpcs->cx == 120 && c->lpcs->cy == 80 && c->lpcs->lpCreateParams == (void *)0x4242 &&
                               c->lpcs->lpszClass && (ULONG_PTR)c->lpcs->lpszClass > 0xffff && !strcmp(c->lpcs->lpszClass, "CbtProbe");
            create_hwnd_ok = IsWindow((HWND)w);
            c->lpcs->cx = 150; /* the hook may change the size the window is created with */
        }
        if (name && !strcmp(name, "cbt-veto")) {
            veto_name_seen++;
            return 1;
        }
        break;
    }
    case HCBT_DESTROYWND:
        n_destroy++;
        destroy_hwnd = (HWND)w;
        if (veto_destroy)
            return 1;
        break;
    case HCBT_ACTIVATE: {
        CBTACTIVATESTRUCT *ca = (CBTACTIVATESTRUCT *)l;
        n_activate++;
        act_wp = (HWND)w;
        act_prev = ca->hWndActive;
        if (veto_activate)
            return 1;
        break;
    }
    case HCBT_MINMAX:
        n_minmax++;
        minmax_hwnd = (HWND)w;
        minmax_cmd = l;
        if (veto_minmax)
            return 1;
        break;
    case HCBT_SETFOCUS:
        n_focus++;
        focus_new = (HWND)w;
        focus_old = (HWND)l;
        if (veto_focus)
            return 1;
        break;
    case HCBT_SYSCOMMAND:
        n_syscmd++;
        syscmd = w;
        if (veto_syscmd)
            return 1;
        break;
    }
    return CallNextHookEx(ha, code, w, l);
}

static LRESULT CALLBACK cbt_w(int code, WPARAM w, LPARAM l)
{
    if (code == HCBT_CREATEWND) {
        CBT_CREATEWNDW *c = (CBT_CREATEWNDW *)l;
        if (c->lpcs->lpszName && !wcscmp(c->lpcs->lpszName, L"cbt-target")) {
            n_create_w++;
            wide_ok = c->lpcs->lpszClass && (ULONG_PTR)c->lpcs->lpszClass > 0xffff && !wcscmp(c->lpcs->lpszClass, L"CbtProbe");
        }
    }
    return CallNextHookEx(hw, code, w, l);
}

static int n_nccreate_veto;
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_NCCREATE && ((CREATESTRUCTA *)l)->lpszName && !strcmp(((CREATESTRUCTA *)l)->lpszName, "cbt-veto"))
        n_nccreate_veto++;
    return DefWindowProcA(h, m, w, l);
}

static HHOOK hk, hm;
static int n_key, key_injected, key_extra_ok, swallow_key, n_mouse, mouse_injected, mouse_extra_ok, n_keydown_msg;
static WPARAM key_msg;
static ULONG_PTR want_extra;
static LRESULT CALLBACK ll_key(int code, WPARAM w, LPARAM l)
{
    KBDLLHOOKSTRUCT *k = (KBDLLHOOKSTRUCT *)l;
    if (code == HC_ACTION && k->vkCode == VK_F7) {
        n_key++;
        key_msg = w;
        key_injected = (k->flags & LLKHF_INJECTED) != 0;
        key_extra_ok = k->dwExtraInfo == want_extra;
        if (swallow_key)
            return 1;
    }
    return CallNextHookEx(hk, code, w, l);
}

static LRESULT CALLBACK ll_mouse(int code, WPARAM w, LPARAM l)
{
    MSLLHOOKSTRUCT *m = (MSLLHOOKSTRUCT *)l;
    if (code == HC_ACTION && w == WM_LBUTTONDOWN) {
        n_mouse++;
        mouse_injected = (m->flags & LLMHF_INJECTED) != 0;
        mouse_extra_ok = m->dwExtraInfo == want_extra;
    }
    return CallNextHookEx(hm, code, w, l);
}

static LRESULT CALLBACK keyproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_F7)
        n_keydown_msg++;
    return DefWindowProcA(h, m, w, l);
}

static void pump(void)
{
    MSG m;
    for (int i = 0; i < 20; i++) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        Sleep(10);
    }
}

static void send_f7(void)
{
    INPUT in[2];
    memset(in, 0, sizeof in);
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = VK_F7;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    in[0].ki.dwExtraInfo = in[1].ki.dwExtraInfo = want_extra;
    SendInput(2, in, sizeof(INPUT));
}

int main(void)
{
    HINSTANCE hi = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.lpszClassName = "CbtProbe";
    RegisterClassA(&wc);
    DWORD tid = GetCurrentThreadId();
    ha = SetWindowsHookExA(WH_CBT, cbt_a, NULL, tid);
    hw = SetWindowsHookExW(WH_CBT, cbt_w, NULL, tid);
    CHK(ha && hw, "WH_CBT hooks (A and W)");

    HWND h = CreateWindowExA(0, "CbtProbe", "cbt-target", WS_OVERLAPPEDWINDOW, 10, 10, 120, 80, NULL, NULL, hi, (void *)0x4242);
    CHK(h && n_create_a == 1 && n_create_w == 1, "HCBT_CREATEWND for both hooks (%d %d)", n_create_a, n_create_w);
    CHK(create_fields_ok && create_hwnd_ok, "CBT_CREATEWNDA: CREATESTRUCTA fields, valid hwnd");
    CHK(wide_ok, "CBT_CREATEWNDW: the W hook gets CREATESTRUCTW");
    RECT r;
    GetWindowRect(h, &r);
    CHK(r.right - r.left == 150, "size changed by the hook honoured (%ld)", r.right - r.left);
    HWND v = CreateWindowExA(0, "CbtProbe", "cbt-veto", WS_OVERLAPPEDWINDOW, 0, 0, 50, 50, NULL, NULL, hi, NULL);
    CHK(!v && veto_name_seen == 1 && n_nccreate_veto == 0, "HCBT_CREATEWND veto: no window, no WM_NCCREATE");

    HWND child = CreateWindowExA(0, "CbtProbe", "child", WS_CHILD | WS_VISIBLE, 0, 0, 20, 20, h, NULL, hi, NULL);
    HWND h2 = CreateWindowExA(0, "CbtProbe", "second", WS_OVERLAPPEDWINDOW, 300, 10, 150, 100, NULL, NULL, hi, NULL);
    veto_activate = 1;
    ShowWindow(h, SW_SHOW);
    CHK(n_activate >= 1 && act_wp == h, "HCBT_ACTIVATE wParam is the window (%d)", n_activate);
    CHK(GetActiveWindow() != h, "activation vetoed");
    veto_activate = 0;
    SetActiveWindow(h);
    CHK(GetActiveWindow() == h, "activation allowed");
    n_activate = 0;
    ShowWindow(h2, SW_SHOW);
    SetActiveWindow(h2);
    CHK(n_activate >= 1 && act_wp == h2 && act_prev == h, "CBTACTIVATESTRUCT.hWndActive is the previous window");
    SetActiveWindow(h);

    veto_focus = 1;
    n_focus = 0;
    HWND before = GetFocus();
    SetFocus(child);
    CHK(n_focus == 1 && focus_new == child && focus_old == before, "HCBT_SETFOCUS new/old");
    CHK(GetFocus() == before, "focus change vetoed");
    veto_focus = 0;
    SetFocus(child);
    CHK(GetFocus() == child, "focus change allowed");

    veto_minmax = 1;
    ShowWindow(h, SW_MINIMIZE);
    CHK(n_minmax == 1 && minmax_hwnd == h && minmax_cmd == SW_MINIMIZE, "HCBT_MINMAX SW_MINIMIZE (%d, %ld)", n_minmax, (long)minmax_cmd);
    CHK(!IsIconic(h) && IsWindowVisible(h), "minimize vetoed");
    veto_minmax = 0;
    ShowWindow(h, SW_MINIMIZE);
    CHK(IsIconic(h), "minimize allowed");
    n_minmax = 0;
    ShowWindow(h, SW_RESTORE);
    CHK(n_minmax == 1 && minmax_cmd == SW_RESTORE && !IsIconic(h), "HCBT_MINMAX SW_RESTORE");

    veto_syscmd = 1;
    SendMessageA(h, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    CHK(n_syscmd == 1 && syscmd == SC_MINIMIZE && !IsIconic(h), "HCBT_SYSCOMMAND vetoes SC_MINIMIZE");
    veto_syscmd = 0;

    veto_destroy = 1;
    CHK(!DestroyWindow(h2) && IsWindow(h2) && n_destroy == 1 && destroy_hwnd == h2, "HCBT_DESTROYWND veto");
    veto_destroy = 0;
    CHK(DestroyWindow(h2) && !IsWindow(h2), "destroy allowed");
    UnhookWindowsHookEx(ha);
    UnhookWindowsHookEx(hw);
    DestroyWindow(h);

    /* low-level hooks */
    wc.lpfnWndProc = keyproc;
    wc.lpszClassName = "LLProbe";
    RegisterClassA(&wc);
    HWND kw = CreateWindowExA(0, "LLProbe", "ll", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 200, 150, NULL, NULL, hi, NULL);
    SetActiveWindow(kw);
    SetFocus(kw);
    SetLastError(0xdead);
    hk = SetWindowsHookExA(WH_KEYBOARD_LL, ll_key, hi, 0);
    CHK(hk != NULL, "WH_KEYBOARD_LL with the exe's hInstance (err %lu)", GetLastError());
    hm = SetWindowsHookExW(WH_MOUSE_LL, ll_mouse, NULL, 0);
    CHK(hm != NULL, "WH_MOUSE_LL with a NULL hInstance");
#ifdef _WIN64
    want_extra = (ULONG_PTR)0x123456789abcULL;
#else
    want_extra = 0x89abcdefu;
#endif
    send_f7();
    pump();
    CHK(n_key == 2 && key_msg == WM_KEYUP, "KBDLLHOOKSTRUCT for key down and up (%d)", n_key);
    CHK(key_injected && key_extra_ok, "LLKHF_INJECTED and dwExtraInfo");
    CHK(n_keydown_msg == 1, "the key still reaches the window (%d)", n_keydown_msg);
    swallow_key = 1;
    n_key = 0;
    send_f7();
    pump();
    CHK(n_key == 2 && n_keydown_msg == 1, "a nonzero result swallows the key (%d %d)", n_key, n_keydown_msg);
    INPUT mi[2];
    memset(mi, 0, sizeof mi);
    mi[0].type = mi[1].type = INPUT_MOUSE;
    mi[0].mi.dx = mi[0].mi.dy = 32768;
    mi[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_LEFTDOWN;
    mi[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    mi[0].mi.dwExtraInfo = mi[1].mi.dwExtraInfo = want_extra;
    SendInput(2, mi, sizeof(INPUT));
    pump();
    CHK(n_mouse == 1 && mouse_injected && mouse_extra_ok, "MSLLHOOKSTRUCT for an injected click (%d)", n_mouse);
    UnhookWindowsHookEx(hk);
    UnhookWindowsHookEx(hm);
    DestroyWindow(kw);
    printf("user32_cbt: %d failures\n", fails);
    return fails != 0;
}
