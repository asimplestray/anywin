/* ntdll: delays, the timer resolution and the performance counter (NtDelayExecution,
 * NtQueryTimerResolution, NtSetTimerResolution, NtQueryPerformanceCounter, RtlQueryPerformanceCounter /
 * Frequency).
 *
 * Programs that pace frames precisely use these when ntdll exports them (DXVK's frame rate limiter does,
 * and otherwise falls back to timed waits in whole milliseconds). Linux sleeps have sub-millisecond
 * precision already, so the timer resolution is only reported: NtSetTimerResolution records the request
 * and answers as Windows would (0.5 ms finest, 15.625 ms coarsest), without changing how long sleeps
 * take. */
#include "aw.h"
#include <errno.h>
#include <sched.h>
#include <time.h>

#define STATUS_SUCCESS 0
#define STATUS_USER_APC 0xC0
#define STATUS_ACCESS_VIOLATION ((LONG)0xC0000005u)
#define RES_COARSEST 156250u /* 100 ns units: 15.625 ms */
#define RES_FINEST 5000u     /* 0.5 ms */

extern DWORD WINAPI __aw_kernel32_SleepEx(DWORD ms, BOOL alertable);
extern BOOL WINAPI __aw_kernel32_QueryPerformanceCounter(int64_t *count);
extern BOOL WINAPI __aw_kernel32_QueryPerformanceFrequency(int64_t *freq);

static volatile ULONG g_res = RES_COARSEST;

/* interval: negative = relative, in 100 ns units; positive = an absolute system time (FILETIME) */
API(ntdll, LONG, NtDelayExecution, (BYTE alertable, const int64_t *interval))
{
    if (!interval)
        return STATUS_ACCESS_VIOLATION;
    int64_t v = *interval;
    uint64_t hns; /* 100 ns units to wait */
    if (v < 0) {
        hns = (uint64_t)(-v);
    } else {
        uint64_t now = aw_now_filetime();
        hns = (uint64_t)v > now ? (uint64_t)v - now : 0;
    }
    if (alertable) { /* APCs can end the wait: SleepEx in milliseconds, rounded up */
        DWORD ms = (DWORD)((hns + 9999) / 10000);
        return __aw_kernel32_SleepEx(ms, TRUE) == 192 ? STATUS_USER_APC : STATUS_SUCCESS;
    }
    if (!hns) {
        sched_yield();
        return STATUS_SUCCESS;
    }
    struct timespec ts = {(time_t)(hns / 10000000), (long)(hns % 10000000) * 100};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
        ;
    return STATUS_SUCCESS;
}

/* Windows names them by the interval: "minimum" resolution is the coarsest, "maximum" the finest */
API(ntdll, LONG, NtQueryTimerResolution, (ULONG *coarsest, ULONG *finest, ULONG *current))
{
    if (!coarsest || !finest || !current)
        return STATUS_ACCESS_VIOLATION;
    *coarsest = RES_COARSEST;
    *finest = RES_FINEST;
    *current = g_res;
    return STATUS_SUCCESS;
}

API(ntdll, LONG, NtSetTimerResolution, (ULONG desired, BYTE set, ULONG *current))
{
    if (set)
        g_res = desired < RES_FINEST ? RES_FINEST : desired > RES_COARSEST ? RES_COARSEST : desired;
    else
        g_res = RES_COARSEST;
    if (current)
        *current = g_res;
    return STATUS_SUCCESS;
}

API(ntdll, LONG, NtQueryPerformanceCounter, (int64_t *counter, int64_t *freq))
{
    if (!counter)
        return STATUS_ACCESS_VIOLATION;
    __aw_kernel32_QueryPerformanceCounter(counter);
    if (freq)
        __aw_kernel32_QueryPerformanceFrequency(freq);
    return STATUS_SUCCESS;
}

API(ntdll, BOOL, RtlQueryPerformanceCounter, (int64_t *counter)) { return __aw_kernel32_QueryPerformanceCounter(counter); }
API(ntdll, BOOL, RtlQueryPerformanceFrequency, (int64_t *freq)) { return __aw_kernel32_QueryPerformanceFrequency(freq); }
