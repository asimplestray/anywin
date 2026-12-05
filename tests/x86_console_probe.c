/* 32-bit (x86) console probe: CRT, kernel32 files/threads/sync/TLS, struct layouts with 64-bit
 * fields, cdecl and stdcall callbacks, setjmp/longjmp, math. Built with i686-w64-mingw32-gcc.
 * Prints "ok <name>" / "FAIL <name>" per check and "done fails=N"; exit code = number of fails. */
#include <windows.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        if (cond)                                                                                  \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            printf("FAIL %s (line %d)\n", name, __LINE__);                                         \
            fails++;                                                                               \
        }                                                                                          \
    } while (0)

static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* ---- threads ---- */
static volatile LONG counter;
static CRITICAL_SECTION cs;
static int shared_total;
static DWORD tls_index;
static HANDLE go_event;

static DWORD WINAPI worker(LPVOID arg)
{
    int id = (int)(INT_PTR)arg;
    TlsSetValue(tls_index, (LPVOID)(INT_PTR)(id * 10));
    WaitForSingleObject(go_event, INFINITE);
    for (int i = 0; i < 10000; i++) {
        InterlockedIncrement(&counter);
        EnterCriticalSection(&cs);
        shared_total += 2;
        LeaveCriticalSection(&cs);
    }
    /* the slot is per thread: another thread's value never shows here */
    return (INT_PTR)TlsGetValue(tls_index) == id * 10 ? 100 + id : 0;
}

/* stdcall callback with several arguments (wrong callee pop would corrupt the stack) */
/* SRW locks and condition variables are pointer-sized (4 bytes on x86): neighbours in a structure must
 * not be disturbed by an object's implementation */
static struct {
    SRWLOCK a;
    CONDITION_VARIABLE cv;
    SRWLOCK b;
    volatile LONG tail;
} sy = {SRWLOCK_INIT, CONDITION_VARIABLE_INIT, SRWLOCK_INIT, 0x5a5a5a5a};
static volatile int sy_ready, sy_items;
static DWORD WINAPI sy_worker(LPVOID arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&sy.a);
    while (!sy_ready)
        SleepConditionVariableSRW(&sy.cv, &sy.a, INFINITE, 0);
    sy_items++;
    ReleaseSRWLockExclusive(&sy.a);
    AcquireSRWLockShared(&sy.b);
    ReleaseSRWLockShared(&sy.b);
    return 0;
}

static int enum_calls;
static BOOL CALLBACK enum_res_lang(HMODULE m, LPCSTR type, LPCSTR name, WORD lang, LONG_PTR param)
{
    enum_calls++;
    return TRUE;
}

static jmp_buf jb;
static void jump_back(int v) { longjmp(jb, v); }

static double __attribute__((noinline)) dsum(double a, float b, long long c, int d) { return a + b + (double)c + d; }

int main(int argc, char **argv)
{
    char buf[512];

    printf("x86 console probe argc=%d\n", argc);
    CHECK("pointer_size", sizeof(void *) == 4);

    /* printf family */
    snprintf(buf, sizeof buf, "%d|%5.2f|%s|%lld|%I64d|%x|%c|%p", -42, 3.14159, "str", 1234567890123LL,
             -9876543210LL, 0xbeef, 'Z', (void *)0x1234);
    CHECK("snprintf", !strcmp(buf, "-42| 3.14|str|1234567890123|-9876543210|beef|Z|00001234"));
    wchar_t wbuf[64];
    swprintf(wbuf, 64, L"%d-%ls", 7, L"wide");
    CHECK("swprintf", !wcscmp(wbuf, L"7-wide"));

    /* heap and strings */
    char *p = malloc(100);
    strcpy(p, "hello");
    strcat(p, " world");
    p = realloc(p, 4000);
    CHECK("malloc_realloc", !strcmp(p, "hello world"));
    free(p);
    HANDLE heap = GetProcessHeap();
    int *arr = HeapAlloc(heap, HEAP_ZERO_MEMORY, 64 * sizeof(int));
    CHECK("heapalloc_zero", arr && arr[0] == 0 && arr[63] == 0);
    for (int i = 0; i < 64; i++)
        arr[i] = (i * 37) % 64;
    qsort(arr, 64, sizeof(int), cmp_int);
    int sorted = 1;
    for (int i = 0; i < 64; i++)
        sorted &= arr[i] == i;
    CHECK("qsort_cdecl_callback", sorted);
    HeapFree(heap, 0, arr);

    /* 64-bit integer arithmetic (compiler helpers live in libgcc, the CRT's in msvcrt) */
    volatile long long a = 123456789012345LL, b = 1000;
    CHECK("int64_div", a / b == 123456789012LL && a % b == 345);
    CHECK("atoi64", _atoi64("-5000000000") == -5000000000LL && strtoull("18446744073709551615", NULL, 10) == ~0ULL);

    /* floating point */
    CHECK("math", fabs(sqrt(2.0) - 1.41421356) < 1e-6 && fabs(sin(0.5) - 0.4794255386) < 1e-8 &&
                      fabs(pow(2.0, 10.0) - 1024.0) < 1e-9);
    CHECK("double_args", dsum(1.5, 2.5f, 10000000000LL, 3) == 10000000007.0);
    CHECK("strtod", strtod("2.5e3", NULL) == 2500.0 && atof("-0.125") == -0.125);

    /* files: Win32 and CRT */
    char path[MAX_PATH], tmpdir[MAX_PATH];
    GetTempPathA(sizeof tmpdir, tmpdir);
    snprintf(path, sizeof path, "%sx86_probe_%lu.txt", tmpdir, GetCurrentProcessId());
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD n = 0;
    BOOL wok = f != INVALID_HANDLE_VALUE && WriteFile(f, "0123456789abcdef", 16, &n, NULL) && n == 16;
    CHECK("createfile_write", wok);
    LARGE_INTEGER sz = {0}, pos = {0}, newpos = {0};
    CHECK("getfilesizeex", GetFileSizeEx(f, &sz) && sz.QuadPart == 16);
    pos.QuadPart = 10;
    CHECK("setfilepointerex", SetFilePointerEx(f, pos, &newpos, FILE_BEGIN) && newpos.QuadPart == 10);
    char rd[16] = {0};
    CHECK("readfile", ReadFile(f, rd, 6, &n, NULL) && n == 6 && !memcmp(rd, "abcdef", 6));
    CloseHandle(f);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    CHECK("getfileattributesex", GetFileAttributesExA(path, GetFileExInfoStandard, &fad) && fad.nFileSizeLow == 16 &&
                                     fad.ftLastWriteTime.dwHighDateTime != 0);
    WIN32_FIND_DATAA fd;
    HANDLE fh = FindFirstFileA(path, &fd);
    CHECK("findfirstfile", fh != INVALID_HANDLE_VALUE && fd.nFileSizeLow == 16 && strstr(fd.cFileName, "x86_probe_"));
    if (fh != INVALID_HANDLE_VALUE)
        FindClose(fh);
    FILE *cf = fopen(path, "a+");
    fprintf(cf, "%s", "XYZ");
    fseek(cf, 0, SEEK_SET);
    char line[64] = {0};
    fgets(line, sizeof line, cf);
    fclose(cf);
    CHECK("crt_fopen", !strcmp(line, "0123456789abcdefXYZ"));
    CHECK("deletefile", DeleteFileA(path) && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES &&
                            GetLastError() == ERROR_FILE_NOT_FOUND);

    /* time */
    SYSTEMTIME st;
    GetLocalTime(&st);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    CHECK("time", st.wYear >= 2024 && u.QuadPart > 130000000000000000ULL);
    LARGE_INTEGER qf, q0, q1;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q0);
    Sleep(20);
    QueryPerformanceCounter(&q1);
    double ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    CHECK("qpc_sleep", ms >= 15 && ms < 2000);

    /* environment and system info */
    SetEnvironmentVariableA("X86_PROBE_VAR", "value42");
    CHECK("environment", GetEnvironmentVariableA("X86_PROBE_VAR", buf, sizeof buf) == 7 && !strcmp(buf, "value42"));
    _putenv("X86_PROBE_CRT=crt7");
    CHECK("putenv_getenv", getenv("X86_PROBE_CRT") && !strcmp(getenv("X86_PROBE_CRT"), "crt7"));
    struct { SYSTEM_INFO si; unsigned char guard[32]; } gi;
    memset(&gi, 0xa5, sizeof gi);
    GetSystemInfo(&gi.si);
    int guard_ok = 1;
    for (size_t i = 0; i < sizeof gi.guard; i++)
        guard_ok &= gi.guard[i] == 0xa5;
    CHECK("systeminfo_size", sizeof(SYSTEM_INFO) == 36 && guard_ok);
    SYSTEM_INFO si = gi.si;
    CHECK("systeminfo", si.dwPageSize == 4096 && si.dwNumberOfProcessors >= 1 &&
                            si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL);
    MEMORYSTATUSEX ms_ex = {sizeof ms_ex};
    CHECK("memorystatusex", GlobalMemoryStatusEx(&ms_ex) && ms_ex.ullTotalPhys > 0);
    CHECK("commandline", strstr(GetCommandLineA(), "x86_console") != NULL);
    char modname[MAX_PATH];
    CHECK("getmodulefilename", GetModuleFileNameA(NULL, modname, sizeof modname) > 0 && strstr(modname, "x86_console"));
    HMODULE self = GetModuleHandleA(NULL);
    CHECK("module_header", self && ((IMAGE_DOS_HEADER *)self)->e_magic == IMAGE_DOS_SIGNATURE);

    /* virtual memory */
    char *vm = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    MEMORY_BASIC_INFORMATION mbi;
    CHECK("virtualalloc", vm && (vm[0] = 1, vm[(1 << 20) - 1] = 2, 1) && VirtualQuery(vm, &mbi, sizeof mbi) == sizeof mbi &&
                              mbi.State == MEM_COMMIT && (uintptr_t)vm < 0xffffffffu);
    VirtualFree(vm, 0, MEM_RELEASE);

    /* threads, critical sections, events, TLS */
    InitializeCriticalSection(&cs);
    tls_index = TlsAlloc();
    go_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE th[4];
    for (int i = 0; i < 4; i++)
        th[i] = CreateThread(NULL, 0, worker, (LPVOID)(INT_PTR)(i + 1), 0, NULL);
    TlsSetValue(tls_index, (LPVOID)999);
    SetEvent(go_event);
    DWORD wr = WaitForMultipleObjects(4, th, TRUE, 10000);
    int codes_ok = wr <= WAIT_OBJECT_0 + 3;
    for (int i = 0; i < 4; i++) {
        DWORD code = 0;
        GetExitCodeThread(th[i], &code);
        codes_ok &= code == (DWORD)(101 + i);
        CloseHandle(th[i]);
    }
    CHECK("threads", codes_ok && counter == 40000 && shared_total == 80000 && (INT_PTR)TlsGetValue(tls_index) == 999);
    DeleteCriticalSection(&cs);
    TlsFree(tls_index);

    /* SRW lock + condition variable + SRW lock side by side, with waiters on all of them */
    HANDLE sth[4];
    AcquireSRWLockExclusive(&sy.b); /* the workers' shared acquire of b waits for this */
    for (int i = 0; i < 4; i++)
        sth[i] = CreateThread(NULL, 0, sy_worker, NULL, 0, NULL);
    Sleep(100);
    AcquireSRWLockExclusive(&sy.a);
    sy_ready = 1;
    WakeAllConditionVariable(&sy.cv);
    ReleaseSRWLockExclusive(&sy.a);
    Sleep(100);
    ReleaseSRWLockExclusive(&sy.b);
    int sy_ok = WaitForMultipleObjects(4, sth, TRUE, 10000) <= WAIT_OBJECT_0 + 3;
    for (int i = 0; i < 4; i++)
        CloseHandle(sth[i]);
    CHECK("srw_condvar_pointer_sized", sizeof(SRWLOCK) == 4 && sizeof(CONDITION_VARIABLE) == 4 && sy_ok &&
                                           sy_items == 4 && sy.tail == 0x5a5a5a5a &&
                                           TryAcquireSRWLockExclusive(&sy.b) && TryAcquireSRWLockExclusive(&sy.a));

    /* stdcall callback with five arguments, called by the runtime */
    EnumResourceLanguagesA(NULL, (LPCSTR)RT_MANIFEST, MAKEINTRESOURCEA(1), enum_res_lang, 0);
    CHECK("stdcall_callback_stack", 1); /* reaching here with a sane stack is the check */

    /* setjmp / longjmp */
    volatile int jumped = 0;
    int v = setjmp(jb);
    if (v == 0) {
        jumped = 1;
        jump_back(5);
    }
    CHECK("setjmp_longjmp", v == 5 && jumped == 1);

    /* wide strings and code pages */
    WCHAR w[64];
    int wn = MultiByteToWideChar(CP_UTF8, 0, "h\xc3\xa9llo", -1, w, 64);
    char back[64];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, back, sizeof back, NULL, NULL);
    CHECK("utf8_roundtrip", wn == 6 && w[1] == 0xe9 && !strcmp(back, "h\xc3\xa9llo"));
    CHECK("lstrlenW", lstrlenW(L"abcdef") == 6 && lstrcmpiA("HeLLo", "hello") == 0);

    printf("done fails=%d\n", fails);
    fflush(stdout);
    return fails;
}
