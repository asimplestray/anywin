/* Control item APIs: the tab control (SysTabControl32: TCM_INSERTITEM / GETITEM / SETITEM in A and
 * W, TCITEM text and lParam, item extra data, selection and its notifications, hit testing,
 * TCM_ADJUSTRECT, owner-draw WM_DRAWITEM) and WM_DELETEITEM (DELETEITEMSTRUCT) from list boxes
 * and combo boxes on LB_/CB_DELETESTRING, LB_/CB_RESETCONTENT and destruction. Built for x86 and
 * x64 (tests/controls_items.sh). */
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static int n_selchanging, n_selchange, n_click, veto_sel, n_tab_draw, tab_draw_ok;
static int n_del, n_measure;
static UINT measure_id;
static DELETEITEMSTRUCT dels[16];

static LRESULT CALLBACK parent_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_NOTIFY: {
        NMHDR *n = (NMHDR *)l;
        if (n->code == TCN_SELCHANGING) {
            n_selchanging++;
            return veto_sel;
        }
        if (n->code == TCN_SELCHANGE)
            n_selchange++;
        if (n->code == NM_CLICK)
            n_click++;
        return 0;
    }
    case WM_DELETEITEM:
        if (n_del < 16)
            dels[n_del] = *(DELETEITEMSTRUCT *)l;
        n_del++;
        return TRUE;
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT *d = (DRAWITEMSTRUCT *)l;
        if (d->CtlType == ODT_TAB) {
            n_tab_draw++;
            if (d->CtlID == 77 && d->itemData == (ULONG_PTR)(0x7000 + d->itemID) && d->hDC && d->rcItem.right > d->rcItem.left)
                tab_draw_ok++;
        }
        return TRUE;
    }
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT *mi = (MEASUREITEMSTRUCT *)l;
        if (mi->CtlType == ODT_LISTBOX && mi->CtlID == 500) {
            n_measure++;
            measure_id = mi->itemID;
        }
        mi->itemHeight = 16;
        return TRUE;
    }
    }
    return DefWindowProcA(h, m, w, l);
}

static void test_tab(HWND parent)
{
    HWND t = CreateWindowExA(0, WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 5, 5, 380, 200, parent, (HMENU)70, NULL, NULL);
    CHK(t != NULL, "SysTabControl32 created");
    if (!t)
        return;
    TCITEMA ti;
    memset(&ti, 0, sizeof ti);
    ti.mask = TCIF_TEXT | TCIF_PARAM;
    ti.pszText = (LPSTR) "Tab One";
    ti.lParam = 0x3456;
    CHK(TabCtrl_InsertItem(t, 0, &ti) == 0, "TCM_INSERTITEMA");
    CHK(TabCtrl_GetCurSel(t) == 0, "the first tab is selected (%d)", TabCtrl_GetCurSel(t));
    TCITEMW tw;
    memset(&tw, 0, sizeof tw);
    tw.mask = TCIF_TEXT | TCIF_PARAM | TCIF_IMAGE;
    tw.pszText = (LPWSTR)L"Second";
    tw.lParam = (LPARAM)-7;
    tw.iImage = 3;
    CHK(SendMessageW(t, TCM_INSERTITEMW, 1, (LPARAM)&tw) == 1, "TCM_INSERTITEMW");
    ti.pszText = (LPSTR) "Third";
    ti.lParam = 99;
    CHK(TabCtrl_InsertItem(t, 50, &ti) == 2, "insert past the end appends");
    CHK(TabCtrl_GetItemCount(t) == 3, "TCM_GETITEMCOUNT");
    CHK(TabCtrl_InsertItem(t, -1, &ti) == -1, "negative index rejected");

    char buf[32] = "";
    TCITEMA got;
    memset(&got, 0, sizeof got);
    got.mask = TCIF_TEXT | TCIF_PARAM;
    got.pszText = buf;
    got.cchTextMax = sizeof buf;
    CHK(TabCtrl_GetItem(t, 0, &got), "TCM_GETITEMA");
    CHK(!strcmp(buf, "Tab One") && got.lParam == 0x3456, "TCITEM text '%s' lParam=%lx", buf, (unsigned long)got.lParam);
    WCHAR wb[32];
    memset(&tw, 0, sizeof tw);
    tw.mask = TCIF_TEXT | TCIF_PARAM | TCIF_IMAGE;
    tw.pszText = wb;
    tw.cchTextMax = 32;
    CHK(SendMessageW(t, TCM_GETITEMW, 1, (LPARAM)&tw) && !wcscmp(wb, L"Second") && tw.lParam == (LPARAM)-7 && tw.iImage == 3, "TCM_GETITEMW text, lParam, image");
    got.cchTextMax = 4;
    CHK(TabCtrl_GetItem(t, 2, &got) && !strcmp(buf, "Thi"), "truncated text '%s'", buf);
    got.mask = TCIF_PARAM;
    got.lParam = 0;
    CHK(TabCtrl_GetItem(t, 2, &got) && got.lParam == 99, "TCIF_PARAM only");
    CHK(!TabCtrl_GetItem(t, 3, &got) && !TabCtrl_GetItem(t, -1, &got), "out of range: FALSE");
    got.mask = TCIF_STATE;
    got.dwStateMask = TCIS_BUTTONPRESSED | TCIS_HIGHLIGHTED;
    CHK(TabCtrl_HighlightItem(t, 2, TRUE) && TabCtrl_GetItem(t, 2, &got) && got.dwState == TCIS_HIGHLIGHTED, "TCM_HIGHLIGHTITEM");

    ti.mask = TCIF_TEXT;
    ti.pszText = (LPSTR) "Changed";
    CHK(TabCtrl_SetItem(t, 2, &ti), "TCM_SETITEMA");
    got.mask = TCIF_TEXT | TCIF_PARAM;
    got.pszText = buf;
    got.cchTextMax = sizeof buf;
    CHK(TabCtrl_GetItem(t, 2, &got) && !strcmp(buf, "Changed") && got.lParam == 99, "text changed, lParam kept");

    n_selchanging = n_selchange = 0;
    CHK(TabCtrl_SetCurSel(t, 2) == 0 && TabCtrl_GetCurSel(t) == 2, "TCM_SETCURSEL returns the previous");
    CHK(n_selchanging == 0 && n_selchange == 0, "TCM_SETCURSEL sends no notification");
    got.mask = TCIF_STATE;
    got.dwStateMask = TCIS_BUTTONPRESSED;
    CHK(TabCtrl_GetItem(t, 2, &got) && got.dwState == TCIS_BUTTONPRESSED, "selected tab: TCIS_BUTTONPRESSED");
    CHK(TabCtrl_GetItem(t, 0, &got) && got.dwState == 0, "other tab: no TCIS_BUTTONPRESSED");
    CHK(TabCtrl_SetCurSel(t, 5) == -1 && TabCtrl_GetCurSel(t) == 2, "TCM_SETCURSEL out of range");

    RECT r0, r1;
    CHK(TabCtrl_GetItemRect(t, 0, &r0) && TabCtrl_GetItemRect(t, 1, &r1), "TCM_GETITEMRECT");
    CHK(r1.left >= r0.right && r0.bottom > r0.top && r1.top == r0.top, "tabs side by side (%ld-%ld, %ld-%ld)", r0.left, r0.right, r1.left, r1.right);
    TCHITTESTINFO hti;
    hti.pt.x = (r1.left + r1.right) / 2;
    hti.pt.y = (r1.top + r1.bottom) / 2;
    hti.flags = 0;
    CHK(TabCtrl_HitTest(t, &hti) == 1 && (hti.flags & TCHT_ONITEM), "TCM_HITTEST on tab 1");
    hti.pt.y = 150;
    CHK(TabCtrl_HitTest(t, &hti) == -1 && hti.flags == TCHT_NOWHERE, "TCM_HITTEST below the tabs");

    LPARAM at = MAKELPARAM((r1.left + r1.right) / 2, (r1.top + r1.bottom) / 2);
    veto_sel = 1;
    SendMessageA(t, WM_LBUTTONDOWN, MK_LBUTTON, at);
    SendMessageA(t, WM_LBUTTONUP, 0, at);
    CHK(n_selchanging == 1 && n_selchange == 0 && TabCtrl_GetCurSel(t) == 2, "TCN_SELCHANGING veto keeps the tab");
    veto_sel = 0;
    SendMessageA(t, WM_LBUTTONDOWN, MK_LBUTTON, at);
    SendMessageA(t, WM_LBUTTONUP, 0, at);
    CHK(n_selchanging == 2 && n_selchange == 1 && TabCtrl_GetCurSel(t) == 1, "click selects: TCN_SELCHANGING, TCN_SELCHANGE");
    CHK(n_click == 2, "NM_CLICK on release (%d)", n_click);
    SendMessageA(t, WM_KEYDOWN, VK_RIGHT, 0);
    CHK(TabCtrl_GetCurSel(t) == 2 && n_selchange == 2, "VK_RIGHT selects the next tab");

    RECT cr, ar;
    GetClientRect(t, &cr);
    ar = cr;
    TabCtrl_AdjustRect(t, FALSE, &ar);
    CHK(ar.top > cr.top + (r0.bottom - r0.top) - 1 && ar.left > cr.left && ar.right < cr.right && ar.bottom < cr.bottom, "TCM_ADJUSTRECT display area %ld,%ld-%ld,%ld", ar.left, ar.top, ar.right, ar.bottom);
    TabCtrl_AdjustRect(t, TRUE, &ar);
    CHK(!memcmp(&ar, &cr, sizeof ar), "TCM_ADJUSTRECT round trip");

    CHK(TabCtrl_DeleteItem(t, 0) && TabCtrl_GetItemCount(t) == 2 && TabCtrl_GetCurSel(t) == 1, "TCM_DELETEITEM before the selection");
    got.mask = TCIF_TEXT;
    got.cchTextMax = sizeof buf;
    CHK(TabCtrl_GetItem(t, 0, &got) && !strcmp(buf, "Second"), "items moved down");
    CHK(!SendMessageA(t, TCM_SETITEMEXTRA, 16, 0), "TCM_SETITEMEXTRA needs an empty control");
    CHK(TabCtrl_DeleteAllItems(t) && TabCtrl_GetItemCount(t) == 0 && TabCtrl_GetCurSel(t) == -1, "TCM_DELETEALLITEMS");

    /* 12 bytes of application data per item */
    CHK(SendMessageA(t, TCM_SETITEMEXTRA, 12, 0), "TCM_SETITEMEXTRA 12");
    struct { TCITEMHEADERA h; BYTE data[12]; } xi;
    memset(&xi, 0, sizeof xi);
    xi.h.mask = TCIF_TEXT | TCIF_PARAM;
    xi.h.pszText = (LPSTR) "X";
    memcpy(xi.data, "twelve bytes", 12);
    CHK(TabCtrl_InsertItem(t, 0, (TCITEMA *)&xi) == 0, "insert with extra data");
    memset(&xi, 0, sizeof xi);
    xi.h.mask = TCIF_PARAM;
    CHK(TabCtrl_GetItem(t, 0, (TCITEMA *)&xi) && !memcmp(xi.data, "twelve bytes", 12), "extra data read back");
    DestroyWindow(t);

    /* owner-drawn tabs */
    HWND od = CreateWindowExA(0, WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | TCS_OWNERDRAWFIXED | TCS_FIXEDWIDTH, 5, 5, 300, 100, parent, (HMENU)77, NULL, NULL);
    TabCtrl_SetItemSize(od, 80, 20);
    for (int i = 0; i < 2; i++) {
        memset(&ti, 0, sizeof ti);
        ti.mask = TCIF_PARAM;
        ti.lParam = 0x7000 + i;
        TabCtrl_InsertItem(od, i, &ti);
    }
    RECT rr;
    TabCtrl_GetItemRect(od, 1, &rr);
    CHK(rr.right - rr.left == 80, "TCM_SETITEMSIZE fixed width (%ld)", rr.right - rr.left);
    InvalidateRect(od, NULL, TRUE);
    UpdateWindow(od);
    CHK(n_tab_draw >= 2 && tab_draw_ok >= 2, "WM_DRAWITEM ODT_TAB with itemData (%d %d)", n_tab_draw, tab_draw_ok);
    DestroyWindow(od);
}

static void check_del(int k, UINT type, UINT id, UINT item, HWND hwnd, ULONG_PTR data, const char *what)
{
    DELETEITEMSTRUCT *d = &dels[k];
    CHK(k < n_del && d->CtlType == type && d->CtlID == id && d->itemID == item && d->hwndItem == hwnd && d->itemData == data,
        "%s: type %u id %u item %u data %#lx", what, d->CtlType, d->CtlID, d->itemID, (unsigned long)d->itemData);
}

static void test_delete(HWND parent)
{
    HWND lb = CreateWindowExA(0, "LISTBOX", "", WS_CHILD | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS, 0, 0, 100, 100, parent, (HMENU)500, NULL, NULL);
    CHK(n_measure == 1 && measure_id == (UINT)-1, "LBS_OWNERDRAWFIXED: one WM_MEASUREITEM at creation, itemID -1 (%d, %d)", n_measure, (int)measure_id);
    for (int i = 0; i < 3; i++) {
        SendMessageA(lb, LB_ADDSTRING, 0, (LPARAM) "item");
        SendMessageA(lb, LB_SETITEMDATA, i, 0xAB00 + i);
    }
    CHK(n_measure == 1, "fixed-height items are not measured");
    n_del = 0;
    CHK(SendMessageA(lb, LB_DELETESTRING, 1, 0) == 2, "LB_DELETESTRING");
    CHK(n_del == 1, "one WM_DELETEITEM (%d)", n_del);
    check_del(0, ODT_LISTBOX, 500, 1, lb, 0xAB01, "LB_DELETESTRING");
    n_del = 0;
    SendMessageA(lb, LB_RESETCONTENT, 0, 0);
    CHK(n_del == 2, "LB_RESETCONTENT: one per item (%d)", n_del);
    check_del(0, ODT_LISTBOX, 500, 1, lb, 0xAB02, "LB_RESETCONTENT last item first");
    check_del(1, ODT_LISTBOX, 500, 0, lb, 0xAB00, "LB_RESETCONTENT first item");
    SendMessageA(lb, LB_ADDSTRING, 0, (LPARAM) "a");
    SendMessageA(lb, LB_ADDSTRING, 0, (LPARAM) "b");
    n_del = 0;
    DestroyWindow(lb);
    CHK(n_del == 2, "DestroyWindow: one per item (%d)", n_del);
    check_del(1, ODT_LISTBOX, 500, 0, lb, 0, "destroyed list item 0");

    /* a plain list box: only items with item data */
    HWND plain = CreateWindowExA(0, "LISTBOX", "", WS_CHILD, 0, 0, 100, 100, parent, (HMENU)501, NULL, NULL);
    SendMessageA(plain, LB_ADDSTRING, 0, (LPARAM) "no data");
    SendMessageA(plain, LB_ADDSTRING, 0, (LPARAM) "data");
    SendMessageA(plain, LB_SETITEMDATA, 1, 0x55);
    n_del = 0;
    SendMessageA(plain, LB_DELETESTRING, 0, 0);
    CHK(n_del == 0, "plain list: no WM_DELETEITEM for an item without data");
    SendMessageA(plain, LB_DELETESTRING, 0, 0);
    CHK(n_del == 1, "plain list: WM_DELETEITEM for an item with data");
    check_del(0, ODT_LISTBOX, 501, 0, plain, 0x55, "plain list item with data");
    DestroyWindow(plain);

    HWND cb = CreateWindowExA(0, "COMBOBOX", "", WS_CHILD | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS, 0, 0, 100, 100, parent, (HMENU)600, NULL, NULL);
    for (int i = 0; i < 3; i++) {
        SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM) "c");
        SendMessageA(cb, CB_SETITEMDATA, i, 0xCD00 + i);
    }
    n_del = 0;
    CHK(SendMessageA(cb, CB_DELETESTRING, 0, 0) == 2 && n_del == 1, "CB_DELETESTRING: one WM_DELETEITEM");
    check_del(0, ODT_COMBOBOX, 600, 0, cb, 0xCD00, "CB_DELETESTRING");
    n_del = 0;
    SendMessageA(cb, CB_RESETCONTENT, 0, 0);
    CHK(n_del == 2, "CB_RESETCONTENT: one per item (%d)", n_del);
    check_del(1, ODT_COMBOBOX, 600, 0, cb, 0xCD01, "CB_RESETCONTENT");
    SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM) "x");
    n_del = 0;
    DestroyWindow(cb);
    CHK(n_del == 1, "combo DestroyWindow: one per item (%d)", n_del);
}

int main(void)
{
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_TAB_CLASSES};
    InitCommonControlsEx(&icc);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = parent_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "ItemsParent";
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassA(&wc);
    HWND p = CreateWindowExA(0, "ItemsParent", "items", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 420, 300, NULL, NULL, wc.hInstance, NULL);
    test_tab(p);
    test_delete(p);
    DestroyWindow(p);
    printf("controls_items: %d failures\n", fails);
    return fails != 0;
}
