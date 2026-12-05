/* 32-bit (x86) probe: the kernel32 Interlocked functions, called through the import table.
 * windows.h is not included: its macros turn these names into compiler intrinsics, which would not
 * import anything. The prototypes below are the Win32 ones, stdcall. Prints "ok/FAIL <name>" and
 * "done fails=N". Built with i686-w64-mingw32-gcc, relinked with build/libanywin32.o. */
#include <stdio.h>
#include <stddef.h>

typedef long LONG;
typedef long long LONGLONG;
typedef unsigned long DWORD;
typedef void *HANDLE;

#define IMP __declspec(dllimport)
IMP LONG __stdcall InterlockedIncrement(LONG volatile *addend);
IMP LONG __stdcall InterlockedDecrement(LONG volatile *addend);
IMP LONG __stdcall InterlockedExchange(LONG volatile *target, LONG value);
IMP LONG __stdcall InterlockedExchangeAdd(LONG volatile *addend, LONG value);
IMP LONG __stdcall InterlockedCompareExchange(LONG volatile *dest, LONG exchange, LONG comperand);
IMP LONGLONG __stdcall InterlockedCompareExchange64(LONGLONG volatile *dest, LONGLONG exchange, LONGLONG comperand);
IMP HANDLE __stdcall CreateThread(void *attr, size_t stack, DWORD(__stdcall *fn)(void *), void *arg, DWORD flags,
                                  DWORD *tid);
IMP DWORD __stdcall WaitForSingleObject(HANDLE h, DWORD ms);
IMP int __stdcall CloseHandle(HANDLE h);

static int fails;
static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "ok" : "FAIL", name);
    if (!ok)
        fails++;
}

#define THREADS 8
#define INCS 100000
#define DECS 50000

static LONG shared;                                      /* 32-bit counter shared by all threads */
static LONGLONG shared64;                                /* 64-bit counter updated by a CAS loop */
static LONG bad_returns;                                 /* returns that were not a value the counter held */

static DWORD __stdcall worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < INCS; i++) {
        LONG r = InterlockedIncrement(&shared);
        if (r <= 0)
            InterlockedIncrement(&bad_returns);
        if (i < DECS)
            InterlockedDecrement(&shared);
    }
    for (int i = 0; i < DECS; i++) {
        LONGLONG old, seen;
        do {
            old = shared64;
            seen = InterlockedCompareExchange64(&shared64, old + 1, old);
        } while (seen != old);
    }
    return 0;
}

int main(void)
{
    /* InterlockedIncrement / InterlockedDecrement: the new value */
    LONG v = 5;
    LONG r = InterlockedIncrement(&v);
    check("increment returns new value", r == 6);
    check("increment stores", v == 6);
    r = InterlockedDecrement(&v);
    check("decrement returns new value", r == 5);
    check("decrement stores", v == 5);
    r = InterlockedDecrement(&v);
    check("decrement to zero returns 0", r == 4 && v == 4);
    v = -1;
    check("increment across zero", InterlockedIncrement(&v) == 0 && v == 0);

    /* InterlockedExchange: the initial value */
    v = 5;
    r = InterlockedExchange(&v, 42);
    check("exchange returns initial value", r == 5);
    check("exchange stores", v == 42);

    /* InterlockedExchangeAdd: the initial value, both signs */
    r = InterlockedExchangeAdd(&v, 8);
    check("exchange-add returns initial value", r == 42);
    check("exchange-add stores sum", v == 50);
    r = InterlockedExchangeAdd(&v, -60);
    check("exchange-add negative returns initial value", r == 50);
    check("exchange-add negative stores sum", v == -10);

    /* InterlockedCompareExchange: success and failure both return the initial value */
    v = 50;
    r = InterlockedCompareExchange(&v, 7, 50);
    check("cmpxchg success returns initial value", r == 50);
    check("cmpxchg success stores exchange", v == 7);
    r = InterlockedCompareExchange(&v, 9, 50);
    check("cmpxchg failure returns current value", r == 7);
    check("cmpxchg failure leaves value", v == 7);
    r = InterlockedCompareExchange(&v, 11, 7);
    check("cmpxchg after failure succeeds", r == 7 && v == 11);

    /* InterlockedCompareExchange64: full 64-bit compare, not just the low half */
    LONGLONG w = 0x1122334455667788LL;
    LONGLONG r64 = InterlockedCompareExchange64(&w, 0x0102030405060708LL, 0x1122334455667788LL);
    check("cmpxchg64 success returns initial value", r64 == 0x1122334455667788LL);
    check("cmpxchg64 success stores exchange", w == 0x0102030405060708LL);
    r64 = InterlockedCompareExchange64(&w, 1, 0x0102030405060700LL);
    check("cmpxchg64 failure returns current value", r64 == 0x0102030405060708LL);
    check("cmpxchg64 failure leaves value", w == 0x0102030405060708LL);
    w = 0x0000000100000000LL;
    r64 = InterlockedCompareExchange64(&w, 5, 0);
    check("cmpxchg64 compares the high half", r64 == 0x0000000100000000LL && w == 0x0000000100000000LL);

    /* threads: every thread increments INCS times and decrements DECS times */
    shared = 0;
    shared64 = 0;
    HANDLE th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        DWORD tid = 0;
        th[i] = CreateThread(NULL, 0, worker, NULL, 0, &tid);
    }
    int started = 1;
    for (int i = 0; i < THREADS; i++)
        started &= th[i] != NULL;
    check("threads started", started);
    for (int i = 0; i < THREADS; i++) {
        WaitForSingleObject(th[i], 0xFFFFFFFFu);
        CloseHandle(th[i]);
    }
    LONG expect32 = THREADS * (INCS - DECS);
    check("shared counter after threads", shared == expect32);
    check("returns stayed positive", bad_returns == 0);
    check("64-bit cmpxchg loop counter", shared64 == (LONGLONG)THREADS * DECS);

    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
