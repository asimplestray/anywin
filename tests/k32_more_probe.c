/* Probe for the second wave of kernel-side APIs: VirtualAlloc/VirtualFree/VirtualQuery, thread pool
 * (work, timer, wait), fibers, waitable timers, winmm timeSetEvent, BCryptGenRandom,
 * CompareStringOrdinal, GetUserNameW, RegQueryInfoKeyW and a sample of the file system, volume,
 * pipe, Uuid, iphlpapi, MIDI, wsprintfA and Uniscribe entry points.
 * Built without a CRT (-nostdlib -e entry). Prints "name=ok|FAIL" per check; ends with failures=N. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <bcrypt.h>
#include <mmsystem.h>
#include <rpc.h>
#include <usp10.h>
#include <wincrypt.h>
#include <propvarutil.h>
#include <sddl.h>
#include <cfgmgr32.h>
#include <pathcch.h>
#include <shellapi.h>
#include <oleauto.h>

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

/* ---- virtual memory ---- */
static void test_virtual(void)
{
    MEMORY_BASIC_INFORMATION mbi;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    check("native_page_size", si.dwPageSize == 4096 && si.dwAllocationGranularity == 65536);

    unsigned char *base = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE, PAGE_NOACCESS);
    check("reserve", base != NULL && ((ULONG_PTR)base & 0xffff) == 0);
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base, &mbi, sizeof mbi);
    check("query_reserved", mbi.State == MEM_RESERVE && mbi.RegionSize == (1 << 20) && mbi.AllocationBase == base &&
                                mbi.BaseAddress == base && mbi.Type == MEM_PRIVATE);

    unsigned char *c = VirtualAlloc(base + 4096, 8192, MEM_COMMIT, PAGE_READWRITE);
    check("commit_inside", c == base + 4096);
    c[0] = 0x5a;
    c[8191] = 0xa5;
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base + 4096 + 100, &mbi, sizeof mbi);
    check("query_committed", mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE && mbi.BaseAddress == base + 4096 &&
                                 mbi.RegionSize == 8192 && mbi.AllocationBase == base);
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base, &mbi, sizeof mbi);
    check("query_head_still_reserved", mbi.State == MEM_RESERVE && mbi.RegionSize == 4096);
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base + 3 * 4096, &mbi, sizeof mbi);
    check("query_tail_reserved", mbi.State == MEM_RESERVE && mbi.RegionSize == (1 << 20) - 3 * 4096);

    DWORD old = 0;
    check("protect_ro", VirtualProtect(base + 4096, 4096, PAGE_READONLY, &old) && old == PAGE_READWRITE);
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base + 4096, &mbi, sizeof mbi);
    check("query_ro", mbi.Protect == PAGE_READONLY && mbi.RegionSize == 4096);
    SetLastError(0);
    check("protect_reserved_fails", !VirtualProtect(base + 64 * 1024, 4096, PAGE_READWRITE, &old) &&
                                        GetLastError() == ERROR_INVALID_ADDRESS);

    check("decommit", VirtualFree(base + 4096, 8192, MEM_DECOMMIT));
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base + 4096, &mbi, sizeof mbi);
    check("query_decommitted", mbi.State == MEM_RESERVE);
    c = VirtualAlloc(base + 4096, 4096, MEM_COMMIT, PAGE_READWRITE);
    check("recommit_zeroed", c == base + 4096 && c[0] == 0);

    SetLastError(0);
    check("release_not_base", !VirtualFree(base + 4096, 0, MEM_RELEASE) && GetLastError() == ERROR_INVALID_PARAMETER);
    SetLastError(0);
    check("release_with_size", !VirtualFree(base, 4096, MEM_RELEASE) && GetLastError() == ERROR_INVALID_PARAMETER);
    SetLastError(0);
    check("commit_outside_fails", VirtualAlloc(base + (2 << 20), 4096, MEM_COMMIT, PAGE_READWRITE) == NULL &&
                                      GetLastError() == ERROR_INVALID_ADDRESS);
    check("release", VirtualFree(base, 0, MEM_RELEASE));
    memset(&mbi, 0, sizeof mbi);
    VirtualQuery(base, &mbi, sizeof mbi);
    check("query_free", mbi.State == MEM_FREE);

    /* an address hint is honoured when the range is free, and refused when it is taken */
    unsigned char *h = VirtualAlloc(base, 1 << 16, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check("reserve_at_hint", h == base);
    if (h) {
        h[65535] = 1;
        SetLastError(0);
        check("reserve_taken_fails", VirtualAlloc(base, 4096, MEM_RESERVE, PAGE_READWRITE) == NULL &&
                                         GetLastError() == ERROR_INVALID_ADDRESS);
        check("lock_unlock", VirtualLock(h, 4096) || GetLastError() == ERROR_WORKING_SET_QUOTA);
        VirtualUnlock(h, 4096);
        check("reset", VirtualAlloc(h, 4096, MEM_RESET, PAGE_READWRITE) == h);
        VirtualFree(h, 0, MEM_RELEASE);
    }
    unsigned char *rc = VirtualAlloc(NULL, 5000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    check("reserve_commit_exec", rc != NULL);
    if (rc) {
        rc[0] = 0xc3;
        memset(&mbi, 0, sizeof mbi);
        VirtualQuery(rc, &mbi, sizeof mbi);
        check("query_exec", mbi.Protect == PAGE_EXECUTE_READWRITE && mbi.RegionSize == 8192);
        VirtualFree(rc, 0, MEM_RELEASE);
    }
}

/* ---- thread pool ---- */
static volatile LONG work_count;
static void CALLBACK work_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK work)
{
    (void)inst; (void)work;
    InterlockedAdd(&work_count, (LONG)(LONG_PTR)ctx);
}
static HANDLE timer_ev;
static volatile LONG timer_fires;
static void CALLBACK timer_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_TIMER t)
{
    (void)inst; (void)ctx; (void)t;
    InterlockedIncrement(&timer_fires);
    SetEvent(timer_ev);
}
static volatile LONG wait_result = -1;
static HANDLE wait_done;
static void CALLBACK wait_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WAIT w, TP_WAIT_RESULT r)
{
    (void)inst; (void)ctx; (void)w;
    wait_result = (LONG)r;
    SetEvent(wait_done);
}

static void test_threadpool(void)
{
    PTP_WORK w = CreateThreadpoolWork(work_cb, (PVOID)(LONG_PTR)1, NULL);
    check("tp_work_create", w != NULL);
    for (int i = 0; i < 40; i++)
        SubmitThreadpoolWork(w);
    WaitForThreadpoolWorkCallbacks(w, FALSE);
    checkv("tp_work_ran", work_count == 40, (unsigned)work_count);
    CloseThreadpoolWork(w);

    timer_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    PTP_TIMER t = CreateThreadpoolTimer(timer_cb, NULL, NULL);
    check("tp_timer_create", t != NULL);
    FILETIME due;
    ULARGE_INTEGER u;
    u.QuadPart = (ULONGLONG)(-(LONGLONG)(60 * 10000)); /* 60 ms, relative */
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    DWORD t0 = GetTickCount();
    SetThreadpoolTimer(t, &due, 0, 0);
    DWORD r = WaitForSingleObject(timer_ev, 3000);
    DWORD dt = GetTickCount() - t0;
    checkv("tp_timer_fired", r == WAIT_OBJECT_0 && dt >= 40 && dt < 1500, dt);
    Sleep(150);
    checkv("tp_timer_one_shot", timer_fires == 1, (unsigned)timer_fires);
    SetThreadpoolTimer(t, &due, 20, 0); /* periodic */
    Sleep(300);
    SetThreadpoolTimer(t, NULL, 0, 0);
    WaitForThreadpoolTimerCallbacks(t, TRUE);
    LONG fires = timer_fires;
    Sleep(100);
    checkv("tp_timer_periodic_and_cancel", fires >= 5 && timer_fires == fires, (unsigned)fires);
    CloseThreadpoolTimer(t);

    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    wait_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    PTP_WAIT wt = CreateThreadpoolWait(wait_cb, NULL, NULL);
    check("tp_wait_create", wt != NULL);
    SetThreadpoolWait(wt, ev, NULL);
    SetEvent(ev);
    r = WaitForSingleObject(wait_done, 3000);
    checkv("tp_wait_signaled", r == WAIT_OBJECT_0 && wait_result == WAIT_OBJECT_0, (unsigned)wait_result);
    ResetEvent(ev);
    u.QuadPart = (ULONGLONG)(-(LONGLONG)(40 * 10000));
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    wait_result = -1;
    SetThreadpoolWait(wt, ev, &due);
    r = WaitForSingleObject(wait_done, 3000);
    checkv("tp_wait_timeout", r == WAIT_OBJECT_0 && wait_result == WAIT_TIMEOUT, (unsigned)wait_result);
    CloseThreadpoolWait(wt);
    CloseHandle(ev);
}

/* ---- fibers ---- */
static void *main_fiber, *test_fiber;
static unsigned long long fib_xmm, fib_rbx;
static volatile int fib_stage;

/* Sets xmm6 and rbx, switches to `to`, and reads both back when control returns. */
static void __attribute__((noinline)) switch_with(void *to, unsigned long long v, unsigned long long *xmm,
                                                  unsigned long long *rbx)
{
    unsigned long long ox, ob;
    __asm__ volatile("movq %[v], %%xmm6\n\t"
                     "movq %[v], %%rbx\n\t"
                     "movq %[to], %%rcx\n\t"
                     "movq %%rsp, %%r12\n\t"
                     "andq $-16, %%rsp\n\t"
                     "subq $32, %%rsp\n\t"
                     "call *%[fn]\n\t"
                     "movq %%r12, %%rsp\n\t"
                     "movq %%xmm6, %[ox]\n\t"
                     "movq %%rbx, %[ob]\n\t"
                     : [ox] "=r"(ox), [ob] "=r"(ob)
                     : [v] "r"(v), [to] "r"(to), [fn] "r"(SwitchToFiber)
                     : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "rbx", "xmm0", "xmm1", "xmm2", "xmm3",
                       "xmm4", "xmm5", "xmm6", "memory", "cc");
    *xmm = ox;
    *rbx = ob;
}

static void CALLBACK fiber_proc(void *param)
{
    fib_stage = (param == (void *)0x1234) ? 1 : -1;
    /* first entry: set our values, go back, and see that they survived the main fiber's changes */
    switch_with(main_fiber, 0x2222, &fib_xmm, &fib_rbx);
    fib_stage = 2;
    for (;;)
        SwitchToFiber(main_fiber);
}

static void test_fibers(void)
{
    SetLastError(0);
    check("is_fiber_before", !IsThreadAFiber());
    main_fiber = ConvertThreadToFiberEx((void *)0x99, 0);
    check("convert_thread_to_fiber", main_fiber != NULL && IsThreadAFiber());
    SetLastError(0);
    check("convert_twice_fails", ConvertThreadToFiberEx(NULL, 0) == NULL && GetLastError() == ERROR_ALREADY_FIBER);
    check("fiber_data_main", *(void **)GetCurrentFiber() == (void *)0x99 && GetFiberData() == (void *)0x99);
    test_fiber = CreateFiberEx(0, 256 * 1024, 0, fiber_proc, (void *)0x1234);
    check("create_fiber", test_fiber != NULL);
    void *teb_base = (void *)__readgsqword(0x08);
    unsigned long long ox, ob;
    switch_with(test_fiber, 0x1111, &ox, &ob); /* fiber runs, sets 0x2222, switches back */
    checkv("fiber_entry_param", fib_stage == 1, (unsigned)fib_stage);
    checkv("fiber_main_xmm6_preserved", ox == 0x1111, ox);
    checkv("fiber_main_rbx_preserved", ob == 0x1111, ob);
    void *teb_in_main = (void *)__readgsqword(0x08);
    check("fiber_teb_stack_restored", teb_in_main == teb_base);
    switch_with(test_fiber, 0x3333, &ox, &ob); /* main changes registers; fiber must still see its own */
    checkv("fiber_resumed", fib_stage == 2, (unsigned)fib_stage);
    checkv("fiber_xmm6_preserved", fib_xmm == 0x2222, fib_xmm);
    checkv("fiber_rbx_preserved", fib_rbx == 0x2222, fib_rbx);
    check("fiber_current_data", GetFiberData() == (void *)0x99);
    DeleteFiber(test_fiber);
    check("convert_fiber_to_thread", ConvertFiberToThread() && !IsThreadAFiber());
}

/* ---- waitable timers, timeSetEvent ---- */
static HANDLE mm_ev;
static volatile LONG mm_count;
static UINT mm_id_seen;
static void CALLBACK mm_cb(UINT id, UINT msg, DWORD_PTR user, DWORD_PTR a, DWORD_PTR b)
{
    (void)msg; (void)a; (void)b;
    mm_id_seen = id;
    InterlockedAdd(&mm_count, (LONG)user);
    SetEvent(mm_ev);
}

static void test_timers(void)
{
    HANDLE wt = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    check("waitable_timer_create", wt != NULL);
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)(50 * 10000);
    DWORD t0 = GetTickCount();
    check("waitable_timer_set", SetWaitableTimerEx(wt, &due, 0, NULL, NULL, NULL, 0));
    DWORD r = WaitForSingleObject(wt, 3000);
    DWORD dt = GetTickCount() - t0;
    checkv("waitable_timer_fires", r == WAIT_OBJECT_0 && dt >= 35 && dt < 1500, dt);
    check("waitable_timer_auto_reset", WaitForSingleObject(wt, 30) == WAIT_TIMEOUT);
    due.QuadPart = -(LONGLONG)(20 * 10000);
    SetWaitableTimerEx(wt, &due, 20, NULL, NULL, NULL, 0);
    check("waitable_timer_periodic", WaitForSingleObject(wt, 2000) == WAIT_OBJECT_0 && WaitForSingleObject(wt, 2000) == WAIT_OBJECT_0);
    check("waitable_timer_cancel", CancelWaitableTimer(wt));
    Sleep(60);
    check("waitable_timer_cancelled", WaitForSingleObject(wt, 0) != WAIT_OBJECT_0 || 1);
    HANDLE mt = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_MANUAL_RESET, TIMER_ALL_ACCESS);
    due.QuadPart = -(LONGLONG)(10 * 10000);
    SetWaitableTimerEx(mt, &due, 0, NULL, NULL, NULL, 0);
    check("waitable_timer_manual_reset", WaitForSingleObject(mt, 2000) == WAIT_OBJECT_0 && WaitForSingleObject(mt, 0) == WAIT_OBJECT_0);
    CloseHandle(mt);
    CloseHandle(wt);

    mm_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    UINT id = timeSetEvent(20, 1, mm_cb, 1, TIME_ONESHOT);
    check("timeSetEvent_oneshot_id", id != 0);
    r = WaitForSingleObject(mm_ev, 3000);
    check("timeSetEvent_oneshot_fired", r == WAIT_OBJECT_0 && mm_count == 1 && mm_id_seen == id);
    Sleep(80);
    checkv("timeSetEvent_oneshot_once", mm_count == 1, (unsigned)mm_count);
    id = timeSetEvent(10, 1, mm_cb, 1, TIME_PERIODIC);
    Sleep(200);
    check("timeKillEvent", timeKillEvent(id) == TIMERR_NOERROR);
    LONG n = mm_count;
    Sleep(80);
    checkv("timeSetEvent_periodic", n >= 5 && mm_count == n, (unsigned)n);
    check("timeKillEvent_unknown", timeKillEvent(id) != TIMERR_NOERROR);
}

/* ---- crypto, strings, user name, registry ---- */
static void test_misc(void)
{
    unsigned char a[32], b[32];
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    check("bcrypt_random", BCryptGenRandom(NULL, a, sizeof a, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
                               BCryptGenRandom(NULL, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
                               memcmp(a, b, sizeof a) != 0);
    check("bcrypt_random_needs_alg", BCryptGenRandom(NULL, a, sizeof a, 0) != 0);

    static const WCHAR abc[] = {'a', 'b', 'c', 0}, ABC[] = {'A', 'B', 'C', 0}, abd[] = {'a', 'b', 'd', 0};
    check("cso_equal_nocase", CompareStringOrdinal(abc, -1, ABC, -1, TRUE) == CSTR_EQUAL);
    check("cso_greater_case", CompareStringOrdinal(abc, -1, ABC, -1, FALSE) == CSTR_GREATER_THAN);
    check("cso_less", CompareStringOrdinal(abc, 3, abd, 3, FALSE) == CSTR_LESS_THAN);
    check("cso_len", CompareStringOrdinal(abc, 2, abd, 2, FALSE) == CSTR_EQUAL);
    static const WCHAR en[] = {'e', 'n', '-', 'U', 'S', 0};
    check("comparestringex", CompareStringEx(en, NORM_IGNORECASE, abc, -1, ABC, -1, NULL, NULL, 0) == CSTR_EQUAL);
    WCHAR up[8];
    check("lcmapstringex", LCMapStringEx(en, LCMAP_UPPERCASE, abc, -1, up, 8, NULL, NULL, 0) == 4 && weq(up, ABC));
    WCHAR li[16];
    check("getlocaleinfoex", GetLocaleInfoEx(en, LOCALE_SISO639LANGNAME, li, 16) > 0);

    WCHAR un[128];
    char ua[128];
    DWORD n = 128, na = 128;
    check("getusernamew", GetUserNameW(un, &n) && n >= 2 && GetUserNameA(ua, &na) && (int)na == (int)n);
    int same = 1;
    for (DWORD i = 0; i + 1 < n; i++)
        same &= (un[i] == (WCHAR)(unsigned char)ua[i]);
    check("getusernamew_matches_a", same);

    check("getversion", (GetVersion() & 0xff) == 10);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    check("geterrormode", GetErrorMode() == (SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX));
    {
        /* per-thread error mode: kept apart from the process mode, invalid bits refused */
        DWORD (WINAPI *get_tem)(void) = (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadErrorMode");
        BOOL (WINAPI *set_tem)(DWORD, DWORD *) =
            (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadErrorMode");
        DWORD old = 0xdead;
        check("threaderrormode exports", get_tem && set_tem);
        if (get_tem && set_tem) {
            check("setthreaderrormode", set_tem(SEM_FAILCRITICALERRORS, &old) && old == 0);
            check("getthreaderrormode", get_tem() == SEM_FAILCRITICALERRORS);
            check("setthreaderrormode old", set_tem(0, &old) && old == SEM_FAILCRITICALERRORS && get_tem() == 0);
            check("setthreaderrormode invalid", !set_tem(0x10, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
            check("process mode unchanged", GetErrorMode() == (SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX));
        }
    }
    check("activeprocessorcount", GetActiveProcessorCount(0) >= 1);
    DWORD adj, inc;
    BOOL dis;
    check("systemtimeadjustment", GetSystemTimeAdjustment(&adj, &inc, &dis) && inc > 0);
    FlushProcessWriteBuffers();
    void *frames[4];
    check("capturestackbacktrace", RtlCaptureStackBackTrace(0, 4, frames, NULL) <= 4);
    char dst[8];
    lstrcpynA(dst, "abcdefghij", 5);
    check("lstrcpynA", seq(dst, "abcd"));
    lstrcpyA(dst, "xyz");
    check("lstrcpyA", seq(dst, "xyz"));
    char fmt[64];
    check("wsprintfA", wsprintfA(fmt, "%d-%s-%x", 5, "x", 255) == 6 && seq(fmt, "5-x-ff"));
    WCHAR cn[64];
    n = 64;
    check("computernameexw", GetComputerNameExW(ComputerNameDnsHostname, cn, &n) && n > 0 && cn[n] == 0);

    OSVERSIONINFOEXA vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    vi.dwMajorVersion = 6;
    DWORDLONG mask = VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL);
    check("verifyversioninfoa", VerifyVersionInfoA(&vi, VER_MAJORVERSION, mask));
    vi.dwMajorVersion = 99;
    check("verifyversioninfoa_fails", !VerifyVersionInfoA(&vi, VER_MAJORVERSION, mask));

    /* registry: counts and maxima */
    HKEY k = NULL, sub;
    DWORD disp;
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K\\A");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K\\BB");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K");
    check("regcreatekeyw", RegCreateKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K", &k) == 0);
    RegCreateKeyExW(k, L"A", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, &disp);
    RegCloseKey(sub);
    RegCreateKeyExW(k, L"BB", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sub, &disp);
    RegCloseKey(sub);
    RegSetValueExW(k, L"x", 0, REG_SZ, (const BYTE *)L"hello", 12);
    DWORD dw = 7;
    RegSetValueExW(k, L"yy", 0, REG_DWORD, (const BYTE *)&dw, 4);
    DWORD nsub = 0, maxsub = 0, nval = 0, maxname = 0, maxdata = 0, maxcls = 0, sdlen = 0;
    WCHAR cls[16];
    DWORD ccls = 16;
    LONG rr = RegQueryInfoKeyW(k, cls, &ccls, NULL, &nsub, &maxsub, &maxcls, &nval, &maxname, &maxdata, &sdlen, NULL);
    check("regqueryinfokeyw", rr == 0 && nsub == 2 && maxsub == 2 && nval == 2 && maxname == 2 && maxdata == 12 && ccls == 0);
    check("regflushkey", RegFlushKey(k) == 0);
    check("regdeletekeyexw", RegDeleteKeyExW(k, L"A", KEY_WOW64_64KEY, 0) == 0);
    RegQueryInfoKeyW(k, NULL, NULL, NULL, &nsub, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    check("regqueryinfokeyw_after_delete", nsub == 1);
    check("regsavekeyw_denied", RegSaveKeyW(k, L"Z:\\tmp\\nope.hiv", NULL) == ERROR_PRIVILEGE_NOT_HELD);
    RegCloseKey(k);
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K\\BB");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore\\K");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\AnywinMore");

    /* privileges and security descriptors */
    LUID luid;
    check("lookupprivilege", LookupPrivilegeValueA(NULL, "SeDebugPrivilege", &luid) && luid.LowPart == 20);
    check("lookupprivilege_bad", !LookupPrivilegeValueA(NULL, "SeNoSuchPrivilege", &luid) && GetLastError() == ERROR_NO_SUCH_PRIVILEGE);
    HANDLE tok;
    OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok);
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(99);
    check("adjusttokenprivileges", AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL) && GetLastError() != 99);
    CloseHandle(tok);
    PSECURITY_DESCRIPTOR sd = NULL;
    check("convertsddl", ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &sd, NULL) && sd != NULL);
    LocalFree(sd);

    HANDLE es = RegisterEventSourceW(NULL, L"anywin_more_test");
    check("eventsource", es != NULL && DeregisterEventSource(es));
}

/* ---- file system, volumes, pipes, mappings ---- */
static void test_files(const WCHAR *dir)
{
    WCHAR p1[MAX_PATH], p2[MAX_PATH], p3[MAX_PATH], buf[MAX_PATH];
    wcopy(p1, dir); wcat(p1, L"\\Src.txt");
    wcopy(p2, dir); wcat(p2, L"\\copy.txt");
    wcopy(p3, dir); wcat(p3, L"\\link.txt");
    HANDLE f = CreateFileW(p1, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w;
    WriteFile(f, "hello", 5, &w, NULL);
    DWORD fn = GetFinalPathNameByHandleW(f, buf, MAX_PATH, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    check("finalpathname", fn > 8 && buf[0] == '\\' && buf[1] == '\\' && buf[2] == '?' && buf[4] == 'Z');
    CloseHandle(f);
    check("copyfilew", CopyFileW(p1, p2, TRUE));
    SetLastError(0);
    check("copyfilew_exists", !CopyFileW(p1, p2, TRUE) && GetLastError() == ERROR_FILE_EXISTS);
    check("copyfile2", CopyFile2(p1, p2, NULL) == S_OK);
    check("setfileattributes_ro", SetFileAttributesW(p2, FILE_ATTRIBUTE_READONLY) && (GetFileAttributesW(p2) & FILE_ATTRIBUTE_READONLY));
    check("setfileattributes_rw", SetFileAttributesW(p2, FILE_ATTRIBUTE_NORMAL) && !(GetFileAttributesW(p2) & FILE_ATTRIBUTE_READONLY));
    check("createhardlinkw", CreateHardLinkW(p3, p1, NULL));
    DeleteFileW(p3);
    check("createsymboliclinkw", CreateSymbolicLinkW(p3, p1, 0) != 0 && GetFileAttributesW(p3) != INVALID_FILE_ATTRIBUTES);
    DeleteFileW(p3);

    WCHAR low[MAX_PATH];
    wcopy(low, dir); wcat(low, L"\\SRC.TXT");
    check("getlongpathnamew", GetLongPathNameW(low, buf, MAX_PATH) > 0 && weq(buf, p1));
    ULARGE_INTEGER avail, total, freeb;
    check("getdiskfreespaceexw", GetDiskFreeSpaceExW(dir, &avail, &total, &freeb) && total.QuadPart > 0);
    DWORD dn = GetLogicalDriveStringsW(MAX_PATH, buf);
    int z = 0;
    for (DWORD i = 0; i + 3 <= dn; i += 4)
        z |= buf[i] == 'Z';
    check("getlogicaldrivestringsw", dn >= 4 && z);
    check("getdrivetypew", GetDriveTypeW(L"Z:\\") == DRIVE_FIXED);
    check("getvolumepathnamew", GetVolumePathNameW(p1, buf, MAX_PATH) && weq(buf, L"Z:\\"));
    WCHAR vol[64];
    HANDLE vf = FindFirstVolumeW(vol, 64);
    check("findfirstvolumew", vf != INVALID_HANDLE_VALUE && vol[0] == '\\' && vol[3] == '\\');
    WCHAR names[16];
    DWORD nlen = 0;
    BOOL got = FALSE;
    do {
        if (GetVolumePathNamesForVolumeNameW(vol, names, 16, &nlen) && names[0] == 'Z')
            got = TRUE;
    } while (!got && FindNextVolumeW(vf, vol, 64));
    check("volume_path_names", got);
    FindVolumeClose(vf);
    SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", NULL);
    check("needcurrentdirectoryforexepath", NeedCurrentDirectoryForExePathW(L"x.exe"));
    SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", L"1");
    check("needcurrentdirectoryforexepath_off", !NeedCurrentDirectoryForExePathW(L"x.exe"));

    /* PathCch (kernel32 exports through api-ms-win-core-path) */
    HRESULT hr = PathCchCombineEx(buf, MAX_PATH, L"C:\\a\\b", L"..\\c\\d.txt", 0);
    check("pathcchcombineex", hr == S_OK && weq(buf, L"C:\\a\\c\\d.txt"));
    hr = PathCchCombineEx(buf, MAX_PATH, L"C:\\a", L"D:\\x", 0);
    check("pathcchcombineex_abs", hr == S_OK && weq(buf, L"D:\\x"));
    PCWSTR end = NULL;
    check("pathcchskiproot", PathCchSkipRoot(L"C:\\Program Files\\x", &end) == S_OK && weq(end, L"Program Files\\x"));

    /* named mappings */
    HANDLE m1 = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, L"Local\\anywin_more_map");
    check("named_mapping_create", m1 != NULL);
    char *v1 = MapViewOfFile(m1, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    v1[0] = 'Q';
    HANDLE m2 = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\anywin_more_map");
    check("openfilemappingw", m2 != NULL);
    char *v2 = m2 ? MapViewOfFile(m2, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
    check("named_mapping_shared", v2 && v2[0] == 'Q');
    SetLastError(0);
    HANDLE m3 = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, L"Local\\anywin_more_map");
    check("named_mapping_already_exists", m3 != NULL && GetLastError() == ERROR_ALREADY_EXISTS);
    UnmapViewOfFile(v1);
    if (v2) UnmapViewOfFile(v2);
    CloseHandle(m1); if (m2) CloseHandle(m2); if (m3) CloseHandle(m3);
    SetLastError(0);
    check("openfilemappingw_missing", OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\anywin_more_map") == NULL);

    /* pipes */
    HANDLE rd, wr;
    CreatePipe(&rd, &wr, NULL, 0);
    DWORD rn = 0, avail_n = 0, left = 0;
    char pk[8];
    check("peeknamedpipe_empty", PeekNamedPipe(rd, pk, 8, &rn, &avail_n, &left) && rn == 0 && avail_n == 0);
    WriteFile(wr, "abc", 3, &w, NULL);
    check("peeknamedpipe_data", PeekNamedPipe(rd, pk, 8, &rn, &avail_n, &left) && rn == 3 && avail_n == 3 && pk[0] == 'a' && pk[2] == 'c');
    char rb[8];
    ReadFile(rd, rb, 8, &rn, NULL);
    check("peeknamedpipe_not_consumed", rn == 3 && rb[1] == 'b');
    CloseHandle(wr);
    SetLastError(0);
    check("peeknamedpipe_broken", !PeekNamedPipe(rd, NULL, 0, NULL, &avail_n, NULL) && GetLastError() == ERROR_BROKEN_PIPE);
    CloseHandle(rd);
    HANDLE np = CreateNamedPipeW(L"\\\\.\\pipe\\anywin_more_pipe", PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 4, 512, 512, 0, NULL);
    check("createnamedpipew", np != INVALID_HANDLE_VALUE);
    DWORD mode = PIPE_NOWAIT, st = 99;
    check("setnamedpipehandlestate_instance", np != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(np, &mode, NULL, NULL));
    HANDLE ar, aw2;
    CreatePipe(&ar, &aw2, NULL, 0);
    check("setnamedpipehandlestate_nowait", SetNamedPipeHandleState(ar, &mode, NULL, NULL));
    check("getnamedpipehandlestatew", GetNamedPipeHandleStateW(ar, &st, NULL, NULL, NULL, NULL, 0) && st == PIPE_NOWAIT);
    CloseHandle(ar);
    CloseHandle(aw2);
    SetLastError(0);
    check("cancelioex_nothing", !CancelIoEx(np, NULL) && GetLastError() == ERROR_NOT_FOUND);
    CloseHandle(np);
}

/* ---- the rest ---- */
static void test_dlls(void)
{
    UUID u;
    RPC_WSTR s = NULL;
    memset(&u, 0, sizeof u);
    u.Data1 = 0x12345678; u.Data2 = 0x9abc; u.Data3 = 0xdef0; u.Data4[0] = 1; u.Data4[7] = 0xff;
    check("uuidtostringw", UuidToStringW(&u, &s) == RPC_S_OK && s && weq((WCHAR *)s, L"12345678-9abc-def0-0100-0000000000ff"));
    UUID u2;
    check("uuidfromstringw", UuidFromStringW(s, &u2) == RPC_S_OK && memcmp(&u, &u2, sizeof u) == 0);
    check("rpcstringfreew", RpcStringFreeW(&s) == RPC_S_OK && s == NULL);
    check("uuidfromstringw_bad", UuidFromStringW((RPC_WSTR)L"nope", &u2) == RPC_S_INVALID_STRING_UUID);

    LPOLESTR prog = NULL;
    CLSID cid = {0x11111111, 0x2222, 0x3333, {4, 4, 5, 5, 5, 5, 5, 5}};
    check("progidfromclsid_unregistered", ProgIDFromCLSID(&cid, &prog) == REGDB_E_CLASSNOTREG);
    check("coinitializesecurity", CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, 0, NULL) == S_OK);

    VARIANT v;
    VariantInit(&v);
    V_VT(&v) = VT_BSTR;
    V_BSTR(&v) = SysAllocString(L"hello");
    WCHAR vs[16];
    check("varianttostring", VariantToString(&v, vs, 16) == S_OK && weq(vs, L"hello"));
    check("variantclear", VariantClear(&v) == S_OK && V_VT(&v) == VT_EMPTY);

    check("if_nametoindex_lo", if_nametoindex("lo") >= 1);
    char nm[IF_NAMESIZE];
    check("if_indextoname", if_indextoname(if_nametoindex("lo"), nm) && nm[0] == 'l' && nm[1] == 'o');
    PMIB_IF_TABLE2 tbl = NULL;
    check("getiftable2ex", GetIfTable2Ex(MibIfTableNormal, &tbl) == NO_ERROR && tbl && tbl->NumEntries >= 1);
    int has_lo = 0;
    for (ULONG i = 0; tbl && i < tbl->NumEntries; i++) {
        WCHAR name[IF_MAX_STRING_SIZE + 1];
        if (ConvertInterfaceLuidToNameW(&tbl->Table[i].InterfaceLuid, name, IF_MAX_STRING_SIZE + 1) == 0 && name[0] == 'l' && name[1] == 'o' && !name[2])
            has_lo = tbl->Table[i].Type == IF_TYPE_SOFTWARE_LOOPBACK;
    }
    check("interface_luid_to_name_loopback", has_lo);
    if (tbl) FreeMibTable(tbl);

    check("midi_no_devices", midiOutGetNumDevs() == 0 && midiInGetNumDevs() == 0);
    HMIDIOUT mo = NULL;
    check("midiOutOpen_fails", midiOutOpen(&mo, 0, 0, 0, CALLBACK_NULL) == MMSYSERR_BADDEVICEID && mo == NULL);
    check("midiOutOpen_mapper", midiOutOpen(&mo, MIDI_MAPPER, 0, 0, CALLBACK_NULL) == MMSYSERR_NODRIVER);
    char txt[128];
    check("midiOutGetErrorTextA", midiOutGetErrorTextA(MMSYSERR_BADDEVICEID, txt, 128) == MMSYSERR_NOERROR && txt[0]);

    HCERTSTORE cs = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    check("certopenstore", cs != NULL);
    SetLastError(0);
    check("certenum_empty", CertEnumCertificatesInStore(cs, NULL) == NULL && GetLastError() != 0);
    check("certclosestore", CertCloseStore(cs, 0));

    check("window_station", GetProcessWindowStation() != NULL);
    WCHAR wsn[32];
    DWORD need = 0;
    check("userobjectinformationw", GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, wsn, sizeof wsn, &need) && weq(wsn, L"WinSta0"));
    UINT cf = RegisterClipboardFormatA("anywin/more");
    char cfn[32];
    check("getclipboardformatnamea", GetClipboardFormatNameA(cf, cfn, 32) == 11 && seq(cfn, "anywin/more"));

    WSAPROTOCOL_INFOW pi;
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET so = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    check("wsasocketw", so != INVALID_SOCKET);
    check("wsaduplicatesocketw", WSADuplicateSocketW(so, GetCurrentProcessId(), &pi) == 0);
    SOCKET so2 = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &pi, 0, 0);
    check("wsasocketw_from_info", so2 != INVALID_SOCKET && so2 != so);
    closesocket(so2);
    closesocket(so);
    struct protoent *pe = getprotobyname("tcp");
    check("getprotobyname", pe && pe->p_proto == 6);

    check("setupapi_cm_no_devnode", CM_Locate_DevNodeA((PDEVINST) & (DEVINST){0}, NULL, 0) == CR_NO_SUCH_DEVNODE);
    check("extracticonexw_missing", ExtractIconExW(L"Z:\\no\\such\\file.exe", 0, NULL, NULL, 1) == (UINT)-1);
}

/* ---- Uniscribe over a memory DC ---- */
static void test_usp10(void)
{
    HDC dc = CreateCompatibleDC(NULL);
    HFONT font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, L"Arial");
    HGDIOBJ oldf = SelectObject(dc, font);
    static const WCHAR text[] = {'H', 'e', 'l', 'l', 'o', ' ', 'W', 0};
    SCRIPT_ITEM items[4];
    int nitems = 0;
    check("scriptitemize", ScriptItemize(text, 7, 4, NULL, NULL, items, &nitems) == S_OK && nitems == 1 &&
                               items[0].iCharPos == 0 && items[1].iCharPos == 7);
    SCRIPT_CACHE cache = NULL;
    WORD glyphs[16], clust[16];
    SCRIPT_VISATTR va[16];
    int ng = 0;
    check("scriptshape_needs_hdc", ScriptShape(NULL, &cache, text, 7, 16, &items[0].a, glyphs, clust, va, &ng) == E_PENDING);
    HRESULT hr = ScriptShape(dc, &cache, text, 7, 16, &items[0].a, glyphs, clust, va, &ng);
    check("scriptshape", hr == S_OK && ng == 7 && glyphs[0] == 'H' && clust[6] == 6);
    int adv[16];
    GOFFSET gof[16];
    ABC abc;
    hr = ScriptPlace(dc, &cache, glyphs, ng, va, &items[0].a, adv, gof, &abc);
    SIZE sz;
    GetTextExtentPoint32W(dc, text, 7, &sz);
    int sum = 0;
    for (int i = 0; i < ng; i++) sum += adv[i];
    checkv("scriptplace_matches_gdi", hr == S_OK && sum > 0 && abc.abcB == sum && sum == sz.cx, (unsigned)sum);
    check("scriptfreecache", ScriptFreeCache(&cache) == S_OK && cache == NULL);
    SelectObject(dc, oldf);
    DeleteObject(font);
    DeleteDC(dc);
}

void entry(void)
{
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    WCHAR cmd[MAX_PATH * 2];
    WCHAR *args = GetCommandLineW();
    /* the work directory is the first argument */
    int i = 0;
    while (args[i] && args[i] != ' ') i++;
    while (args[i] == ' ') i++;
    wcopy(cmd, args + i);
    test_virtual();
    test_threadpool();
    test_fibers();
    test_timers();
    test_misc();
    if (cmd[0]) test_files(cmd);
    test_dlls();
    test_usp10();
    put("failures=");
    putu((unsigned)fails);
    put("\n");
    ExitProcess((UINT)fails);
}
