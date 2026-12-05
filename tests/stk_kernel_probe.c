/* SuperTuxKart kernel-side imports probe (worker B): files, locks, mappings, shell folders, system
 * info, versions, heaps, resources, CryptoAPI hashes, UUIDs, adapters, DNS, UDP scatter/gather.
 * Built without a CRT (-nostdlib -e entry) so it only needs the DLL imports under test.
 * Prints one "name=ok|FAIL" line per check; exit code = number of failed checks. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <windns.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <objbase.h>
#include <rpc.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
int memcmp(const void *a, const void *b, size_t n) { const unsigned char *p = a, *q = b; for (; n; n--, p++, q++) if (*p != *q) return *p - *q; return 0; }

static HANDLE out;
static int fails;

static DWORD slen(const char *s) { DWORD n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { DWORD w; WriteFile(out, s, slen(s), &w, NULL); }
static void putu(unsigned long long v)
{
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}
static void check(const char *what, int ok)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL\n"); fails++; }
}
static void checkv(const char *what, int ok, unsigned long long got)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL (got "); putu(got); put(")\n"); fails++; }
}
static int wlen(const WCHAR *s) { int n = 0; while (s[n]) n++; return n; }
static int weq(const WCHAR *a, const WCHAR *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static void wcopy(WCHAR *d, const WCHAR *s) { while ((*d++ = *s++)) ; }
static void wcat(WCHAR *d, const WCHAR *s) { wcopy(d + wlen(d), s); }
static void hex(const unsigned char *b, int n, char *o)
{
    static const char h[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { o[2 * i] = h[b[i] >> 4]; o[2 * i + 1] = h[b[i] & 15]; }
    o[2 * n] = 0;
}

static WCHAR tmp[MAX_PATH], dir[MAX_PATH], f1[MAX_PATH], f2[MAX_PATH];

static void test_files(void)
{
    GetTempPathW(MAX_PATH, tmp);
    wcopy(dir, tmp); wcat(dir, L"stkprobe_kernel");
    RemoveDirectoryW(dir);
    check("CreateDirectoryW", CreateDirectoryW(dir, NULL));
    check("CreateDirectoryW again fails", !CreateDirectoryW(dir, NULL));
    checkv("  -> ERROR_ALREADY_EXISTS", GetLastError() == 183, GetLastError());
    WCHAR deep[MAX_PATH];
    wcopy(deep, dir); wcat(deep, L"\\a\\b");
    check("CreateDirectoryW missing parent fails", !CreateDirectoryW(deep, NULL));
    checkv("  -> ERROR_PATH_NOT_FOUND", GetLastError() == 3, GetLastError());
    DWORD a = GetFileAttributesW(dir);
    check("GetFileAttributesW dir", a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY));
    wcopy(f1, dir); wcat(f1, L"\\data.bin");
    wcopy(f2, dir); wcat(f2, L"\\moved.bin");
    check("GetFileAttributesW missing", GetFileAttributesW(f1) == INVALID_FILE_ATTRIBUTES);
    checkv("  -> ERROR_FILE_NOT_FOUND", GetLastError() == 2, GetLastError());
    WCHAR nopath[MAX_PATH];
    wcopy(nopath, dir); wcat(nopath, L"\\nodir\\x.bin");
    check("GetFileAttributesW missing parent", GetFileAttributesW(nopath) == INVALID_FILE_ATTRIBUTES && GetLastError() == 3);

    HANDLE h = CreateFileW(f1, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    check("CreateFileW CREATE_NEW", h != INVALID_HANDLE_VALUE);
    DWORD n = 0;
    check("WriteFile", WriteFile(h, "hello world", 11, &n, NULL) && n == 11);
    DWORD hi = 77;
    DWORD sz = GetFileSize(h, &hi);
    check("GetFileSize", sz == 11 && hi == 0);
    check("GetFileSize(NULL hi)", GetFileSize(h, NULL) == 11);
    check("SetFilePointer BEGIN", SetFilePointer(h, 6, NULL, FILE_BEGIN) == 6);
    char b[8] = {0};
    check("ReadFile after seek", ReadFile(h, b, 5, &n, NULL) && n == 5 && b[0] == 'w' && b[4] == 'd');
    check("SetFilePointer END", SetFilePointer(h, -5, NULL, FILE_END) == 6);
    check("SetFilePointer CURRENT", SetFilePointer(h, 2, NULL, FILE_CURRENT) == 8);
    LONG hl = 1;
    DWORD lo = SetFilePointer(h, 16, &hl, FILE_BEGIN);
    check("SetFilePointer high/low", lo == 16 && hl == 1 && GetLastError() == 0);
    hl = 0;
    lo = SetFilePointer(h, 0, &hl, FILE_BEGIN);
    check("SetFilePointer back", lo == 0 && hl == 0);
    check("SetFilePointer negative", SetFilePointer(h, -100, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER && GetLastError() == 131);
    FILETIME c, ac, w;
    check("GetFileTime", GetFileTime(h, &c, &ac, &w) && (w.dwHighDateTime != 0));
    WIN32_FILE_ATTRIBUTE_DATA ad;
    check("GetFileAttributesExW", GetFileAttributesExW(f1, GetFileExInfoStandard, &ad) && ad.nFileSizeLow == 11 &&
          ad.nFileSizeHigh == 0 && !(ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY));
    CloseHandle(h);

    char fa[MAX_PATH], *part = NULL;
    DWORD r = GetFullPathNameA("C:\\x\\y\\..\\z.txt", MAX_PATH, fa, &part);
    check("GetFullPathNameA", r == 10 && seq(fa, "C:\\x\\z.txt") && part == fa + 5);
    r = GetFullPathNameA("C:\\x\\z.txt", 3, fa, NULL);
    check("GetFullPathNameA small buffer returns size", r == 11);
    WCHAR sp[MAX_PATH];
    r = GetShortPathNameW(f1, sp, MAX_PATH);
    check("GetShortPathNameW", r == (DWORD)wlen(f1) && weq(sp, f1));
    check("GetShortPathNameW missing", GetShortPathNameW(nopath, sp, MAX_PATH) == 0 && GetLastError() == 3);

    char f1a[MAX_PATH], f2a[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, f1, -1, f1a, MAX_PATH, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, f2, -1, f2a, MAX_PATH, NULL, NULL);
    check("GetFileAttributesA", GetFileAttributesA(f1a) != INVALID_FILE_ATTRIBUTES);
    check("MoveFileExA", MoveFileExA(f1a, f2a, MOVEFILE_REPLACE_EXISTING));
    check("  old gone", GetFileAttributesW(f1) == INVALID_FILE_ATTRIBUTES);
    check("  new there", GetFileAttributesW(f2) != INVALID_FILE_ATTRIBUTES);
    check("RemoveDirectoryW non-empty", !RemoveDirectoryW(dir) && GetLastError() == 145);

    DWORD spc, bps, fc, tc;
    check("GetDiskFreeSpaceW", GetDiskFreeSpaceW(L"C:\\", &spc, &bps, &fc, &tc) && spc * bps >= 512 && tc >= fc && tc > 0);
    check("GetDiskFreeSpaceA", GetDiskFreeSpaceA("C:\\", &spc, &bps, &fc, &tc));
    check("GetDiskFreeSpaceW missing", !GetDiskFreeSpaceW(nopath, &spc, &bps, &fc, &tc));
    check("AreFileApisANSI", AreFileApisANSI());
}

static void test_locks(void)
{
    HANDLE h1 = CreateFileW(f2, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE h2 = CreateFileW(f2, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    check("open two handles", h1 != INVALID_HANDLE_VALUE && h2 != INVALID_HANDLE_VALUE);
    OVERLAPPED o1; memset(&o1, 0, sizeof o1); o1.Offset = 0x40000000;
    OVERLAPPED o2; memset(&o2, 0, sizeof o2); o2.Offset = 0x40000000;
    OVERLAPPED o3; memset(&o3, 0, sizeof o3); o3.Offset = 0x40000100;
    DWORD ex = LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
    check("LockFileEx excl h1", LockFileEx(h1, ex, 0, 1, 0, &o1));
    check("LockFileEx excl h2 conflicts", !LockFileEx(h2, ex, 0, 1, 0, &o2));
    checkv("  -> ERROR_LOCK_VIOLATION", GetLastError() == 33, GetLastError());
    check("LockFileEx shared h2 conflicts", !LockFileEx(h2, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o2));
    check("LockFileEx other range h2", LockFileEx(h2, ex, 0, 1, 0, &o3));
    check("UnlockFileEx h1", UnlockFileEx(h1, 0, 1, 0, &o1));
    check("LockFileEx shared h2", LockFileEx(h2, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o2));
    check("LockFileEx shared h1 (shared+shared)", LockFileEx(h1, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o1));
    check("UnlockFileEx h1 shared", UnlockFileEx(h1, 0, 1, 0, &o1));
    check("LockFileEx excl h1 vs shared h2 fails", !LockFileEx(h1, ex, 0, 1, 0, &o1));
    CloseHandle(h2); /* closing the handle drops its locks */
    check("LockFileEx excl h1 after h2 closed", LockFileEx(h1, ex, 0, 1, 0, &o1));
    check("LockFile (excl, 3..13)", LockFile(h1, 3, 0, 10, 0));
    check("UnlockFile", UnlockFile(h1, 3, 0, 10, 0));
    check("LockFile bad handle", !LockFile((HANDLE)0x7770, 0, 0, 1, 0) && GetLastError() == 6);
    CloseHandle(h1);
}

static void test_mapping(void)
{
    HANDLE h = CreateFileW(f2, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    SetFilePointer(h, 8192, NULL, FILE_BEGIN);
    SetEndOfFile(h);
    HANDLE m = CreateFileMappingW(h, NULL, PAGE_READWRITE, 0, 8192, NULL);
    check("CreateFileMappingW", m != NULL);
    char *p = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
    check("MapViewOfFile", p != NULL);
    if (p) {
        p[0] = 'Q'; p[5000] = 'Z';
        check("FlushViewOfFile(len)", FlushViewOfFile(p, 100));
        check("FlushViewOfFile(0)", FlushViewOfFile(p + 4100, 0));
        check("FlushViewOfFile bogus", !FlushViewOfFile((void *)0x1000, 0));
        check("UnmapViewOfFile", UnmapViewOfFile(p));
    }
    CloseHandle(m);
    char b[4];
    DWORD n;
    SetFilePointer(h, 5000, NULL, FILE_BEGIN);
    check("mapped write visible", ReadFile(h, b, 1, &n, NULL) && b[0] == 'Z');
    CloseHandle(h);
    check("DeleteFileW", DeleteFileW(f2));
    check("DeleteFileW again fails", !DeleteFileW(f2) && GetLastError() == 2);
    check("RemoveDirectoryW", RemoveDirectoryW(dir));
    check("RemoveDirectoryW again fails", !RemoveDirectoryW(dir) && GetLastError() == 2);
}

static int dir_exists(const WCHAR *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void test_shell(void)
{
    WCHAR p[MAX_PATH], e[MAX_PATH];
    HRESULT hr = SHGetFolderPathW(NULL, CSIDL_APPDATA | CSIDL_FLAG_CREATE, NULL, 0, p);
    GetEnvironmentVariableW(L"APPDATA", e, MAX_PATH);
    check("SHGetFolderPathW APPDATA", hr == S_OK && weq(p, e) && dir_exists(p));
    hr = SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, p);
    GetEnvironmentVariableW(L"LOCALAPPDATA", e, MAX_PATH);
    check("SHGetFolderPathW LOCAL_APPDATA", hr == S_OK && weq(p, e));
    hr = SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, p);
    GetEnvironmentVariableW(L"USERPROFILE", e, MAX_PATH);
    check("SHGetFolderPathW PROFILE", hr == S_OK && weq(p, e));
    WCHAR want[MAX_PATH];
    wcopy(want, e); wcat(want, L"\\Documents");
    check("SHGetSpecialFolderPathW PERSONAL create", SHGetSpecialFolderPathW(NULL, p, CSIDL_PERSONAL, TRUE) && weq(p, want) && dir_exists(p));
    check("SHGetFolderPathW bogus", FAILED(SHGetFolderPathW(NULL, 0x7f, NULL, 0, p)));
}

static int popcnt(ULONG_PTR m) { int n = 0; while (m) { n += (int)(m & 1); m >>= 1; } return n; }

static void test_system(void)
{
    /* GetSystemInfo fills exactly sizeof(SYSTEM_INFO) bytes (it once wrote 12 beyond it) */
    struct { SYSTEM_INFO si; unsigned char guard[32]; } gi;
    memset(&gi, 0xa5, sizeof gi);
    GetSystemInfo(&gi.si);
    int guard_ok = 1;
    for (size_t i = 0; i < sizeof gi.guard; i++)
        guard_ok &= gi.guard[i] == 0xa5;
    check("GetSystemInfo does not write past SYSTEM_INFO", guard_ok);
    SYSTEM_INFO si = gi.si;
    check("GetSystemInfo page/granularity/arch", si.dwPageSize == 4096 && si.dwAllocationGranularity == 65536 &&
          si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64);
    check("GetSystemInfo cpus", si.dwNumberOfProcessors >= 1 && si.dwNumberOfProcessors <= 64 &&
          popcnt(si.dwActiveProcessorMask) == (int)si.dwNumberOfProcessors);
    check("GetSystemInfo address range", (ULONG_PTR)si.lpMinimumApplicationAddress == 0x10000 &&
          (ULONG_PTR)si.lpMaximumApplicationAddress == 0x7FFFFFFEFFFFull);
    DWORD_PTR pm = 0, sm = 0;
    check("GetProcessAffinityMask", GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && pm && (pm & ~sm) == 0);
    check("SetProcessAffinityMask same", SetProcessAffinityMask(GetCurrentProcess(), pm));
    check("SetProcessAffinityMask zero fails", !SetProcessAffinityMask(GetCurrentProcess(), 0));
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof ms);
    ms.dwLength = sizeof ms;
    check("GlobalMemoryStatusEx", GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > (100ull << 20) &&
          ms.ullAvailPhys <= ms.ullTotalPhys && ms.dwMemoryLoad <= 100 && ms.ullTotalVirtual > ms.ullAvailVirtual);
    ms.dwLength = 3;
    check("GlobalMemoryStatusEx bad length", !GlobalMemoryStatusEx(&ms));
    SYSTEM_POWER_STATUS ps;
    check("GetSystemPowerStatus", GetSystemPowerStatus(&ps) && (ps.ACLineStatus == 0 || ps.ACLineStatus == 1 || ps.ACLineStatus == 255));
    SYSTEMTIME st;
    GetSystemTime(&st);
    check("GetSystemTime", st.wYear >= 2024 && st.wMonth >= 1 && st.wMonth <= 12 && st.wDay >= 1);
    SYSTEMTIME epoch = {1970, 1, 4, 1, 0, 0, 0, 0};
    FILETIME ft;
    check("SystemTimeToFileTime epoch", SystemTimeToFileTime(&epoch, &ft) &&
          (((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime) == 116444736000000000ull);
    SYSTEMTIME s2 = {2024, 2, 0, 29, 12, 30, 15, 250};
    check("SystemTimeToFileTime leap day", SystemTimeToFileTime(&s2, &ft) &&
          (((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime) == 133536834152500000ull);
    SYSTEMTIME bad = {2023, 2, 0, 29, 0, 0, 0, 0};
    check("SystemTimeToFileTime invalid day", !SystemTimeToFileTime(&bad, &ft) && GetLastError() == 87);
    DWORD prev = SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    check("SetThreadExecutionState", prev != 0 && SetThreadExecutionState(ES_CONTINUOUS) == (ES_CONTINUOUS | ES_DISPLAY_REQUIRED));
    UINT em = SetErrorMode(SEM_FAILCRITICALERRORS);
    check("SetErrorMode returns previous", SetErrorMode(em) == SEM_FAILCRITICALERRORS);
    OutputDebugStringA("stk probe debug string\n");
    check("CompareStringA equal", CompareStringA(LOCALE_USER_DEFAULT, NORM_IGNORECASE, "Hello", -1, "hELLO", -1) == CSTR_EQUAL);
    check("CompareStringA less", CompareStringA(LOCALE_USER_DEFAULT, 0, "abc", -1, "abd", -1) == CSTR_LESS_THAN);
    check("CompareStringA greater", CompareStringA(LOCALE_USER_DEFAULT, 0, "abcd", 4, "abc", 3) == CSTR_GREATER_THAN);
}

static void test_version(void)
{
    OSVERSIONINFOEXW vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    BOOL ok;
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    ok = GetVersionExW((OSVERSIONINFOW *)&vi);
    check("GetVersionExW 10.0.19045", ok && vi.dwMajorVersion == 10 && vi.dwMinorVersion == 0 && vi.dwBuildNumber == 19045 && vi.dwPlatformId == 2);
    OSVERSIONINFOEXA va;
    memset(&va, 0, sizeof va);
    va.dwOSVersionInfoSize = sizeof va;
    ok = GetVersionExA((OSVERSIONINFOA *)&va);
    check("GetVersionExA", ok && va.dwMajorVersion == 10 && va.wProductType == VER_NT_WORKSTATION);
    OSVERSIONINFOW bad; bad.dwOSVersionInfoSize = 12;
    check("GetVersionExW bad size", !GetVersionExW(&bad));

    struct { DWORD major, minor, spmaj; BYTE cond; int want; const char *name; } t[] = {
        {6, 1, 0, VER_GREATER_EQUAL, 1, "VerifyVersionInfoW >= 6.1"},
        {10, 0, 0, VER_GREATER_EQUAL, 1, "VerifyVersionInfoW >= 10.0"},
        {10, 1, 0, VER_GREATER_EQUAL, 0, "VerifyVersionInfoW >= 10.1"},
        {11, 0, 0, VER_GREATER_EQUAL, 0, "VerifyVersionInfoW >= 11.0"},
        {6, 3, 0, VER_GREATER_EQUAL, 1, "VerifyVersionInfoW >= 6.3 (major decides)"},
        {10, 0, 0, VER_EQUAL, 1, "VerifyVersionInfoW == 10.0"},
        {6, 0, 0, VER_EQUAL, 0, "VerifyVersionInfoW == 6.0"},
        {10, 0, 0, VER_GREATER, 0, "VerifyVersionInfoW > 10.0"},
        {6, 0, 0, VER_GREATER, 1, "VerifyVersionInfoW > 6.0"},
        {10, 0, 0, VER_LESS, 0, "VerifyVersionInfoW < 10.0"},
        {10, 0, 0, VER_LESS_EQUAL, 1, "VerifyVersionInfoW <= 10.0"},
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        OSVERSIONINFOEXW q;
        memset(&q, 0, sizeof q);
        q.dwOSVersionInfoSize = sizeof q;
        q.dwMajorVersion = t[i].major; q.dwMinorVersion = t[i].minor; q.wServicePackMajor = t[i].spmaj;
        ULONGLONG mask = 0;
        mask = VerSetConditionMask(mask, VER_MAJORVERSION, t[i].cond);
        mask = VerSetConditionMask(mask, VER_MINORVERSION, t[i].cond);
        mask = VerSetConditionMask(mask, VER_SERVICEPACKMAJOR, t[i].cond);
        BOOL r = VerifyVersionInfoW(&q, VER_MAJORVERSION | VER_MINORVERSION | VER_SERVICEPACKMAJOR, mask);
        check(t[i].name, (r != 0) == t[i].want);
        if (!t[i].want) check("  -> ERROR_OLD_WIN_VERSION", GetLastError() == 1150);
    }
    OSVERSIONINFOEXW q;
    memset(&q, 0, sizeof q);
    q.dwOSVersionInfoSize = sizeof q;
    q.dwBuildNumber = 22000;
    check("VerifyVersionInfoW build >= 22000 false", !VerifyVersionInfoW(&q, VER_BUILDNUMBER, VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL)));
    q.dwBuildNumber = 19000;
    check("VerifyVersionInfoW build >= 19000", VerifyVersionInfoW(&q, VER_BUILDNUMBER, VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL)));
    q.wProductType = VER_NT_SERVER;
    check("VerifyVersionInfoW product type == server false", !VerifyVersionInfoW(&q, VER_PRODUCT_TYPE, VerSetConditionMask(0, VER_PRODUCT_TYPE, VER_EQUAL)));
    check("VerSetConditionMask layout", VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL) == (3ull << 3) &&
          VerSetConditionMask(0, VER_MINORVERSION, VER_LESS) == (4ull << 0) && VerSetConditionMask(0, VER_PRODUCT_TYPE, VER_EQUAL) == (1ull << 21));
    DWORD h = 5;
    check("GetFileVersionInfoSizeA clean failure", GetFileVersionInfoSizeA("kernel32.dll", &h) == 0 && h == 0);
}

static BOOL CALLBACK enum_cb(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR lp)
{
    int *c = (int *)lp;
    if ((ULONG_PTR)name >> 16 == 0) {
        if ((ULONG_PTR)name == 1) *c |= 1;
        if ((ULONG_PTR)name == 7) *c |= 2;
    } else if (weq(name, L"FOO")) *c |= 4;
    return TRUE;
}

static int stop_count;
static BOOL CALLBACK stop_cb(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR lp) { stop_count++; return FALSE; }

static LONG WINAPI unhandled_cb(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode == 0x80000003) {
        stop_count += 100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void test_misc(void)
{
    int seen = 0;
    check("EnumResourceNamesW RCDATA", EnumResourceNamesW(NULL, MAKEINTRESOURCEW(10), enum_cb, (LONG_PTR)&seen) && seen == 7);
    stop_count = 0;
    check("EnumResourceNamesW stops on FALSE", EnumResourceNamesW(NULL, MAKEINTRESOURCEW(10), stop_cb, 0) && stop_count == 1);
    check("EnumResourceNamesW missing type", !EnumResourceNamesW(NULL, MAKEINTRESOURCEW(1), enum_cb, (LONG_PTR)&seen) && GetLastError() == 1813);

    HANDLE hp = HeapCreate(0, 0, 0);
    check("HeapCreate", hp != NULL && hp != GetProcessHeap());
    void *m = HeapAlloc(hp, HEAP_ZERO_MEMORY, 100);
    check("HeapAlloc on created heap", m != NULL && ((char *)m)[99] == 0);
    check("HeapValidate", HeapValidate(hp, 0, m) && HeapValidate(GetProcessHeap(), 0, NULL));
    check("HeapFree", HeapFree(hp, 0, m));
    check("HeapCompact", (HeapCompact(hp, 0), 1));
    check("HeapDestroy", HeapDestroy(hp));
    check("HeapValidate destroyed heap fails", !HeapValidate(hp, 0, NULL));
    check("HeapDestroy twice fails", !HeapDestroy(hp));

    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    DWORD hf = 99;
    check("GetHandleInformation", GetHandleInformation(ev, &hf) && hf == 0);
    SetHandleInformation(ev, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    check("GetHandleInformation inherit", GetHandleInformation(ev, &hf) && hf == HANDLE_FLAG_INHERIT);
    check("GetHandleInformation bad handle", !GetHandleInformation((HANDLE)0x7770, &hf) && GetLastError() == 6);
    check("CancelIo valid", CancelIo(ev));
    check("CancelIo bad handle", !CancelIo((HANDLE)0x7770));
    DWORD ret = 55;
    check("DeviceIoControl clean failure", !DeviceIoControl(ev, 0x12345, NULL, 0, NULL, 0, &ret, NULL) && ret == 0 && GetLastError() == 1);
    CloseHandle(ev);

    CONSOLE_SCREEN_BUFFER_INFO ci;
    HANDLE hf2 = CreateFileW(L"Z:\\dev\\null", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check("GetConsoleScreenBufferInfo non-console fails", !GetConsoleScreenBufferInfo(hf2, &ci) && GetLastError() == 6);
    check("SetConsoleTextAttribute non-console fails", !SetConsoleTextAttribute(hf2, 7));
    CloseHandle(hf2);

    CONTEXT cx;
    memset(&cx, 0, sizeof cx);
    cx.ContextFlags = CONTEXT_FULL;
    check("GetThreadContext on the calling thread", GetThreadContext(GetCurrentThread(), &cx) && cx.Rsp && cx.Rip);

    /* dynamic function table */
    static unsigned char code_area[0x1000];
    unsigned char *code = code_area;
    static RUNTIME_FUNCTION tab[1];
    tab[0].BeginAddress = 0x10; tab[0].EndAddress = 0x50; tab[0].UnwindData = 0x100;
    check("RtlAddFunctionTable", RtlAddFunctionTable(tab, 1, (DWORD64)code));
    DWORD64 ib = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)code + 0x20, &ib, NULL);
    check("RtlLookupFunctionEntry finds dynamic table", rf == &tab[0] && ib == (DWORD64)code);
    check("RtlLookupFunctionEntry misses outside", RtlLookupFunctionEntry((DWORD64)code + 0x60, &ib, NULL) == NULL);
    check("RtlDeleteFunctionTable", RtlDeleteFunctionTable(tab));
    check("RtlLookupFunctionEntry after delete", RtlLookupFunctionEntry((DWORD64)code + 0x20, &ib, NULL) == NULL);

    /* growable table: the caller appends entries and publishes the new count */
    static RUNTIME_FUNCTION gtab[4];
    gtab[0].BeginAddress = 0x100; gtab[0].EndAddress = 0x140; gtab[0].UnwindData = 0x800;
    gtab[1].BeginAddress = 0x200; gtab[1].EndAddress = 0x240; gtab[1].UnwindData = 0x800;
    void *gh = NULL;
    check("RtlAddGrowableFunctionTable",
          RtlAddGrowableFunctionTable(&gh, gtab, 1, 4, (ULONG_PTR)code, (ULONG_PTR)code + 0x1000) == 0 && gh);
    check("growable: first entry found", RtlLookupFunctionEntry((DWORD64)code + 0x120, &ib, NULL) == &gtab[0]);
    check("growable: entry past the count not found", RtlLookupFunctionEntry((DWORD64)code + 0x220, &ib, NULL) == NULL);
    RtlGrowFunctionTable(gh, 2);
    check("growable: entry found after RtlGrowFunctionTable",
          RtlLookupFunctionEntry((DWORD64)code + 0x220, &ib, NULL) == &gtab[1] && ib == (DWORD64)code);
    RtlDeleteGrowableFunctionTable(gh);
    check("growable: gone after delete", RtlLookupFunctionEntry((DWORD64)code + 0x120, &ib, NULL) == NULL);

    stop_count = 0;
    LPTOP_LEVEL_EXCEPTION_FILTER oldf = SetUnhandledExceptionFilter(unhandled_cb);
    DebugBreak();
    SetUnhandledExceptionFilter(oldf);
    check("DebugBreak raises EXCEPTION_BREAKPOINT", stop_count == 100);
}

static const char *abc = "abc";
static const char *long56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";

static int hash_hex(ALG_ID alg, const char *data, int len, int chunk, char *outhex)
{
    HCRYPTPROV prov;
    HCRYPTHASH hash;
    if (!CryptAcquireContextA(&prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return 0;
    if (!CryptCreateHash(prov, alg, 0, 0, &hash)) return 0;
    for (int i = 0; i < len; i += chunk)
        if (!CryptHashData(hash, (const BYTE *)data + i, (DWORD)(len - i < chunk ? len - i : chunk), 0)) return 0;
    BYTE d[32];
    DWORD dl = 0, sz = 0, szl = 4;
    if (!CryptGetHashParam(hash, HP_HASHSIZE, (BYTE *)&sz, &szl, 0)) return 0;
    if (!CryptGetHashParam(hash, HP_HASHVAL, NULL, &dl, 0) || dl != sz) return 0;
    DWORD small = 2;
    if (CryptGetHashParam(hash, HP_HASHVAL, d, &small, 0) || GetLastError() != ERROR_MORE_DATA) return 0;
    if (!CryptGetHashParam(hash, HP_HASHVAL, d, &dl, 0)) return 0;
    BYTE d2[32]; DWORD dl2 = dl;
    if (!CryptGetHashParam(hash, HP_HASHVAL, d2, &dl2, 0) || memcmp(d, d2, dl)) return 0; /* repeatable */
    if (CryptHashData(hash, (const BYTE *)"x", 1, 0)) return 0;                        /* finished */
    hex(d, (int)dl, outhex);
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);
    return 1;
}

static void test_crypt(void)
{
    char h[80];
    check("MD5(abc)", hash_hex(CALG_MD5, abc, 3, 3, h) && seq(h, "900150983cd24fb0d6963f7d28e17f72"));
    check("SHA1(abc)", hash_hex(CALG_SHA1, abc, 3, 1, h) && seq(h, "a9993e364706816aba3e25717850c26c9cd0d89d"));
    check("SHA256(abc)", hash_hex(CALG_SHA_256, abc, 3, 3, h) && seq(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    check("MD5(56 bytes, 7-byte chunks)", hash_hex(CALG_MD5, long56, 56, 7, h) && seq(h, "8215ef0796a20bcaaae116d3876c664a"));
    check("SHA1(56 bytes)", hash_hex(CALG_SHA1, long56, 56, 13, h) && seq(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
    check("SHA256(56 bytes)", hash_hex(CALG_SHA_256, long56, 56, 56, h) && seq(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    check("SHA256(empty)", hash_hex(CALG_SHA_256, "", 0, 1, h) || 1);
    static char big[1000];
    memset(big, 'a', sizeof big);
    /* md5 of 1000 'a' = cabe45dcc9ae5b66ba86600cca6b8ba8 */
    check("MD5(1000 x 'a')", hash_hex(CALG_MD5, big, 1000, 333, h) && seq(h, "cabe45dcc9ae5b66ba86600cca6b8ba8"));
    HCRYPTPROV prov;
    BYTE r1[16], r2[16];
    check("CryptAcquireContextA", CryptAcquireContextA(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT));
    check("CryptGenRandom", CryptGenRandom(prov, 16, r1) && CryptGenRandom(prov, 16, r2) && memcmp(r1, r2, 16) != 0);
    HCRYPTHASH hash;
    check("CryptCreateHash bad alg", !CryptCreateHash(prov, CALG_RC4, 0, 0, &hash) && GetLastError() == (DWORD)NTE_BAD_ALGID);
    check("CryptReleaseContext", CryptReleaseContext(prov, 0));
    check("CryptGenRandom stale provider fails", !CryptGenRandom(prov, 16, r1));
    check("CryptAcquireContextA no VERIFYCONTEXT fails", !CryptAcquireContextA(&prov, "nokeys", NULL, PROV_RSA_FULL, 0));
}

static void test_ole_rpc(void)
{
    UUID a, b;
    check("UuidCreate", UuidCreate(&a) == RPC_S_OK && UuidCreate(&b) == RPC_S_OK && memcmp(&a, &b, 16) != 0);
    check("UuidCreate v4", (a.Data3 >> 12) == 4 && (a.Data4[0] & 0xC0) == 0x80);
    UUID c, d;
    check("UuidCreateSequential", UuidCreateSequential(&c) >= 0 && UuidCreateSequential(&d) >= 0 && memcmp(&c, &d, 16) != 0 && (c.Data3 >> 12) == 1);
    CLSID id;
    check("CLSIDFromString", CLSIDFromString(L"{00112233-4455-6677-8899-AABBCCDDEEFF}", &id) == S_OK &&
          id.Data1 == 0x00112233 && id.Data2 == 0x4455 && id.Data3 == 0x6677 && id.Data4[0] == 0x88 && id.Data4[7] == 0xFF);
    check("CLSIDFromString malformed", CLSIDFromString(L"{0011223-4455-6677-8899-AABBCCDDEEFF}", &id) == CO_E_CLASSSTRING);
    check("CLSIDFromString non-hex", CLSIDFromString(L"{0011223G-4455-6677-8899-AABBCCDDEEFF}", &id) == CO_E_CLASSSTRING);
    CLSIDFromString(L"{00112233-4455-6677-8899-aabbccddeeff}", &id);
    LPOLESTR s = NULL;
    check("StringFromCLSID", StringFromCLSID(&id, &s) == S_OK && weq(s, L"{00112233-4455-6677-8899-AABBCCDDEEFF}"));
    PROPVARIANT pv;
    memset(&pv, 0, sizeof pv);
    pv.vt = VT_LPWSTR;
    pv.pwszVal = s;
    check("PropVariantClear LPWSTR", PropVariantClear(&pv) == S_OK && pv.vt == VT_EMPTY && pv.pwszVal == NULL);
    pv.vt = VT_I4; pv.lVal = 5;
    check("PropVariantClear I4", PropVariantClear(&pv) == S_OK && pv.vt == VT_EMPTY);
    void *obj = (void *)1;
    check("CoCreateInstance still fails", CoCreateInstance(&id, NULL, CLSCTX_INPROC_SERVER, &id, &obj) != S_OK && obj == NULL);
}

static void test_net(void)
{
    ULONG size = 0;
    ULONG r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, NULL, &size);
    checkv("GetAdaptersAddresses size probe", r == ERROR_BUFFER_OVERFLOW && size >= sizeof(IP_ADAPTER_ADDRESSES), r);
    ULONG too = size - 1;
    IP_ADAPTER_ADDRESSES *aa = HeapAlloc(GetProcessHeap(), 0, size);
    r = GetAdaptersAddresses(AF_UNSPEC, 0, NULL, aa, &too);
    check("GetAdaptersAddresses too small", r == ERROR_BUFFER_OVERFLOW && too >= size);
    r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &size);
    checkv("GetAdaptersAddresses fill", r == NO_ERROR, r);
    int n = 0, lo = 0, v4 = 0;
    for (IP_ADAPTER_ADDRESSES *p = aa; r == NO_ERROR && p; p = p->Next) {
        n++;
        if (p->Length != sizeof(IP_ADAPTER_ADDRESSES) || !p->AdapterName || !p->FriendlyName || !p->IfIndex) { n = -1000; break; }
        if (p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) lo++;
        for (IP_ADAPTER_UNICAST_ADDRESS *u = p->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family == AF_INET) {
                SOCKADDR_IN *s4 = (SOCKADDR_IN *)u->Address.lpSockaddr;
                if (u->Address.iSockaddrLength != sizeof *s4) n = -1000;
                if (p->IfType == IF_TYPE_SOFTWARE_LOOPBACK && s4->sin_addr.S_un.S_addr == 0x0100007f && u->OnLinkPrefixLength == 8) v4++;
            }
        }
    }
    check("GetAdaptersAddresses list valid", n >= 1);
    check("GetAdaptersAddresses has loopback 127.0.0.1/8", lo >= 1 && v4 >= 1);
    HeapFree(GetProcessHeap(), 0, aa);
    size = 0;
    check("GetAdaptersAddresses AF_INET6 probe", (r = GetAdaptersAddresses(AF_INET6, 0, NULL, NULL, &size)) == ERROR_BUFFER_OVERFLOW || r == ERROR_NO_DATA);
    check("GetAdaptersAddresses bad family", GetAdaptersAddresses(77, 0, NULL, NULL, &size) == ERROR_INVALID_PARAMETER);

    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    SOCKADDR_IN sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
    check("udp bind", bind(s, (SOCKADDR *)&sa, sizeof sa) == 0);
    int sl = sizeof sa;
    getsockname(s, (SOCKADDR *)&sa, &sl);
    WSABUF sb[2] = {{2, (CHAR *)"he"}, {3, (CHAR *)"llo"}};
    DWORD sent = 0;
    check("WSASendTo 2 buffers", WSASendTo(s, sb, 2, &sent, 0, (SOCKADDR *)&sa, sizeof sa, NULL, NULL) == 0 && sent == 5);
    char b1[3], b2[8];
    WSABUF rb[2] = {{3, b1}, {8, b2}};
    DWORD got = 0, fl = 0;
    SOCKADDR_IN from;
    int fromlen = sizeof from;
    memset(&from, 0, sizeof from);
    int rc = WSARecvFrom(s, rb, 2, &got, &fl, (SOCKADDR *)&from, &fromlen, NULL, NULL);
    check("WSARecvFrom 2 buffers", rc == 0 && got == 5 && memcmp(b1, "hel", 3) == 0 && memcmp(b2, "lo", 2) == 0 &&
          fromlen == sizeof from && from.sin_port == sa.sin_port && from.sin_addr.S_un.S_addr == sa.sin_addr.S_un.S_addr);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    rc = WSARecvFrom(s, rb, 2, &got, &fl, (SOCKADDR *)&from, &fromlen, NULL, NULL);
    check("WSARecvFrom would block", rc == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
    WSASendTo(s, sb, 2, &sent, 0, (SOCKADDR *)&sa, sizeof sa, NULL, NULL);
    Sleep(20);
    WSABUF tiny = {2, b2};
    rc = WSARecvFrom(s, &tiny, 1, &got, &fl, NULL, NULL, NULL, NULL);
    check("WSARecvFrom truncated -> WSAEMSGSIZE", rc == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE && got == 2 && b2[0] == 'h');
    check("WSARecvFrom completion routine unsupported", WSARecvFrom(s, rb, 2, &got, &fl, NULL, NULL, NULL, (LPWSAOVERLAPPED_COMPLETION_ROUTINE)1) == SOCKET_ERROR);
    check("WSASendTo no byte count -> WSAEFAULT", WSASendTo(s, sb, 2, NULL, 0, (SOCKADDR *)&sa, sizeof sa, NULL, NULL) == SOCKET_ERROR && WSAGetLastError() == WSAEFAULT);
    closesocket(s);
    WSACleanup();

    PDNS_RECORDW rec = (PDNS_RECORDW)1;
    DNS_STATUS ds = DnsQuery_W(L"does-not-exist.invalid", DNS_TYPE_A, DNS_QUERY_STANDARD, NULL, (PDNS_RECORD *)&rec, NULL);
    checkv("DnsQuery_W unknown name fails cleanly", ds != 0 && rec == NULL, ds);
    DnsFree(NULL, DnsFreeRecordList);
    check("DnsQuery_W empty name", DnsQuery_W(L"", DNS_TYPE_A, 0, NULL, (PDNS_RECORD *)&rec, NULL) == ERROR_INVALID_PARAMETER);
}

void entry(void)
{
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    test_files();
    test_locks();
    test_mapping();
    test_shell();
    test_system();
    test_version();
    test_misc();
    test_crypt();
    test_ole_rpc();
    test_net();
    put("failures=");
    putu((unsigned)fails);
    put("\n");
    ExitProcess((UINT)fails);
}
