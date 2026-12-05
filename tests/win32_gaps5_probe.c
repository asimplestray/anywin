/* Win32 gaps closed in the fifth pass, checked on both architectures: OpenMutexW, GetUserDefaultUILanguage,
 * OpenFileMappingA, GetDateFormatA (size query, buffer), CopyFileExA, QueryFullProcessImageNameW (own process,
 * a child, native form, size rules), StrStrIA / StrStrW / PathIsURLA, CharLowerBuffW, GetGuiResources,
 * RegisterDeviceNotificationA, keybd_event, LoadKeyboardLayoutA / ActivateKeyboardLayout, LockWorkStation.
 * Prints "ok/FAIL <name>" and "done fails=N". */
#include <windows.h>
#include <dbt.h>
#include <shlwapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#ifndef GR_GDIOBJECTS
#define GR_GDIOBJECTS 0
#define GR_USEROBJECTS 1
#define GR_GDIOBJECTS_PEAK 2
#define GR_USEROBJECTS_PEAK 4
#endif
#ifndef PROCESS_NAME_NATIVE
#define PROCESS_NAME_NATIVE 1
#endif
#ifndef DEVICE_NOTIFY_WINDOW_HANDLE
#define DEVICE_NOTIFY_WINDOW_HANDLE 0
#endif

typedef DWORD(WINAPI *GetGuiResources_t)(HANDLE, DWORD);
typedef BOOL(WINAPI *QueryFPIN_t)(HANDLE, DWORD, WCHAR *, DWORD *);

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) /* the child only has to run; the parent queries its image name */
        return 0;
    setvbuf(stdout, NULL, _IONBF, 0);

    /* OpenMutexW */
    HANDLE m = CreateMutexW(NULL, FALSE, L"Local\\anywin_gaps5_mutex");
    CHECK("createmutexw", m != NULL);
    HANDLE om = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\anywin_gaps5_mutex");
    CHECK("openmutexw_found", om != NULL);
    if (om) CloseHandle(om);
    SetLastError(0);
    HANDLE missing = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\anywin_gaps5_no_such_mutex");
    CHECK("openmutexw_missing", missing == NULL && GetLastError() == ERROR_FILE_NOT_FOUND);
    if (m) CloseHandle(m);

    /* GetUserDefaultUILanguage */
    CHECK("getuserdefaultuilanguage", GetUserDefaultUILanguage() == 0x0409);

    /* OpenFileMappingA */
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, L"Local\\anywin_gaps5_map");
    HANDLE om2 = OpenFileMappingA(FILE_MAP_READ, FALSE, "Local\\anywin_gaps5_map");
    CHECK("openfilemappinga_found", map != NULL && om2 != NULL);
    if (om2) CloseHandle(om2);
    SetLastError(0);
    CHECK("openfilemappinga_missing", OpenFileMappingA(FILE_MAP_READ, FALSE, "Local\\anywin_gaps5_no_map") == NULL);
    if (map) CloseHandle(map);

    /* GetDateFormatA: size query counts the terminator, a short buffer fails, a full one is written */
    SYSTEMTIME st = {2024, 3, 2, 5, 0, 0, 0, 0};
    int need = GetDateFormatA(0x0409, 0, &st, "yyyy-MM-dd", NULL, 0);
    CHECK("getdateformata_size", need == 11);
    char date[32] = "";
    int got = GetDateFormatA(0x0409, 0, &st, "yyyy-MM-dd", date, (int)sizeof date);
    CHECK("getdateformata_text", got == 11 && strcmp(date, "2024-03-05") == 0);
    SetLastError(0);
    char small[4];
    CHECK("getdateformata_small", GetDateFormatA(0x0409, 0, &st, "yyyy-MM-dd", small, 4) == 0 &&
                                      GetLastError() == ERROR_INSUFFICIENT_BUFFER);

    /* CopyFileExA: copy, then FAIL_IF_EXISTS refuses */
    HANDLE f = CreateFileA("anywin_gaps5_src.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD wr = 0;
    WriteFile(f, "hello", 5, &wr, NULL);
    CloseHandle(f);
    CHECK("copyfileexa_copy", CopyFileExA("anywin_gaps5_src.txt", "anywin_gaps5_dst.txt", NULL, NULL, NULL, 0));
    char back[8] = "";
    f = CreateFileA("anywin_gaps5_dst.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD rd = 0;
    ReadFile(f, back, 5, &rd, NULL);
    CloseHandle(f);
    CHECK("copyfileexa_content", rd == 5 && memcmp(back, "hello", 5) == 0);
    SetLastError(0);
    CHECK("copyfileexa_fail_if_exists", !CopyFileExA("anywin_gaps5_src.txt", "anywin_gaps5_dst.txt", NULL, NULL,
                                                     NULL, COPY_FILE_FAIL_IF_EXISTS) && GetLastError() == ERROR_FILE_EXISTS);
    DeleteFileA("anywin_gaps5_src.txt");
    DeleteFileA("anywin_gaps5_dst.txt");

    /* QueryFullProcessImageNameW: the own process matches GetModuleFileNameW, sizes in characters */
    QueryFPIN_t qfpin = (QueryFPIN_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryFullProcessImageNameW");
    WCHAR modname[MAX_PATH * 2], qname[MAX_PATH * 2];
    DWORD modlen = GetModuleFileNameW(NULL, modname, MAX_PATH * 2);
    DWORD qsize = MAX_PATH * 2;
    CHECK("qfpin_own", qfpin && qfpin(GetCurrentProcess(), 0, qname, &qsize) && qsize == modlen &&
                           wcscmp(qname, modname) == 0);
    DWORD tiny = 1;
    SetLastError(0);
    CHECK("qfpin_small", qfpin && !qfpin(GetCurrentProcess(), 0, qname, &tiny) && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
    DWORD native = MAX_PATH * 2;
    CHECK("qfpin_native", qfpin && qfpin(GetCurrentProcess(), PROCESS_NAME_NATIVE, qname, &native) &&
                              wcsncmp(qname, L"\\Device\\HarddiskVolume", 22) == 0 && qname[22] >= L'0' && qname[22] <= L'9');
    DWORD bad = MAX_PATH;
    SetLastError(0);
    CHECK("qfpin_bad_flags", qfpin && !qfpin(GetCurrentProcess(), 2, qname, &bad) && GetLastError() == ERROR_INVALID_PARAMETER);
    HANDLE self = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
    DWORD sself = MAX_PATH * 2;
    CHECK("qfpin_opened_self", self && qfpin && qfpin(self, 0, qname, &sself) && wcscmp(qname, modname) == 0);
    if (self) CloseHandle(self);

    /* a child started with the program's own path: its image name is the program's name */
    char cmd[MAX_PATH * 2 + 16];
    char exe[MAX_PATH * 2];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    snprintf(cmd, sizeof cmd, "\"%s\" child", exe);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    BOOL started = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    CHECK("child_started", started);
    if (started) {
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD cs = MAX_PATH * 2;
        CHECK("qfpin_child_after_exit", qfpin && qfpin(pi.hProcess, 0, qname, &cs) && wcscmp(qname, modname) == 0);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    /* StrStrIA / StrStrW / PathIsURLA */
    const char *hw = "Hello World";
    const WCHAR *hww = L"Hello";
    CHECK("strstria_found", StrStrIA(hw, "WORLD") == hw + 6);
    CHECK("strstria_null", StrStrIA(NULL, "x") == NULL && StrStrIA("x", NULL) == NULL);
    const char *abc = "abc";
    CHECK("strstria_empty", StrStrIA(abc, "") == abc);
    CHECK("strstria_missing", StrStrIA("abc", "zz") == NULL);
    CHECK("strstrw_found", StrStrW(hww, L"ll") == hww + 2);
    CHECK("strstrw_case", StrStrW(hww, L"LL") == NULL);
    CHECK("strstrw_null", StrStrW(NULL, L"x") == NULL);
    CHECK("pathisurla_http", PathIsURLA("http://example.com/x") != FALSE);
    CHECK("pathisurla_mailto", PathIsURLA("mailto:someone") != FALSE);
    CHECK("pathisurla_drive", PathIsURLA("C:\\dir\\file") == FALSE);
    CHECK("pathisurla_plain", PathIsURLA("file.txt") == FALSE && PathIsURLA(NULL) == FALSE);

    /* CharLowerBuffW: in place, the length is the count; a zero length processes nothing */
    WCHAR cl[] = L"HeLLO World";
    CHECK("charlowerbuffw_count", CharLowerBuffW(cl, 11) == 11 && wcscmp(cl, L"hello world") == 0);
    WCHAR part[] = L"ABCD";
    CHECK("charlowerbuffw_partial", CharLowerBuffW(part, 2) == 2 && wcscmp(part, L"abCD") == 0);
    CHECK("charlowerbuffw_zero", CharLowerBuffW(part, 0) == 0);

    /* GetGuiResources: GDI objects follow pens, USER objects follow menus; flags are validated */
    GetGuiResources_t ggr = (GetGuiResources_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetGuiResources");
    CHECK("getguiresources_present", ggr != NULL);
    if (ggr) {
        DWORD g0 = ggr(GetCurrentProcess(), GR_GDIOBJECTS);
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
        DWORD g1 = ggr(GetCurrentProcess(), GR_GDIOBJECTS);
        CHECK("gdi_count_follows_pen", pen && g1 == g0 + 1);
        DeleteObject(pen);
        CHECK("gdi_count_after_delete", ggr(GetCurrentProcess(), GR_GDIOBJECTS) == g0);
        DWORD gp = ggr(GetCurrentProcess(), GR_GDIOBJECTS_PEAK);
        CHECK("gdi_peak_is_high_water", gp >= g1 && gp >= g0);
        DWORD u0 = ggr(GetCurrentProcess(), GR_USEROBJECTS);
        HMENU menu = CreateMenu();
        CHECK("user_count_follows_menu", menu && ggr(GetCurrentProcess(), GR_USEROBJECTS) == u0 + 1);
        DestroyMenu(menu);
        CHECK("user_count_after_destroy", ggr(GetCurrentProcess(), GR_USEROBJECTS) == u0);
        CHECK("user_peak_is_high_water", ggr(GetCurrentProcess(), GR_USEROBJECTS_PEAK) >= u0 + 1);
        SetLastError(0);
        CHECK("getguiresources_bad_flags", ggr(GetCurrentProcess(), 3) == 0 && GetLastError() == ERROR_INVALID_PARAMETER);
    }

    /* RegisterDeviceNotificationA: a window-handle registration can be opened and closed */
    DEV_BROADCAST_DEVICEINTERFACE_A filter;
    memset(&filter, 0, sizeof filter);
    filter.dbcc_size = sizeof filter;
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    HDEVNOTIFY dn = RegisterDeviceNotificationA(GetDesktopWindow(), &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
    CHECK("registerdevicenotificationa", dn != NULL && UnregisterDeviceNotification(dn));

    /* keybd_event: a key down and up through SendInput (no display: the call must simply return) */
    keybd_event(VK_SHIFT, 0, 0, 0);
    keybd_event(VK_SHIFT, 0, KEYEVENTF_KEYUP, 0);
    CHECK("keybd_event_runs", 1);

    /* LoadKeyboardLayoutA / ActivateKeyboardLayout: one layout, en-US */
    HKL kl = LoadKeyboardLayoutA("00000409", 0);
    CHECK("loadkeyboardlayouta_us", (ULONG_PTR)kl == 0x04090409u);
    HKL prev = ActivateKeyboardLayout(kl, 0);
    CHECK("activatekeyboardlayout_returns_prev", (ULONG_PTR)prev == 0x04090409u);
    CHECK("activatekeyboardlayout_next", (ULONG_PTR)ActivateKeyboardLayout((HKL)(ULONG_PTR)1, 0) == 0x04090409u);
    CHECK("activatekeyboardlayout_prev", (ULONG_PTR)ActivateKeyboardLayout((HKL)(ULONG_PTR)0, 0) == 0x04090409u);
    SetLastError(0);
    CHECK("loadkeyboardlayouta_other", LoadKeyboardLayoutA("00000407", 0) == NULL && GetLastError() == ERROR_FILE_NOT_FOUND);
    SetLastError(0);
    CHECK("loadkeyboardlayouta_malformed", LoadKeyboardLayoutA("zz", 0) == NULL && GetLastError() == ERROR_INVALID_PARAMETER);
    SetLastError(0);
    CHECK("activatekeyboardlayout_unknown", ActivateKeyboardLayout((HKL)(ULONG_PTR)0x04070407u, 0) == NULL &&
                                                GetLastError() == ERROR_INVALID_PARAMETER);

    /* LockWorkStation: no session lock in a relinked program */
    SetLastError(0);
    CHECK("lockworkstation_not_supported", !LockWorkStation() && GetLastError() == ERROR_NOT_SUPPORTED);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
