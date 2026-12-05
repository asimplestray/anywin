/* kernel32: processors and their groups, thread affinity and ideal processor, the WOW64 queries,
 * the NUMA node of a processor and thread cycle time. The runtime has one processor group (group 0)
 * of the online processors. A KAFFINITY names the first 64 of them (the first 32 on x86). Linux
 * affinity is per thread (sched_setaffinity on a tid), so a thread's group affinity is its own cpu
 * set. QueryThreadCycleTime counts CPU time in nanoseconds: the runtime has no TSC frequency to
 * convert with, so the value is monotonic and advances with the work a thread does, but it is not a
 * cycle count. The process is never reported as WOW64: a 32-bit program here is a 32-bit program. */
#define _GNU_SOURCE
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87

/* PROCESSOR_NUMBER and GROUP_AFFINITY (the mask is a KAFFINITY: pointer-sized) */
struct aw_procnum {
    WORD Group;
    BYTE Number;
    BYTE Reserved;
};
struct aw_group_affinity {
    ULONG_PTR Mask;
    WORD Group;
    WORD Reserved[3];
};
_Static_assert(sizeof(struct aw_procnum) == 4, "PROCESSOR_NUMBER is 4 bytes");
_Static_assert(sizeof(struct aw_group_affinity) == (AW_X86 ? 12 : 16), "GROUP_AFFINITY size");

/* processors a KAFFINITY can name */
#define AW_KBITS ((int)(sizeof(ULONG_PTR) * 8))

DWORD WINAPI __aw_kernel32_GetThreadId(HANDLE h);
DWORD WINAPI __aw_kernel32_SetThreadIdealProcessor(HANDLE h, DWORD ideal);

static void fail(DWORD e) { aw_set_last_error(e); }

/* a process handle that names this process: the pseudo handle, or a handle that is a live process */
static int process_ok(HANDLE h) { return h == (HANDLE)(intptr_t)-1 || aw_handle_get(h, H_PROCESS) != NULL; }

/* the processors of a cpu set that a KAFFINITY can name */
static uint64_t mask_of(const cpu_set_t *cs)
{
    uint64_t m = 0;
    for (int i = 0; i < AW_KBITS && i < CPU_SETSIZE; i++)
        if (CPU_ISSET(i, cs))
            m |= 1ull << i;
    return m;
}

/* the processors this process may run on: the affinity of the calling thread */
static uint64_t allowed_mask(void)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    uint64_t m = sched_getaffinity(0, sizeof cs, &cs) == 0 ? mask_of(&cs) : 0;
    return m ? m : 1;
}

/* the Linux thread id of a thread handle or the current-thread pseudo handle; 0 when h is no thread
 * (or a thread that has not started yet) */
static DWORD tid_of(HANDLE h)
{
    if (h == (HANDLE)(intptr_t)-2)
        return aw_current_tid();
    if (!aw_handle_get(h, H_THREAD))
        return 0;
    return __aw_kernel32_GetThreadId(h);
}

static int get_affinity(DWORD tid, uint64_t *m)
{
    cpu_set_t cs;
    CPU_ZERO(&cs);
    if (sched_getaffinity((pid_t)tid, sizeof cs, &cs) != 0) {
        fail(aw_errno_to_win(errno));
        return 0;
    }
    *m = mask_of(&cs);
    if (!*m)
        *m = allowed_mask();
    return 1;
}

/* ---- WOW64 ---------------------------------------------------------- */

/* This process is not a WOW64 process: a 32-bit program runs as itself, so FALSE on both builds. */
API(kernel32, BOOL, IsWow64Process, (HANDLE h, BOOL *wow))
{
    if (!process_ok(h))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!wow)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *wow = FALSE;
    aw_set_last_error(0);
    return TRUE;
}

/* processMachine is IMAGE_FILE_MACHINE_UNKNOWN (0) for a process that is not WOW64; the native
 * machine is AMD64 (0x8664). */
API(kernel32, BOOL, IsWow64Process2, (HANDLE h, USHORT *process_machine, USHORT *native_machine))
{
    if (!process_ok(h))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (process_machine)
        *process_machine = 0;
    if (native_machine)
        *native_machine = 0x8664;
    aw_set_last_error(0);
    return TRUE;
}

/* ---- processors ----------------------------------------------------- */

API(kernel32, void, GetCurrentProcessorNumberEx, (struct aw_procnum *p))
{
    if (!p)
        return;
    int cpu = sched_getcpu();
    p->Group = 0;
    p->Number = (BYTE)(cpu < 0 || cpu > 255 ? 0 : cpu);
    p->Reserved = 0;
}

API(kernel32, WORD, GetActiveProcessorGroupCount, (void)) { return 1; }

/* ALL_PROCESSOR_GROUPS (0xffff) or group 0: the processors configured on the machine (at most 64);
 * any other group has none */
API(kernel32, DWORD, GetMaximumProcessorCount, (WORD group))
{
    if (group != 0 && group != 0xffff)
        return fail(ERR_INVALID_PARAMETER), 0;
    long n = sysconf(_SC_NPROCESSORS_CONF);
    aw_set_last_error(0);
    return n < 1 ? 1 : n > 64 ? 64 : (DWORD)n;
}

/* One NUMA node (node 0) holds every processor. */
API(kernel32, BOOL, GetNumaProcessorNodeEx, (const struct aw_procnum *p, USHORT *node))
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (!p || !node || p->Group != 0 || p->Number >= (n < 1 ? 1 : n))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *node = 0;
    aw_set_last_error(0);
    return TRUE;
}

/* ---- thread affinity ------------------------------------------------ */

/* The thread's affinity, as a group 0 mask. */
API(kernel32, BOOL, GetThreadGroupAffinity, (HANDLE h, struct aw_group_affinity *ga))
{
    DWORD tid = tid_of(h);
    if (!tid)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!ga)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t m;
    if (!get_affinity(tid, &m))
        return FALSE;
    ga->Mask = (ULONG_PTR)m;
    ga->Group = 0;
    ga->Reserved[0] = ga->Reserved[1] = ga->Reserved[2] = 0;
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, SetThreadGroupAffinity, (HANDLE h, const struct aw_group_affinity *ga, struct aw_group_affinity *prev))
{
    DWORD tid = tid_of(h);
    if (!tid)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!ga || ga->Group != 0)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t want = (uint64_t)ga->Mask & allowed_mask();
    if (!want)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t old;
    if (!get_affinity(tid, &old))
        return FALSE;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    for (int i = 0; i < AW_KBITS; i++)
        if (want >> i & 1)
            CPU_SET(i, &cs);
    if (sched_setaffinity((pid_t)tid, sizeof cs, &cs) != 0)
        return fail(aw_errno_to_win(errno)), FALSE;
    if (prev) {
        prev->Mask = (ULONG_PTR)old;
        prev->Group = 0;
        prev->Reserved[0] = prev->Reserved[1] = prev->Reserved[2] = 0;
    }
    aw_set_last_error(0);
    return TRUE;
}

/* The ideal processor is the one SetThreadIdealProcessor (sync.c) remembers: a hint, not enforced.
 * MAXIMUM_PROCESSOR (0xff) is the query form of that function, which changes nothing. */
API(kernel32, BOOL, GetThreadIdealProcessorEx, (HANDLE h, struct aw_procnum *p))
{
    if (h != (HANDLE)(intptr_t)-2 && !aw_handle_get(h, H_THREAD))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!p)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD cur = __aw_kernel32_SetThreadIdealProcessor(h, 0xff);
    if (cur == (DWORD)-1)
        return FALSE;
    p->Group = 0;
    p->Number = (BYTE)cur;
    p->Reserved = 0;
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, SetThreadIdealProcessorEx, (HANDLE h, const struct aw_procnum *p, struct aw_procnum *prev))
{
    if (!p || p->Group != 0 || p->Number == 0xff)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD old = __aw_kernel32_SetThreadIdealProcessor(h, p->Number);
    if (old == (DWORD)-1)
        return FALSE;
    if (prev) {
        prev->Group = 0;
        prev->Number = (BYTE)old;
        prev->Reserved = 0;
    }
    aw_set_last_error(0);
    return TRUE;
}

/* ---- cycle time ----------------------------------------------------- */

/* CPU time of another thread of this process, in ns: /proc/self/task/<tid>/schedstat starts with
 * the time the thread spent on a CPU. 0 when the thread has gone. */
static uint64_t other_thread_ns(DWORD tid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%u/schedstat", (unsigned)tid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    unsigned long long ns = 0;
    if (fscanf(f, "%llu", &ns) != 1)
        ns = 0;
    fclose(f);
    return ns;
}

/* The current thread's CPU time in ns (see the note at the top of the file). A thread that has not
 * started yet reports 0. */
API(kernel32, BOOL, QueryThreadCycleTime, (HANDLE h, ULONGLONG *cycles))
{
    if (h != (HANDLE)(intptr_t)-2 && !aw_handle_get(h, H_THREAD))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!cycles)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD tid = tid_of(h);
    if (!tid) {
        *cycles = 0;
    } else if (tid == aw_current_tid()) {
        struct timespec ts;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        *cycles = (ULONGLONG)ts.tv_sec * 1000000000ull + (ULONGLONG)ts.tv_nsec;
    } else {
        *cycles = other_thread_ns(tid);
    }
    aw_set_last_error(0);
    return TRUE;
}
