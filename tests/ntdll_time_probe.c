/* ntdll delays and timer resolution, and the performance counter (runtime/ntdll_time.c,
 * runtime/kernel32_ext.c): looked up with GetProcAddress, as frame pacers such as DXVK do.
 *  - QueryPerformanceFrequency is 10 MHz and the counter advances with it;
 *  - NtQueryTimerResolution reports 15.625 ms coarsest / 0.5 ms finest; NtSetTimerResolution records a
 *    request (clamped) and reports it back, and a release returns to the default;
 *  - NtDelayExecution waits a relative interval (100 ns units, negative) about as long as asked, an
 *    absolute time in the past returns at once, and an alertable delay runs a queued APC;
 *  - NtQueryPerformanceCounter and RtlQueryPerformanceCounter / Frequency agree with kernel32.
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>

typedef LONG(NTAPI *delay_fn)(BOOLEAN, const LARGE_INTEGER *);
typedef LONG(NTAPI *qres_fn)(ULONG *, ULONG *, ULONG *);
typedef LONG(NTAPI *sres_fn)(ULONG, BOOLEAN, ULONG *);
typedef LONG(NTAPI *qpc_fn)(LARGE_INTEGER *, LARGE_INTEGER *);
typedef BOOL(NTAPI *rtlqpc_fn)(LARGE_INTEGER *);

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    if (!c)
        fails++;
}

static double now_ms(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static volatile int apc_ran;
static void CALLBACK apc(ULONG_PTR p) { apc_ran = (int)p; }

int main(void)
{
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    check(f.QuadPart == 10000000, "QueryPerformanceFrequency is 10 MHz");
    QueryPerformanceCounter(&a);
    Sleep(20);
    QueryPerformanceCounter(&b);
    double ms = (double)(b.QuadPart - a.QuadPart) / 10000.0;
    check(ms >= 19 && ms < 200, "the counter advances at its frequency");

    HMODULE nt = GetModuleHandleA("ntdll.dll");
    delay_fn delay = (delay_fn)GetProcAddress(nt, "NtDelayExecution");
    qres_fn qres = (qres_fn)GetProcAddress(nt, "NtQueryTimerResolution");
    sres_fn sres = (sres_fn)GetProcAddress(nt, "NtSetTimerResolution");
    qpc_fn ntqpc = (qpc_fn)GetProcAddress(nt, "NtQueryPerformanceCounter");
    rtlqpc_fn rtlqpc = (rtlqpc_fn)GetProcAddress(nt, "RtlQueryPerformanceCounter");
    rtlqpc_fn rtlqpf = (rtlqpc_fn)GetProcAddress(nt, "RtlQueryPerformanceFrequency");
    check(delay && qres && sres && ntqpc && rtlqpc && rtlqpf, "ntdll exports the timing functions");
    if (!delay || !qres || !sres || !ntqpc || !rtlqpc || !rtlqpf) {
        printf("done fails=%d\n", fails);
        return 1;
    }

    ULONG coarse = 0, fine = 0, cur = 0;
    check(qres(&coarse, &fine, &cur) == 0 && coarse == 156250 && fine == 5000 && cur >= fine && cur <= coarse,
          "NtQueryTimerResolution: 15.625 ms coarsest, 0.5 ms finest");
    check(sres(10000, TRUE, &cur) == 0 && cur == 10000, "NtSetTimerResolution(1 ms) is reported back");
    check(qres(&coarse, &fine, &cur) == 0 && cur == 10000, "NtQueryTimerResolution reports the set resolution");
    check(sres(1, TRUE, &cur) == 0 && cur == 5000, "NtSetTimerResolution clamps to the finest");
    check(sres(0, FALSE, &cur) == 0 && cur == 156250, "NtSetTimerResolution release returns to the default");

    LARGE_INTEGER iv;
    iv.QuadPart = -30000; /* 3 ms */
    double t0 = now_ms();
    LONG st = delay(FALSE, &iv);
    double dt = now_ms() - t0;
    check(st == 0 && dt >= 2.9 && dt < 100, "NtDelayExecution(3 ms relative) waits about 3 ms");
    iv.QuadPart = -5000; /* 0.5 ms: sub-millisecond */
    t0 = now_ms();
    st = delay(FALSE, &iv);
    dt = now_ms() - t0;
    check(st == 0 && dt >= 0.45 && dt < 50, "NtDelayExecution(0.5 ms) waits at least 0.5 ms");
    iv.QuadPart = 1; /* an absolute time long past */
    t0 = now_ms();
    st = delay(FALSE, &iv);
    check(st == 0 && now_ms() - t0 < 50, "NtDelayExecution(absolute time in the past) returns at once");
    iv.QuadPart = -10000000; /* 1 s, alertable: the APC ends it */
    QueueUserAPC(apc, GetCurrentThread(), 7);
    t0 = now_ms();
    st = delay(TRUE, &iv);
    check(st == 0xC0 && apc_ran == 7 && now_ms() - t0 < 900, "an alertable NtDelayExecution runs a queued APC");

    LARGE_INTEGER c1, f1, c2;
    check(ntqpc(&c1, &f1) == 0 && f1.QuadPart == 10000000, "NtQueryPerformanceCounter reports the frequency");
    QueryPerformanceCounter(&c2);
    check(c2.QuadPart >= c1.QuadPart && c2.QuadPart - c1.QuadPart < 10000000, "NtQueryPerformanceCounter matches kernel32");
    check(rtlqpf(&f1) && f1.QuadPart == 10000000, "RtlQueryPerformanceFrequency");
    check(rtlqpc(&c1) && c1.QuadPart >= c2.QuadPart, "RtlQueryPerformanceCounter");
    printf("done fails=%d\n", fails);
    return fails != 0;
}
