/* Menus and accelerators: GetMenuItemInfo / SetMenuItemInfo / InsertMenuItem (A and W, both
 * MENUITEMINFO sizes, fMask handling, MIIM_TYPE conversion, caption truncation), lookups by command
 * through submenus, GetMenuString, Get/SetMenuDefaultItem, LoadMenu (MENU and MENUEX templates,
 * numeric and string names), LoadMenuIndirect, LoadAccelerators, CopyAcceleratorTable,
 * CreateAcceleratorTable and TranslateAccelerator (virtual keys, characters, modifier mismatch, a
 * grayed menu command). Built for x86 and x64 (tests/user32_menuinfo.sh). */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static int cmd_count, last_cmd, initmenu_count;
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_COMMAND) {
        cmd_count++;
        last_cmd = (int)w;
        return 0;
    }
    if (m == WM_INITMENU)
        initmenu_count++;
    return DefWindowProcA(h, m, w, l);
}

static void test_iteminfo(void)
{
    HMENU bar = CreateMenu(), pop = CreatePopupMenu(), sub = CreatePopupMenu();
    AppendMenuA(pop, MF_STRING, 1001, "First item");
    AppendMenuA(pop, MF_STRING | MF_CHECKED, 1002, "Second item");
    AppendMenuA(pop, MF_SEPARATOR, 0, NULL);
    AppendMenuA(pop, MF_STRING | MF_GRAYED, 1003, "Third");
    AppendMenuA(sub, MF_STRING, 1101, "Deep");
    AppendMenuA(pop, MF_POPUP, (UINT_PTR)sub, "Sub");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)pop, "File");

    MENUITEMINFOA mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_STRING | MIIM_ID | MIIM_STATE | MIIM_DATA | MIIM_FTYPE;
    CHK(GetMenuItemInfoA(pop, 1, TRUE, &mi), "GetMenuItemInfoA by position");
    CHK(mi.wID == 1002 && (mi.fState & MFS_CHECKED) && mi.fType == MFT_STRING, "id=%u state=%#x type=%#x", mi.wID, mi.fState, mi.fType);
    CHK(mi.cch == 11, "length query cch=%u", mi.cch);

    char buf[64];
    mi.dwTypeData = buf;
    mi.cch = sizeof buf;
    CHK(GetMenuItemInfoA(pop, 1002, FALSE, &mi) && !strcmp(buf, "Second item") && mi.cch == 11, "by command text '%s' cch=%u", buf, mi.cch);
    mi.cch = 4;
    CHK(GetMenuItemInfoA(pop, 1002, FALSE, &mi) && !strcmp(buf, "Sec") && mi.cch == 3, "truncated '%s' cch=%u", buf, mi.cch);

    /* the separator, the popup (wID is its handle) and lookups through submenus */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_FTYPE;
    CHK(GetMenuItemInfoA(pop, 2, TRUE, &mi) && (mi.fType & MFT_SEPARATOR), "separator type %#x", mi.fType);
    mi.fMask = MIIM_SUBMENU | MIIM_ID;
    CHK(GetMenuItemInfoA(bar, 0, TRUE, &mi) && mi.hSubMenu == pop && mi.wID == (UINT)(UINT_PTR)pop, "popup submenu and wID");
    WCHAR wb[32];
    MENUITEMINFOW mw;
    memset(&mw, 0, sizeof mw);
    mw.cbSize = sizeof mw;
    mw.fMask = MIIM_STRING | MIIM_ID;
    mw.dwTypeData = wb;
    mw.cch = 32;
    CHK(GetMenuItemInfoW(bar, 1101, FALSE, &mw) && !wcscmp(wb, L"Deep") && mw.wID == 1101, "GetMenuItemInfoW finds a command two levels down");
    CHK(GetMenuState(bar, 1003, MF_BYCOMMAND) & MF_GRAYED, "GetMenuState through submenu");
    CHK(CheckMenuItem(bar, 1101, MF_BYCOMMAND | MF_CHECKED) == MF_UNCHECKED && (GetMenuState(sub, 1101, MF_BYCOMMAND) & MF_CHECKED), "CheckMenuItem through submenus");

    /* the old structure size (no hbmpItem) and invalid sizes */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = offsetof(MENUITEMINFOA, hbmpItem);
    mi.fMask = MIIM_ID;
    mi.hbmpItem = (HBITMAP)0x1234;
    CHK(GetMenuItemInfoA(pop, 0, TRUE, &mi) && mi.wID == 1001 && mi.hbmpItem == (HBITMAP)0x1234, "old cbSize %u: hbmpItem untouched", (unsigned)mi.cbSize);
    mi.cbSize = sizeof mi + 4;
    SetLastError(0);
    CHK(!GetMenuItemInfoA(pop, 0, TRUE, &mi) && GetLastError() == ERROR_INVALID_PARAMETER, "bad cbSize fails (err %lu)", GetLastError());
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_TYPE | MIIM_STRING;
    CHK(!GetMenuItemInfoA(pop, 0, TRUE, &mi), "MIIM_TYPE|MIIM_STRING rejected");
    mi.fMask = MIIM_ID;
    SetLastError(0);
    CHK(!GetMenuItemInfoA(pop, 4242, FALSE, &mi) && GetLastError() == ERROR_MENU_ITEM_NOT_FOUND, "missing item (err %lu)", GetLastError());

    /* MIIM_TYPE reports the caption */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_TYPE;
    mi.dwTypeData = buf;
    mi.cch = sizeof buf;
    CHK(GetMenuItemInfoA(pop, 3, TRUE, &mi) && !strcmp(buf, "Third") && mi.fType == MFT_STRING, "MIIM_TYPE text '%s'", buf);

    /* SetMenuItemInfo */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_DATA | MIIM_STRING | MIIM_STATE;
    mi.dwItemData = (ULONG_PTR)0xFEEDF00Du;
    mi.dwTypeData = (LPSTR) "Renamed";
    mi.fState = MFS_GRAYED;
    CHK(SetMenuItemInfoA(pop, 1001, FALSE, &mi), "SetMenuItemInfoA");
    char s2[32];
    CHK(GetMenuStringA(pop, 1001, s2, sizeof s2, MF_BYCOMMAND) == 7 && !strcmp(s2, "Renamed"), "GetMenuStringA '%s'", s2);
    CHK(GetMenuStringA(pop, 1001, NULL, 0, MF_BYCOMMAND) == 7, "GetMenuStringA length");
    CHK(GetMenuStringA(pop, 1001, s2, 4, MF_BYCOMMAND) == 3 && !strcmp(s2, "Ren"), "GetMenuStringA truncated '%s'", s2);
    CHK(GetMenuStringW(bar, 1101, wb, 32, MF_BYCOMMAND) == 4 && !wcscmp(wb, L"Deep"), "GetMenuStringW through submenu");
    CHK(GetMenuStringA(pop, 2, s2, sizeof s2, MF_BYPOSITION) == 0, "separator has no string");
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_DATA | MIIM_STATE;
    CHK(GetMenuItemInfoA(pop, 0, TRUE, &mi) && mi.dwItemData == (ULONG_PTR)0xFEEDF00Du && mi.fState == MFS_GRAYED, "data %#lx state %#x", (unsigned long)mi.dwItemData, mi.fState);
    memset(&mw, 0, sizeof mw);
    mw.cbSize = sizeof mw;
    mw.fMask = MIIM_TYPE;
    mw.fType = MFT_STRING | MFT_RADIOCHECK;
    mw.dwTypeData = (LPWSTR)L"Wide";
    CHK(SetMenuItemInfoW(pop, 1, TRUE, &mw), "SetMenuItemInfoW MIIM_TYPE");
    CHK(GetMenuStringW(pop, 1, wb, 32, MF_BYPOSITION) == 4 && !wcscmp(wb, L"Wide"), "MIIM_TYPE set the caption");
    mw.fMask = MIIM_FTYPE;
    CHK(GetMenuItemInfoW(pop, 1, TRUE, &mw) && mw.fType == MFT_RADIOCHECK, "MIIM_TYPE set the type %#x", mw.fType);
    mw.fMask = MIIM_SUBMENU;
    mw.hSubMenu = (HMENU)(UINT_PTR)0x7777;
    CHK(!SetMenuItemInfoW(pop, 1, TRUE, &mw), "invalid submenu handle rejected");

    /* InsertMenuItem by command goes into the submenu that holds the command */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    mi.fMask = MIIM_ID | MIIM_TYPE;
    mi.fType = MFT_STRING;
    mi.wID = 1100;
    mi.dwTypeData = (LPSTR) "Before deep";
    CHK(InsertMenuItemA(bar, 1101, FALSE, &mi), "InsertMenuItemA by command");
    CHK(GetMenuItemCount(sub) == 2 && GetMenuItemID(sub, 0) == 1100 && GetMenuItemID(sub, 1) == 1101, "inserted before the command in its submenu");
    memset(&mw, 0, sizeof mw);
    mw.cbSize = offsetof(MENUITEMINFOW, hbmpItem);
    mw.fMask = MIIM_ID | MIIM_STRING;
    mw.wID = 1200;
    mw.dwTypeData = (LPWSTR)L"Appended";
    CHK(InsertMenuItemW(pop, 99, TRUE, &mw) && GetMenuItemID(pop, GetMenuItemCount(pop) - 1) == 1200, "InsertMenuItemW old size, past the end appends");
    CHK(DeleteMenu(bar, 1100, MF_BYCOMMAND) && GetMenuItemCount(sub) == 1, "DeleteMenu through submenus");

    /* default item */
    CHK(GetMenuDefaultItem(pop, FALSE, 0) == (UINT)-1, "no default item");
    CHK(SetMenuDefaultItem(pop, 1003, FALSE), "SetMenuDefaultItem by command");
    CHK(GetMenuDefaultItem(pop, FALSE, 0) == (UINT)-1, "grayed default needs GMDI_USEDISABLED");
    CHK(GetMenuDefaultItem(pop, TRUE, GMDI_USEDISABLED) == 3, "default by position");
    CHK(SetMenuDefaultItem(pop, 1, TRUE) && GetMenuDefaultItem(pop, FALSE, 0) == 1002, "default moves");
    CHK(!(GetMenuState(pop, 1003, MF_BYCOMMAND) & MF_DEFAULT), "old default cleared");
    CHK(SetMenuDefaultItem(sub, 1101, FALSE) && SetMenuDefaultItem(pop, 4, TRUE), "defaults in submenu");
    CHK(GetMenuDefaultItem(pop, FALSE, GMDI_GOINTOPOPUPS) == 1101, "GMDI_GOINTOPOPUPS");
    CHK(GetMenuDefaultItem(pop, FALSE, 0) == (UINT)(UINT_PTR)sub, "popup default id is its handle");
    CHK(!SetMenuDefaultItem(pop, 9999, FALSE) && SetMenuDefaultItem(pop, (UINT)-1, FALSE) && GetMenuDefaultItem(pop, TRUE, 0) == (UINT)-1, "SetMenuDefaultItem -1 clears");
    DestroyMenu(bar);
}

static void check_std_menu(HMENU m, const char *what)
{
    CHK(m && GetMenuItemCount(m) == 2, "%s: two top items", what);
    if (!m)
        return;
    HMENU file = GetSubMenu(m, 0);
    CHK(file && GetMenuItemCount(file) == 5, "%s: File has 5 items", what);
    CHK(GetMenuItemID(m, 1) == 104, "%s: Help id", what);
    char s[64];
    CHK(GetMenuStringA(m, 101, s, sizeof s, MF_BYCOMMAND) && !strcmp(s, "&Open\tCtrl+O"), "%s: caption '%s'", what, s);
    CHK(GetMenuState(m, 102, MF_BYCOMMAND) & MF_GRAYED, "%s: grayed", what);
    CHK(file && (GetMenuState(file, 2, MF_BYPOSITION) & MF_SEPARATOR), "%s: separator", what);
    CHK(GetMenuState(m, 111, MF_BYCOMMAND) & MF_CHECKED, "%s: checked item in nested popup", what);
    CHK(file && GetSubMenu(file, 3) && GetMenuItemCount(GetSubMenu(file, 3)) == 2, "%s: nested popup", what);
    CHK(file && GetMenuItemID(file, 4) == 103, "%s: item after the nested popup", what);
    CHK(!(GetMenuState(m, 103, MF_BYCOMMAND) & MF_HILITE), "%s: MF_END is not MF_HILITE", what);
}

static void test_loadmenu(HINSTANCE hi)
{
    HMENU m = LoadMenuA(hi, MAKEINTRESOURCEA(100));
    check_std_menu(m, "LoadMenuA");
    DestroyMenu(m);
    m = LoadMenuW(hi, L"#100");
    check_std_menu(m, "LoadMenuW #100");
    DestroyMenu(m);
    HRSRC r = FindResourceA(hi, MAKEINTRESOURCEA(100), (LPCSTR)RT_MENU);
    m = r ? LoadMenuIndirectA(LockResource(LoadResource(hi, r))) : NULL;
    check_std_menu(m, "LoadMenuIndirectA");
    DestroyMenu(m);

    m = LoadMenuA(hi, "exmenu"); /* names are case-insensitive */
    CHK(m && GetMenuItemCount(m) == 2, "MENUEX loaded");
    if (m) {
        HMENU e = GetSubMenu(m, 0);
        CHK(e && GetMenuItemCount(e) == 4, "MENUEX popup items");
        MENUITEMINFOW mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        mi.fMask = MIIM_ID | MIIM_SUBMENU;
        CHK(GetMenuItemInfoW(m, 0, TRUE, &mi) && mi.wID == 200 && mi.hSubMenu == e, "MENUEX popup keeps its id %u", mi.wID);
        CHK(GetMenuDefaultItem(e, FALSE, 0) == 201, "MENUEX MFS_DEFAULT");
        mi.fMask = MIIM_FTYPE | MIIM_STATE;
        CHK(GetMenuItemInfoW(e, 1, TRUE, &mi) && (mi.fType & MFT_SEPARATOR), "MENUEX separator");
        CHK(GetMenuItemInfoW(e, 202, FALSE, &mi) && (mi.fType & MFT_RADIOCHECK) && (mi.fState & MFS_CHECKED), "MENUEX radio checked");
        CHK(GetMenuState(m, 203, MF_BYCOMMAND) & MF_GRAYED, "MENUEX grayed");
        WCHAR w[16];
        CHK(GetMenuStringW(m, 210, w, 16, MF_BYCOMMAND) == 5 && !wcscmp(w, L"&View"), "MENUEX caption");
        DestroyMenu(m);
    }
    SetLastError(0);
    CHK(!LoadMenuA(hi, MAKEINTRESOURCEA(999)) && GetLastError() == ERROR_RESOURCE_NAME_NOT_FOUND, "missing menu (err %lu)", GetLastError());

    /* a MENUEX template built in memory */
    static const WORD tpl[] = {
        1, 4, 0, 0,                           /* version 1, offset 4, help id */
        MFT_STRING, 0, 0, 0, 301, 0, 0x80, 'G', 'o', 0, /* type, state, id, resinfo (last), "Go" */
    };
    m = LoadMenuIndirectW(tpl);
    CHK(m && GetMenuItemCount(m) == 1 && GetMenuItemID(m, 0) == 301, "LoadMenuIndirectW MENUEX in memory");
    DestroyMenu(m);
    static const WORD bad[] = {7, 0, 0};
    CHK(!LoadMenuIndirectW(bad), "unknown template version rejected");
}

static void test_accel(HINSTANCE hi)
{
    HACCEL a = LoadAcceleratorsA(hi, MAKEINTRESOURCEA(100));
    CHK(a != NULL, "LoadAcceleratorsA");
    CHK(CopyAcceleratorTableA(a, NULL, 0) == 4, "CopyAcceleratorTable count");
    ACCEL t[8];
    memset(t, 0xcc, sizeof t);
    CHK(CopyAcceleratorTableW(a, t, 2) == 2 && t[2].cmd == 0xcccc, "copy limited to 2");
    CHK(CopyAcceleratorTableA(a, t, 8) == 4, "copy all");
    CHK(t[0].key == 'O' && t[0].cmd == 101 && t[0].fVirt == (FVIRTKEY | FCONTROL), "entry 0 key=%u cmd=%u virt=%#x", t[0].key, t[0].cmd, t[0].fVirt);
    CHK(t[2].key == 'a' && t[2].cmd == 103 && !(t[2].fVirt & FVIRTKEY), "character entry");
    CHK(t[3].fVirt == (FVIRTKEY | FSHIFT | FNOINVERT) && !(t[3].fVirt & 0x80), "last entry without the end bit (%#x)", t[3].fVirt);
    HACCEL b = LoadAcceleratorsW(hi, MAKEINTRESOURCEW(100));
    CHK(b && CopyAcceleratorTableW(b, NULL, 0) == 4, "LoadAcceleratorsW");
    DestroyAcceleratorTable(b);
    CHK(!LoadAcceleratorsA(hi, MAKEINTRESOURCEA(999)), "missing table");

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.lpszClassName = "AccelProbe";
    RegisterClassA(&wc);
    HMENU menu = LoadMenuA(hi, MAKEINTRESOURCEA(100));
    HWND w = CreateWindowA("AccelProbe", "accel", WS_OVERLAPPEDWINDOW, 0, 0, 200, 150, NULL, menu, hi, NULL);
    CHK(w && GetMenu(w) == menu, "window with the menu");
    MSG msg;
    memset(&msg, 0, sizeof msg);
    msg.hwnd = w;
    msg.message = WM_KEYDOWN;
    msg.wParam = 'O';
    cmd_count = 0;
    CHK(TranslateAcceleratorA(w, a, &msg) == 0 && cmd_count == 0, "Ctrl+O without Ctrl not translated");
    msg.message = WM_CHAR;
    msg.wParam = 'a';
    CHK(TranslateAcceleratorA(w, a, &msg) == 1 && cmd_count == 1 && last_cmd == (0x10000 | 103), "character accelerator -> WM_COMMAND %#x", last_cmd);
    msg.message = WM_KEYDOWN;
    msg.wParam = VK_F5;
    initmenu_count = 0;
    CHK(TranslateAcceleratorW(w, a, &msg) == 1 && cmd_count == 1 && initmenu_count == 1, "grayed menu command swallowed (cmds %d initmenu %d)", cmd_count, initmenu_count);
    EnableMenuItem(menu, 102, MF_BYCOMMAND | MF_ENABLED);
    CHK(TranslateAcceleratorW(w, a, &msg) == 1 && cmd_count == 2 && last_cmd == (0x10000 | 102), "enabled command sent");
    msg.message = WM_KEYUP;
    CHK(TranslateAcceleratorW(w, a, &msg) == 0, "WM_KEYUP not translated");
    msg.message = WM_KEYDOWN;
    msg.wParam = VK_F6;
    CHK(TranslateAcceleratorW(w, a, &msg) == 0, "Shift+F6 without Shift not translated");
    CHK(!TranslateAcceleratorW(w, NULL, &msg), "NULL table");

    ACCEL mine[2] = {{FVIRTKEY | FALT, VK_F2, 501}, {FVIRTKEY, VK_F3, 502}};
    HACCEL c = CreateAcceleratorTableA(mine, 2);
    CHK(c && CopyAcceleratorTableA(c, t, 8) == 2 && t[1].key == VK_F3 && t[1].cmd == 502, "CreateAcceleratorTableA");
    msg.wParam = VK_F3;
    CHK(TranslateAcceleratorA(w, c, &msg) == 1 && last_cmd == (0x10000 | 502), "created table translates");
    CHK(DestroyAcceleratorTable(c), "DestroyAcceleratorTable");
    CHK(!CreateAcceleratorTableW(mine, 0), "empty table rejected");
    DestroyWindow(w);
    DestroyAcceleratorTable(a);
}

int main(void)
{
    HINSTANCE hi = GetModuleHandleA(NULL);
    test_iteminfo();
    test_loadmenu(hi);
    test_accel(hi);
    printf("user32_menuinfo: %d failures\n", fails);
    return fails != 0;
}
