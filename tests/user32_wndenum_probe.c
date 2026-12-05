/* Window properties and lists: EnumPropsA/W and EnumPropsExA/W (strings, integer atoms, lParam,
 * removal from the callback, early stop, -1 without properties), EnumThreadWindows (top-level
 * windows of a thread only), and window regions: SetWindowRgn ownership, GetWindowRgn and
 * GetWindowRgnBox results (ERROR / NULLREGION / SIMPLEREGION / COMPLEXREGION). Built for x86 and
 * x64 (tests/user32_wndenum.sh). Wine differs on two points: it keeps a property of its own on every
 * window and passes integer-atom properties as "#N" strings, where Windows (and ReactOS) pass the atom. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

/* only the probe's own properties are counted: a system may keep properties of its own on a
 * window (Wine does) */
static int seen_a, seen_atom, seen_w, calls;
static int mine_a(LPCSTR n) { return (ULONG_PTR)n <= 0xffff ? (ULONG_PTR)n == 0x4321 : !strcmp(n, "Alpha") || !strcmp(n, "Beta"); }
static int mine_w(LPCWSTR n) { return (ULONG_PTR)n <= 0xffff ? (ULONG_PTR)n == 0x4321 : !wcscmp(n, L"Alpha") || !wcscmp(n, L"Beta"); }
static ULONG_PTR seen_lp;

static BOOL CALLBACK prop_a(HWND h, LPCSTR name, HANDLE data)
{
    (void)h;
    calls += mine_a(name);
    if ((ULONG_PTR)name <= 0xffff) {
        if ((ULONG_PTR)name == 0x4321 && data == (HANDLE)3)
            seen_atom++;
    } else if (!strcmp(name, "Alpha") && data == (HANDLE)1) {
        seen_a++;
    } else if (!strcmp(name, "Beta") && data == (HANDLE)2) {
        seen_a++;
    }
    return TRUE;
}

static BOOL CALLBACK prop_exw(HWND h, LPWSTR name, HANDLE data, ULONG_PTR lp)
{
    calls += mine_w(name);
    seen_lp = lp;
    if ((ULONG_PTR)name > 0xffff && !wcscmp(name, L"Alpha") && data == (HANDLE)1)
        seen_w++;
    if ((ULONG_PTR)name > 0xffff && !wcscmp(name, L"Beta"))
        RemovePropW(h, name); /* removing the current property is allowed */
    return TRUE;
}

static BOOL CALLBACK prop_stop(HWND h, LPCWSTR name, HANDLE data)
{
    (void)h, (void)name, (void)data;
    calls++;
    return FALSE;
}

static BOOL CALLBACK prop_exa(HWND h, LPSTR name, HANDLE data, ULONG_PTR lp)
{
    (void)h, (void)data;
    calls += mine_a(name);
    seen_lp = lp;
    if ((ULONG_PTR)name > 0xffff && !strcmp(name, "Alpha"))
        seen_a++;
    return 7;
}

static HWND seen_win[64];
static int nseen;
static BOOL CALLBACK collect(HWND h, LPARAM lp)
{
    if (lp != (LPARAM)0x5a5a)
        return FALSE;
    if (nseen < 64)
        seen_win[nseen++] = h;
    return TRUE;
}

static int seen(HWND h)
{
    for (int i = 0; i < nseen; i++)
        if (seen_win[i] == h)
            return 1;
    return 0;
}

static HWND other_win;
static DWORD WINAPI other_thread(LPVOID p)
{
    other_win = CreateWindowA("STATIC", "other", WS_OVERLAPPED, 0, 0, 50, 50, NULL, NULL, NULL, NULL);
    SetEvent((HANDLE)p);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0)
        DispatchMessageA(&m);
    DestroyWindow(other_win);
    return 0;
}

int main(void)
{
    HWND w = CreateWindowA("STATIC", "props", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, NULL, NULL, NULL, NULL);
    CHK(w != NULL, "window");
    CHK(EnumPropsA(w, prop_a) == -1 && calls == 0, "no properties: -1");
    SetPropA(w, "Alpha", (HANDLE)1);
    SetPropW(w, L"Beta", (HANDLE)2);
    SetPropA(w, MAKEINTATOM(0x4321), (HANDLE)3);
    calls = 0;
    CHK(EnumPropsA(w, prop_a) == TRUE && calls == 3, "EnumPropsA visits 3 (%d)", calls);
    CHK(seen_a == 2 && seen_atom == 1, "strings and the integer atom (%d %d)", seen_a, seen_atom);
    calls = 0;
    CHK(EnumPropsExW(w, prop_exw, (LPARAM)0x1234) == TRUE && calls == 3 && seen_lp == 0x1234 && seen_w == 1, "EnumPropsExW lParam %#lx", (unsigned long)seen_lp);
    CHK(GetPropW(w, L"Beta") == NULL && GetPropA(w, "Alpha") == (HANDLE)1, "callback removed its property");
    calls = 0;
    CHK(EnumPropsW(w, prop_stop) == FALSE && calls == 1, "FALSE stops the enumeration");
    calls = 0;
    seen_a = 0;
    CHK(EnumPropsExA(w, prop_exa, (LPARAM)-2) == 7 && calls == 2 && seen_a == 1 && seen_lp == (ULONG_PTR)(LPARAM)-2, "EnumPropsExA returns the last result");
    CHK(EnumPropsA((HWND)(ULONG_PTR)0xdead0, prop_a) == -1, "invalid window: -1");

    /* EnumThreadWindows */
    HWND w2 = CreateWindowA("STATIC", "second", WS_POPUP, 0, 0, 20, 20, NULL, NULL, NULL, NULL);
    HWND child = CreateWindowA("STATIC", "child", WS_CHILD, 0, 0, 10, 10, w, NULL, NULL, NULL);
    HWND msgw = CreateWindowA("STATIC", "msg", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    DWORD otid;
    HANDLE th = CreateThread(NULL, 0, other_thread, ev, 0, &otid);
    WaitForSingleObject(ev, 5000);
    nseen = 0;
    CHK(EnumThreadWindows(GetCurrentThreadId(), collect, 0x5a5a), "EnumThreadWindows returns TRUE");
    CHK(seen(w) && seen(w2), "this thread's top-level windows (%d)", nseen);
    CHK(!seen(child) && !seen(msgw) && !seen(other_win), "no child, message-only or other thread's window");
    nseen = 0;
    CHK(EnumThreadWindows(otid, collect, 0x5a5a) && seen(other_win) && !seen(w), "other thread's window");
    CHK(!EnumThreadWindows(0x7fffffff, collect, 0x5a5a), "thread without windows: FALSE");
    CHK(!EnumThreadWindows(GetCurrentThreadId(), collect, 0), "callback FALSE stops: FALSE");
    PostThreadMessageA(otid, WM_QUIT, 0, 0);
    WaitForSingleObject(th, 5000);

    /* window regions */
    RECT rc;
    HRGN probe = CreateRectRgn(0, 0, 1, 1);
    CHK(GetWindowRgn(w, probe) == ERROR && GetWindowRgnBox(w, &rc) == ERROR, "no region: ERROR");
    CHK(SetWindowRgn(w, CreateRectRgn(5, 6, 105, 56), TRUE), "SetWindowRgn rectangle");
    CHK(GetWindowRgn(w, probe) == SIMPLEREGION, "GetWindowRgn SIMPLEREGION");
    GetRgnBox(probe, &rc);
    CHK(rc.left == 5 && rc.top == 6 && rc.right == 105 && rc.bottom == 56, "copied region %ld,%ld-%ld,%ld", rc.left, rc.top, rc.right, rc.bottom);
    memset(&rc, 0, sizeof rc);
    CHK(GetWindowRgnBox(w, &rc) == SIMPLEREGION && rc.right == 105 && rc.bottom == 56, "GetWindowRgnBox");
    HRGN two = CreateRectRgn(0, 0, 10, 10), b = CreateRectRgn(20, 20, 30, 30);
    CombineRgn(two, two, b, RGN_OR);
    DeleteObject(b);
    CHK(SetWindowRgn(w, two, FALSE), "SetWindowRgn two rectangles");
    CHK(GetWindowRgn(w, probe) == COMPLEXREGION, "GetWindowRgn COMPLEXREGION");
    CHK(GetWindowRgnBox(w, &rc) == COMPLEXREGION && rc.left == 0 && rc.right == 30 && rc.bottom == 30, "box of the complex region");
    CHK(SetWindowRgn(w, CreateRectRgn(0, 0, 0, 0), FALSE) && GetWindowRgn(w, probe) == NULLREGION, "empty region: NULLREGION");
    CHK(SetWindowRgn(w, NULL, FALSE) && GetWindowRgn(w, probe) == ERROR && GetWindowRgnBox(w, &rc) == ERROR, "SetWindowRgn NULL removes it");
    CHK(GetWindowRgn((HWND)(ULONG_PTR)0xdead0, probe) == ERROR, "invalid window: ERROR");
    SetWindowRgn(w2, CreateRectRgn(0, 0, 4, 4), FALSE);
    DestroyWindow(w2); /* the window deletes its region */
    DeleteObject(probe);
    DestroyWindow(w);
    printf("user32_wndenum: %d failures\n", fails);
    return fails != 0;
}
