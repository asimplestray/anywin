/* kernel32 processor, WOW64, job object, memory resource notification, thread affinity, ideal
 * processor, cycle time, VirtualAllocEx(Numa) and fail-fast exports. Built for x86-64 and x86 by
 * tests/k32_cpu_info.sh. With "failfast" as the argument it raises a fail-fast exception instead
 * (the test expects exit status 9 and the message on stderr). */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wow64apiset.h>

static int fails;
static volatile LONG spin_stop;

static void check(int ok, const char *what)
{
    if (ok) {
        printf("ok %s\n", what);
    } else {
        printf("FAIL %s (error %lu)\n", what, (unsigned long)GetLastError());
        fails++;
    }
}

static DWORD WINAPI spinner(LPVOID arg)
{
    (void)arg;
    while (!spin_stop)
        ;
    return 0;
}

static int failfast(void)
{
    EXCEPTION_RECORD rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = 0xC0000409; /* STATUS_STACK_BUFFER_OVERRUN: exit status 9 */
    RaiseFailFastException(&rec, NULL, 0);
    printf("FAIL RaiseFailFastException returned\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "failfast") == 0)
        return failfast();

    /* WOW64: a native process, and a 32-bit program here is not WOW64 either */
    BOOL wow = TRUE;
    check(IsWow64Process(GetCurrentProcess(), &wow) && !wow, "IsWow64Process: not WOW64");
    USHORT pmachine = 1, nmachine = 0;
    check(IsWow64Process2(GetCurrentProcess(), &pmachine, &nmachine) && pmachine == 0 && nmachine == 0x8664,
          "IsWow64Process2: processMachine 0, nativeMachine AMD64");

    /* processors: one group, the numbers within the configured count */
    DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    DWORD maximum = GetMaximumProcessorCount(ALL_PROCESSOR_GROUPS);
    check(GetActiveProcessorGroupCount() == 1, "GetActiveProcessorGroupCount == 1");
    check(active >= 1 && active <= maximum, "GetActiveProcessorCount <= GetMaximumProcessorCount");
    PROCESSOR_NUMBER pn;
    memset(&pn, 0xee, sizeof pn);
    GetCurrentProcessorNumberEx(&pn);
    check(pn.Group == 0 && pn.Number < maximum && pn.Reserved == 0, "GetCurrentProcessorNumberEx: group 0");
    USHORT node = 9;
    check(GetNumaProcessorNodeEx(&pn, &node) && node == 0, "GetNumaProcessorNodeEx: node 0");
    PROCESSOR_NUMBER bad_pn = pn;
    bad_pn.Group = 1;
    SetLastError(0);
    check(!GetNumaProcessorNodeEx(&bad_pn, &node) && GetLastError() == ERROR_INVALID_PARAMETER,
          "GetNumaProcessorNodeEx: group 1 fails");
    check(GetLargePageMinimum() == 0, "GetLargePageMinimum == 0");

    /* memory resource notifications: a handle waits as its state says, the two states are opposite */
    HANDLE lo = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    HANDLE hi = CreateMemoryResourceNotification(HighMemoryResourceNotification);
    check(lo != NULL && hi != NULL, "CreateMemoryResourceNotification: low and high");
    BOOL lo_state = FALSE, hi_state = FALSE;
    check(lo && QueryMemoryResourceNotification(lo, &lo_state), "QueryMemoryResourceNotification: low");
    check(hi && QueryMemoryResourceNotification(hi, &hi_state), "QueryMemoryResourceNotification: high");
    check(lo_state != hi_state, "memory resource states are opposite");
    check(lo && WaitForSingleObject(lo, 0) == (lo_state ? WAIT_OBJECT_0 : WAIT_TIMEOUT),
          "low notification waits as its state");
    check(hi && WaitForSingleObject(hi, 0) == (hi_state ? WAIT_OBJECT_0 : WAIT_TIMEOUT),
          "high notification waits as its state");
    SetLastError(0);
    check(CreateMemoryResourceNotification((MEMORY_RESOURCE_NOTIFICATION_TYPE)7) == NULL &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "CreateMemoryResourceNotification: bad type fails");
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    BOOL plain_state = FALSE;
    SetLastError(0);
    check(ev && !QueryMemoryResourceNotification(ev, &plain_state) && GetLastError() == ERROR_INVALID_HANDLE,
          "QueryMemoryResourceNotification: an ordinary event fails");
    if (lo)
        CloseHandle(lo);
    if (hi)
        CloseHandle(hi);
    if (ev)
        CloseHandle(ev);

    /* job objects: no limits, membership of the calling process */
    BOOL injob = TRUE;
    check(IsProcessInJob(GetCurrentProcess(), NULL, &injob) && !injob, "IsProcessInJob: not in a job yet");
    JOBOBJECT_BASIC_LIMIT_INFORMATION basic;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext;
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu;
    DWORD ret = 0;
    SetLastError(0);
    check(!QueryInformationJobObject(NULL, JobObjectBasicLimitInformation, &basic, sizeof basic, &ret) &&
              GetLastError() == ERROR_INVALID_HANDLE,
          "QueryInformationJobObject: NULL job, no job, fails");
    HANDLE job = CreateJobObjectW(NULL, NULL);
    HANDLE job2 = CreateJobObjectW(NULL, NULL);
    check(job != NULL && job2 != NULL, "CreateJobObjectW");
    memset(&basic, 0xaa, sizeof basic);
    check(QueryInformationJobObject(job, JobObjectBasicLimitInformation, &basic, sizeof basic, &ret) &&
              ret == sizeof basic && basic.LimitFlags == 0,
          "QueryInformationJobObject: basic limits, no flags");
    memset(&ext, 0xaa, sizeof ext);
    check(QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &ext, sizeof ext, &ret) &&
              ret == sizeof ext && ext.BasicLimitInformation.LimitFlags == 0 && ext.JobMemoryLimit == 0,
          "QueryInformationJobObject: extended limits, no flags");
    memset(&cpu, 0xaa, sizeof cpu);
    check(QueryInformationJobObject(job, JobObjectCpuRateControlInformation, &cpu, sizeof cpu, &ret) &&
              cpu.ControlFlags == 0,
          "QueryInformationJobObject: cpu rate, no control");
    SetLastError(0);
    check(!QueryInformationJobObject(job, JobObjectBasicLimitInformation, &basic, 4, &ret) &&
              GetLastError() == ERROR_BAD_LENGTH,
          "QueryInformationJobObject: short buffer, ERROR_BAD_LENGTH");
    SetLastError(0);
    check(!QueryInformationJobObject(job, (JOBOBJECTINFOCLASS)99, &basic, sizeof basic, &ret) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "QueryInformationJobObject: unknown class, ERROR_INVALID_PARAMETER");
    check(AssignProcessToJobObject(job, GetCurrentProcess()), "AssignProcessToJobObject: this process");
    check(IsProcessInJob(GetCurrentProcess(), job, &injob) && injob, "IsProcessInJob: in the job");
    check(IsProcessInJob(GetCurrentProcess(), NULL, &injob) && injob, "IsProcessInJob: in some job");
    check(IsProcessInJob(GetCurrentProcess(), job2, &injob) && !injob, "IsProcessInJob: not in another job");
    check(QueryInformationJobObject(NULL, JobObjectBasicLimitInformation, &basic, sizeof basic, &ret) &&
              basic.LimitFlags == 0,
          "QueryInformationJobObject: NULL job is the process's job");
    if (job)
        CloseHandle(job);
    if (job2)
        CloseHandle(job2);

    /* thread group affinity: the mask is inside the process mask, and a change takes effect */
    GROUP_AFFINITY ga, orig, one, now, prev;
    memset(&ga, 0, sizeof ga);
    check(GetThreadGroupAffinity(GetCurrentThread(), &ga) && ga.Group == 0 && ga.Mask != 0,
          "GetThreadGroupAffinity: group 0, nonzero mask");
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    check(GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && (ga.Mask & ~proc_mask) == 0,
          "thread affinity lies within the process affinity");
    orig = ga;
    memset(&one, 0, sizeof one);
    one.Mask = ga.Mask & (0 - ga.Mask); /* the lowest processor of the mask */
    check(SetThreadGroupAffinity(GetCurrentThread(), &one, &prev) && prev.Mask == orig.Mask,
          "SetThreadGroupAffinity: previous mask returned");
    memset(&now, 0, sizeof now);
    check(GetThreadGroupAffinity(GetCurrentThread(), &now) && now.Mask == one.Mask,
          "SetThreadGroupAffinity: the thread runs on one processor");
    check(SetThreadGroupAffinity(GetCurrentThread(), &orig, NULL), "SetThreadGroupAffinity: restore");
    GROUP_AFFINITY bad = orig;
    bad.Group = 1;
    SetLastError(0);
    check(!SetThreadGroupAffinity(GetCurrentThread(), &bad, NULL) && GetLastError() == ERROR_INVALID_PARAMETER,
          "SetThreadGroupAffinity: group 1 fails");

    /* ideal processor: processor 0 of group 0 */
    PROCESSOR_NUMBER ideal, zero, prev_ideal;
    memset(&ideal, 0xee, sizeof ideal);
    check(GetThreadIdealProcessorEx(GetCurrentThread(), &ideal) && ideal.Group == 0,
          "GetThreadIdealProcessorEx: group 0");
    memset(&zero, 0, sizeof zero);
    check(SetThreadIdealProcessorEx(GetCurrentThread(), &zero, &prev_ideal) && prev_ideal.Group == 0,
          "SetThreadIdealProcessorEx: processor 0");
    check(GetThreadIdealProcessorEx(GetCurrentThread(), &ideal) && ideal.Number == 0,
          "GetThreadIdealProcessorEx: processor 0 is the ideal");
    PROCESSOR_NUMBER bad_ideal = zero;
    bad_ideal.Group = 1;
    SetLastError(0);
    check(!SetThreadIdealProcessorEx(GetCurrentThread(), &bad_ideal, NULL) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "SetThreadIdealProcessorEx: group 1 fails");

    /* cycle time: the current thread advances with work, another thread has CPU time */
    ULONGLONG c1 = 0, c2 = 0, c3 = 0;
    check(QueryThreadCycleTime(GetCurrentThread(), &c1), "QueryThreadCycleTime: current thread");
    volatile unsigned long sink = 0;
    for (unsigned long i = 0; i < 20000000ul; i++)
        sink += i;
    check(QueryThreadCycleTime(GetCurrentThread(), &c2) && c2 > c1 && sink != 0, "QueryThreadCycleTime: advances with work");
    spin_stop = 0;
    HANDLE th = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    Sleep(100);
    check(th != NULL && QueryThreadCycleTime(th, &c3) && c3 > 0, "QueryThreadCycleTime: another thread");
    spin_stop = 1;
    if (th) {
        WaitForSingleObject(th, 5000);
        CloseHandle(th);
    }

    /* VirtualAllocEx and VirtualAllocExNuma of this process */
    unsigned char *mem = VirtualAllocEx(GetCurrentProcess(), NULL, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(mem != NULL, "VirtualAllocEx: this process");
    if (mem) {
        memset(mem, 0x5a, 65536);
        check(mem[1000] == 0x5a, "VirtualAllocEx: memory is usable");
        VirtualFree(mem, 0, MEM_RELEASE);
    }
    unsigned char *nmem = VirtualAllocExNuma(GetCurrentProcess(), NULL, 65536, MEM_RESERVE | MEM_COMMIT,
                                             PAGE_READWRITE, 0);
    check(nmem != NULL, "VirtualAllocExNuma: node 0");
    if (nmem) {
        nmem[7] = 1;
        VirtualFree(nmem, 0, MEM_RELEASE);
    }
    SetLastError(0);
    check(VirtualAllocExNuma(GetCurrentProcess(), NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 1) == NULL &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "VirtualAllocExNuma: node 1 fails");

    printf("done fails=%d\n", fails);
    fflush(stdout);
    return fails ? 1 : 0;
}
