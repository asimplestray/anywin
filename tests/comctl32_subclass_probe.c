/* comctl32 window subclassing: chain order, DefSubclassProc, refdata, removal, reentrancy, WM_NCDESTROY. */
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (c) printf("ok %s\n", #c); else { printf("FAIL %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

#define WM_PROBE (WM_USER + 1)
static char trace[256];
static void tr(const char *s) { strcat(trace, s); }

static LRESULT CALLBACK base_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_PROBE) { tr("B"); return 1000 + (LRESULT)w; }
    if (m == WM_NCDESTROY) tr("b-ncdestroy ");
    return DefWindowProcW(h, m, w, l);
}

static LRESULT CALLBACK sub_a(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_PROBE) {
        tr("A");
        CHECK(id == 1 && ref == 0xAAAA);
        return DefSubclassProc(h, m, w, l) + 1;
    }
    if (m == WM_NCDESTROY) tr("a-ncdestroy ");
    return DefSubclassProc(h, m, w, l);
}

static LRESULT CALLBACK sub_b(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_PROBE) {
        tr("C");
        CHECK(id == 2 && ref == 0xBBBB);
        if (w == 7) return 77; /* swallows the message */
        return DefSubclassProc(h, m, w, l) * 2;
    }
    if (m == WM_NCDESTROY) tr("c-ncdestroy ");
    return DefSubclassProc(h, m, w, l);
}

/* removes itself while running, then passes the message on */
static LRESULT CALLBACK sub_self(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_PROBE) {
        tr("S");
        RemoveWindowSubclass(h, sub_self, id);
    }
    return DefSubclassProc(h, m, w, l);
}

/* sends a nested message from inside the chain */
static int depth;
static LRESULT CALLBACK sub_nest(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_PROBE && w == 1 && depth == 0) {
        depth++;
        tr("N(");
        SendMessageW(h, WM_PROBE, 2, 0);
        tr(")");
        depth--;
    }
    return DefSubclassProc(h, m, w, l);
}

/* removes the subclass that comes after it in the chain while the walk is in progress */
static LRESULT CALLBACK sub_rm_next(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref)
{
    if (m == WM_PROBE) {
        tr("R");
        RemoveWindowSubclass(h, sub_a, 1);
    }
    return DefSubclassProc(h, m, w, l);
}

int main(void)
{
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = base_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"SubProbe";
    CHECK(RegisterClassW(&wc));
    HWND h = CreateWindowW(L"SubProbe", L"p", WS_OVERLAPPED, 0, 0, 50, 50, NULL, NULL, wc.hInstance, NULL);
    CHECK(h != NULL);

    trace[0] = 0;
    CHECK(SendMessageW(h, WM_PROBE, 5, 0) == 1005 && !strcmp(trace, "B"));

    CHECK(SetWindowSubclass(h, sub_a, 1, 0xAAAA));
    CHECK(SetWindowSubclass(h, sub_b, 2, 0xBBBB));
    DWORD_PTR ref = 0;
    CHECK(GetWindowSubclass(h, sub_a, 1, &ref) && ref == 0xAAAA);
    CHECK(GetWindowSubclass(h, sub_b, 2, &ref) && ref == 0xBBBB);
    CHECK(!GetWindowSubclass(h, sub_a, 99, &ref));
    CHECK(GetWindowLongPtrW(h, GWLP_WNDPROC) != (LONG_PTR)base_proc);

    /* newest first: C, then A, then the original; the results come back through each level */
    trace[0] = 0;
    LRESULT r = SendMessageW(h, WM_PROBE, 5, 0);
    CHECK(!strcmp(trace, "CAB"));
    CHECK(r == (1005 + 1) * 2);
    /* a subclass that does not call DefSubclassProc ends the chain */
    trace[0] = 0;
    CHECK(SendMessageW(h, WM_PROBE, 7, 0) == 77 && !strcmp(trace, "C"));

    /* the same (proc, id) again only changes the reference data and not the order */
    CHECK(SetWindowSubclass(h, sub_a, 1, 0xAAAA));
    CHECK(SetWindowSubclass(h, sub_b, 2, 0xBBBB));
    trace[0] = 0;
    SendMessageW(h, WM_PROBE, 5, 0);
    CHECK(!strcmp(trace, "CAB"));
    /* a second id with the same proc is a separate record */
    CHECK(SetWindowSubclass(h, sub_a, 3, 0));
    CHECK(GetWindowSubclass(h, sub_a, 3, &ref) && ref == 0);

    CHECK(RemoveWindowSubclass(h, sub_a, 3));
    CHECK(!RemoveWindowSubclass(h, sub_a, 3));

    /* removing the middle one */
    CHECK(RemoveWindowSubclass(h, sub_a, 1));
    CHECK(!GetWindowSubclass(h, sub_a, 1, &ref));
    trace[0] = 0;
    CHECK(SendMessageW(h, WM_PROBE, 5, 0) == 1005 * 2 && !strcmp(trace, "CB"));
    /* removing the last one restores the original procedure */
    CHECK(RemoveWindowSubclass(h, sub_b, 2));
    CHECK(GetWindowLongPtrW(h, GWLP_WNDPROC) == (LONG_PTR)base_proc);
    trace[0] = 0;
    CHECK(SendMessageW(h, WM_PROBE, 5, 0) == 1005 && !strcmp(trace, "B"));
    CHECK(!RemoveWindowSubclass(h, sub_b, 2));

    /* a subclass removing itself during the message */
    CHECK(SetWindowSubclass(h, sub_self, 4, 0));
    trace[0] = 0;
    CHECK(SendMessageW(h, WM_PROBE, 5, 0) == 1005 && !strcmp(trace, "SB"));
    CHECK(GetWindowLongPtrW(h, GWLP_WNDPROC) == (LONG_PTR)base_proc);

    /* a nested message from within a subclass procedure */
    CHECK(SetWindowSubclass(h, sub_nest, 5, 0));
    CHECK(SetWindowSubclass(h, sub_a, 1, 0xAAAA));
    trace[0] = 0;
    r = SendMessageW(h, WM_PROBE, 1, 0);
    CHECK(!strcmp(trace, "N(AB)AB") || !strcmp(trace, "AN(AB)B"));
    printf("# nested trace: %s\n", trace);
    CHECK(RemoveWindowSubclass(h, sub_a, 1));
    CHECK(RemoveWindowSubclass(h, sub_nest, 5));

    /* a subclass removing another one that is still ahead in the walk */
    CHECK(SetWindowSubclass(h, sub_a, 1, 0xAAAA));
    CHECK(SetWindowSubclass(h, sub_rm_next, 6, 0));
    trace[0] = 0;
    r = SendMessageW(h, WM_PROBE, 5, 0);
    CHECK(!strcmp(trace, "RB") && r == 1005);
    CHECK(RemoveWindowSubclass(h, sub_rm_next, 6));

    /* WM_NCDESTROY runs through the chain and takes it down */
    CHECK(SetWindowSubclass(h, sub_a, 1, 0xAAAA));
    CHECK(SetWindowSubclass(h, sub_b, 2, 0xBBBB));
    trace[0] = 0;
    DestroyWindow(h);
    CHECK(strstr(trace, "c-ncdestroy a-ncdestroy b-ncdestroy") != NULL);
    CHECK(!IsWindow(h));
    CHECK(!GetWindowSubclass(h, sub_a, 1, &ref));

    /* bad arguments */
    CHECK(!SetWindowSubclass(NULL, sub_a, 1, 0));
    CHECK(!SetWindowSubclass(h, sub_a, 1, 0));

    /* a window of the thread: another thread cannot subclass it */
    printf("subclass_probe: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
