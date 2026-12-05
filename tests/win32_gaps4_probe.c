/* kernel32 / msvcrt / ws2_32 / advapi32 gaps closed by the 32-bit stress tests, checked on both
 * architectures: QueueUserAPC with alertable waits, EnumResourceTypesA/W and EnumResourceNamesA,
 * the locale enumerations, GetSystemTimes, LocalSize, HeapWalk, GetShort/LongPathNameA,
 * fputws/fgetws, IIDFromString, "" inside quotes in a CreateProcess command line,
 * PEB.NumberOfProcessors, REG_MULTI_SZ padding, the WSADATA layout, WriteFile at OVERLAPPED.Offset,
 * CreateIoCompletionPort(file, NULL) and the struct layouts of overlapped I/O.
 * Prints "ok/FAIL <name>" and "done fails=N". */
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

static volatile LONG apc_hits;
static void WINAPI apc_fn(ULONG_PTR arg) { InterlockedAdd(&apc_hits, (LONG)arg); }
static DWORD WINAPI sleeper(void *arg)
{
    (void)arg;
    return SleepEx(INFINITE, TRUE); /* returns WAIT_IO_COMPLETION once an APC ran */
}

static int types_seen, rcdata_seen, names_seen, named_seen;
static BOOL CALLBACK type_cb(HMODULE m, LPSTR type, LONG_PTR lp)
{
    (void)m, (void)lp;
    types_seen++;
    rcdata_seen += type == RT_RCDATA;
    return TRUE;
}
static BOOL CALLBACK name_cb(HMODULE m, LPCSTR type, LPSTR name, LONG_PTR lp)
{
    (void)m, (void)type;
    names_seen++;
    if (!IS_INTRESOURCE(name) && !strcmp(name, "NAMEDRES"))
        named_seen++;
    return lp == 7;
}
static int locales, codepages, dates, times, cals;
static BOOL CALLBACK loc_cb(LPSTR s) { locales += !strcmp(s, "00000409"); return TRUE; }
static BOOL CALLBACK cp_cb(LPWSTR s) { codepages += !wcscmp(s, L"65001") || !wcscmp(s, L"1252"); return TRUE; }
static BOOL CALLBACK date_cb(LPSTR s, CALID c) { dates += c == 1 && strchr(s, 'y') != NULL; return TRUE; }
static BOOL CALLBACK time_cb(LPWSTR s) { times += wcschr(s, L's') == NULL; return TRUE; }
static BOOL CALLBACK cal_cb(LPSTR s) { cals += !strcmp(s, "January"); return TRUE; }

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "child")) /* CreateProcess quoting: the child checks its argv */
        return argc == 4 && !strcmp(argv[2], "a\"b") && !strcmp(argv[3], "\"q") ? 0 : 1;
    setvbuf(stdout, NULL, _IONBF, 0);

    /* QueueUserAPC: a thread in SleepEx(INFINITE, TRUE) wakes, runs the APCs in order, returns 192 */
    HANDLE t = CreateThread(NULL, 0, sleeper, NULL, 0, NULL);
    Sleep(100);
    CHECK("QueueUserAPC", QueueUserAPC(apc_fn, t, 5) && QueueUserAPC(apc_fn, t, 6));
    DWORD w = WaitForSingleObject(t, 5000), code = 0;
    GetExitCodeThread(t, &code);
    CHECK("alertable sleep runs the APCs", w == WAIT_OBJECT_0 && code == WAIT_IO_COMPLETION && apc_hits == 11);
    CloseHandle(t);
    QueueUserAPC(apc_fn, GetCurrentThread(), 100);
    CHECK("own thread: no APC outside an alertable wait", apc_hits == 11);
    HANDLE never = CreateEventA(NULL, TRUE, FALSE, NULL);
    CHECK("alertable wait returns WAIT_IO_COMPLETION", WaitForSingleObjectEx(never, 0, TRUE) == WAIT_IO_COMPLETION &&
                                                           apc_hits == 111);
    CHECK("non-alertable wait leaves APCs alone", QueueUserAPC(apc_fn, GetCurrentThread(), 1000) &&
                                                      WaitForSingleObject(never, 0) == WAIT_TIMEOUT && apc_hits == 111);
    CHECK("alertable sleep runs a pending APC at once", SleepEx(10000, TRUE) == WAIT_IO_COMPLETION && apc_hits == 1111);
    CloseHandle(never);

    /* resources */
    CHECK("EnumResourceTypesA", EnumResourceTypesA(NULL, type_cb, 0) && rcdata_seen == 1 && types_seen >= 2);
    CHECK("EnumResourceNamesA", EnumResourceNamesA(NULL, RT_RCDATA, name_cb, 7) && names_seen == 2 && named_seen == 1);

    /* locales */
    CHECK("EnumSystemLocalesA", EnumSystemLocalesA(loc_cb, LCID_INSTALLED) && locales == 1);
    CHECK("EnumSystemCodePagesW", EnumSystemCodePagesW(cp_cb, CP_INSTALLED) && codepages == 2);
    CHECK("EnumDateFormatsExA", EnumDateFormatsExA(date_cb, LOCALE_USER_DEFAULT, DATE_SHORTDATE) && dates >= 1);
    CHECK("EnumTimeFormatsW", EnumTimeFormatsW(time_cb, LOCALE_USER_DEFAULT, TIME_NOSECONDS) && times >= 1);
    CHECK("EnumCalendarInfoA", EnumCalendarInfoA(cal_cb, LOCALE_USER_DEFAULT, ENUM_ALL_CALENDARS, CAL_SMONTHNAME1) && cals == 1);

    /* system and memory */
    FILETIME idle, kern, user;
    CHECK("GetSystemTimes", GetSystemTimes(&idle, &kern, &user) && (kern.dwLowDateTime | kern.dwHighDateTime) &&
                                (user.dwLowDateTime | user.dwHighDateTime));
    HLOCAL l = LocalAlloc(LMEM_FIXED, 100);
    CHECK("LocalSize", l && LocalSize(l) >= 100);
    LocalFree(l);
    PROCESS_HEAP_ENTRY he = {0};
    CHECK("HeapWalk ends cleanly", !HeapWalk(GetProcessHeap(), &he) && GetLastError() == ERROR_NO_MORE_ITEMS);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    char *teb = (char *)NtCurrentTeb(); /* TEB.ProcessEnvironmentBlock at 0x60 (x64) / 0x30 (x86) */
#ifdef _WIN64
    DWORD peb_n = *(DWORD *)(*(char **)(teb + 0x60) + 0xb8);
#else
    DWORD peb_n = *(DWORD *)(*(char **)(teb + 0x30) + 0x64);
#endif
    CHECK("PEB.NumberOfProcessors", peb_n == si.dwNumberOfProcessors && peb_n >= 1);
    void *va = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK("VirtualAlloc below 2 GB (x86) / anywhere (x64)", va && (sizeof(void *) == 8 || (uintptr_t)va < 0x80000000u));
    VirtualFree(va, 0, MEM_RELEASE);

    /* Toolhelp: this process appears under the program's .exe name */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 pe = {sizeof pe};
    int self_named = 0;
    for (BOOL more = Process32First(snap, &pe); more; more = Process32Next(snap, &pe))
        if (pe.th32ProcessID == GetCurrentProcessId())
            self_named = !_stricmp(pe.szExeFile, "probe.exe");
    CloseHandle(snap);
    CHECK("Process32 names this process by its exe", self_named);

    /* paths and wide stdio */
    char sp[MAX_PATH], lp[MAX_PATH];
    FILE *f = fopen("gaps4_file.txt", "w");
    CHECK("fputws", f && fputws(L"héllo \U0001F600\n", f) >= 0);
    fclose(f);
    wchar_t wb[16] = {0};
    f = fopen("gaps4_file.txt", "r");
    CHECK("fgetws", f && fgetws(wb, 16, f) && !wcscmp(wb, L"héllo \U0001F600\n"));
    fclose(f);
    DWORD ns = GetShortPathNameA("gaps4_file.txt", sp, sizeof sp), nl = GetLongPathNameA("gaps4_file.txt", lp, sizeof lp);
    CHECK("GetShortPathNameA / GetLongPathNameA", ns && nl && strstr(sp, "gaps4_file.txt") && strstr(lp, "gaps4_file.txt"));
    CHECK("GetLongPathNameA size probe", GetLongPathNameA("gaps4_file.txt", NULL, 0) == nl + 1);

    /* overlapped I/O at offsets, and a completion port created with its first file */
    HANDLE h = CreateFileA("gaps4_file.txt", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    OVERLAPPED ov = {0};
    DWORD n = 0;
    ov.Offset = 4;
    BOOL wr = WriteFile(h, "XY", 2, &n, &ov);
    char rb[8] = {0};
    memset(&ov, 0, sizeof ov);
    ov.Offset = 4;
    BOOL rd = ReadFile(h, rb, 2, &n, &ov);
    CHECK("WriteFile / ReadFile at OVERLAPPED.Offset", wr && rd && n == 2 && !memcmp(rb, "XY", 2) && ov.InternalHigh == 2);
    HANDLE port = CreateIoCompletionPort(h, NULL, 42, 0);
    CHECK("CreateIoCompletionPort(file, NULL)", port != NULL);
    if (port)
        CloseHandle(port);
    CloseHandle(h);
    DeleteFileA("gaps4_file.txt");

    /* registry: nul padding after a REG_MULTI_SZ list is kept */
    HKEY k;
    const char multi[] = "one\0two\0\0"; /* 10 bytes: the list terminator and one byte of padding */
    DWORD need = 0, type = 0;
    RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\anywin-gaps4", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegSetValueExA(k, "multi", 0, REG_MULTI_SZ, (const BYTE *)multi, sizeof multi);
    LONG rq = RegQueryValueExA(k, "multi", NULL, &type, NULL, &need);
    CHECK("REG_MULTI_SZ keeps its size", rq == 0 && type == REG_MULTI_SZ && need == sizeof multi);
    RegCloseKey(k);
    RegDeleteKeyA(HKEY_CURRENT_USER, "Software\\anywin-gaps4");

    /* WSADATA layout (Win64 moves the counts and the vendor pointer before the strings) */
    WSADATA wd;
    CHECK("WSAStartup / WSADATA", WSAStartup(MAKEWORD(2, 2), &wd) == 0 && wd.wVersion == 0x0202 &&
                                      strstr(wd.szDescription, "Winsock") != NULL);
    WSACleanup();

    /* IIDFromString */
    IID iid;
    CHECK("IIDFromString", IIDFromString(L"{00000000-0000-0000-C000-000000000046}", &iid) == S_OK &&
                               IsEqualIID(&iid, &IID_IUnknown));

    /* CreateProcess: "" inside quotes is a literal quote */
    char cmd[MAX_PATH + 64], self[MAX_PATH];
    GetModuleFileNameA(NULL, self, sizeof self);
    snprintf(cmd, sizeof cmd, "\"%s\" child \"a\"\"b\" \"\"\"q\"", self);
    STARTUPINFOA sti = {sizeof sti};
    PROCESS_INFORMATION pi;
    DWORD cc = 99;
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &sti, &pi)) {
        WaitForSingleObject(pi.hProcess, 10000);
        GetExitCodeProcess(pi.hProcess, &cc);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CHECK("CreateProcess quoting", cc == 0);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
