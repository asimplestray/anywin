/* the subclassing functions imported by ordinal (410..413), as comctl32 v6 programs do */
#include <windows.h>
#include <stdio.h>

typedef LRESULT(CALLBACK *SUBPROC)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
BOOL WINAPI ord410(HWND, SUBPROC, UINT_PTR, DWORD_PTR);
BOOL WINAPI ord411(HWND, SUBPROC, UINT_PTR, DWORD_PTR *);
BOOL WINAPI ord412(HWND, SUBPROC, UINT_PTR);
LRESULT WINAPI ord413(HWND, UINT, WPARAM, LPARAM);

static int hits;
static LRESULT CALLBACK sp(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_USER + 1) { hits++; return ord413(h, m, w, l) + (LRESULT)ref; }
    return ord413(h, m, w, l);
}
static LRESULT CALLBACK base(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return m == WM_USER + 1 ? 100 : DefWindowProcW(h, m, w, l);
}

int main(void)
{
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = base;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"OrdProbe";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"OrdProbe", L"p", WS_OVERLAPPED, 0, 0, 50, 50, NULL, NULL, wc.hInstance, NULL);
    DWORD_PTR ref = 0;
    int ok = h && ord410(h, sp, 9, 5) && ord411(h, sp, 9, &ref) && ref == 5;
    ok = ok && SendMessageW(h, WM_USER + 1, 0, 0) == 105 && hits == 1;
    ok = ok && ord412(h, sp, 9) && SendMessageW(h, WM_USER + 1, 0, 0) == 100 && !ord412(h, sp, 9);
    printf("ord_probe: %s\n", ok ? "ok" : "FAILED");
    return !ok;
}
