/* kernel32: process statistics. The numbers come from /proc: statm for the memory sizes, status
 * for the peak working set and committed data, io for the I/O counters and stat for the page-fault
 * count. (Priority classes are in k32_proc.c and sync.c.) */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_ACCESS_DENIED 5

int aw_process_pid(HANDLE h); /* k32_proc.c */

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

API(kernel32, DWORD, GetProcessId, (HANDLE h))
{
    int pid = aw_process_pid(h);
    if (!pid)
        return fail(ERR_INVALID_HANDLE);
    return (DWORD)pid;
}

static int read_small(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return 0;
    buf[n] = 0;
    return 1;
}

/* a line of /proc/PID/status: "VmHWM:\t  1234 kB" */
static unsigned long long status_kb(const char *status, const char *name)
{
    size_t len = strlen(name);
    for (const char *p = status; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, name, len))
            return strtoull(p + len, NULL, 10);
    return 0;
}

/* statm: size resident shared text lib data dt (pages) */
static int statm_pages(pid_t pid, unsigned long long *size, unsigned long long *resident)
{
    char path[64], buf[256];
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    if (!read_small(path, buf, sizeof buf))
        return 0;
    return sscanf(buf, "%llu %llu", size, resident) == 2;
}

/* minflt and majflt are the 8th and 10th fields after the command name in /proc/PID/stat */
static unsigned long long page_faults(pid_t pid)
{
    char path[64], buf[2048];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (!read_small(path, buf, sizeof buf))
        return 0;
    char *close_paren = strrchr(buf, ')');
    if (!close_paren)
        return 0;
    char *p = close_paren + 2; /* state */
    while (*p && *p != ' ')
        p++;
    while (*p == ' ')
        p++;
    unsigned long long v, minflt = 0, majflt = 0;
    for (int field = 4; field <= 12 && p && *p; field++) {
        v = strtoull(p, &p, 10);
        if (field == 10)
            minflt = v;
        else if (field == 12)
            majflt = v;
        if (!*p || *p == '\n')
            break;
        p++;
    }
    return minflt + majflt;
}

/* IO_COUNTERS: six 64-bit values */
typedef struct {
    uint64_t ReadOperationCount, WriteOperationCount, OtherOperationCount;
    uint64_t ReadTransferCount, WriteTransferCount, OtherTransferCount;
} IO_COUNTERS_L;

API(kernel32, BOOL, GetProcessIoCounters, (HANDLE h, IO_COUNTERS_L *counters))
{
    int pid = aw_process_pid(h);
    if (!pid)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!counters)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char path[64], buf[1024];
    snprintf(path, sizeof path, "/proc/%d/io", pid);
    memset(counters, 0, sizeof *counters);
    if (!read_small(path, buf, sizeof buf))
        return fail(ERR_ACCESS_DENIED), FALSE;
    for (const char *p = buf; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        unsigned long long v = strtoull(p + strcspn(p, "0123456789"), NULL, 10);
        if (!strncmp(p, "syscr:", 6))
            counters->ReadOperationCount = v;
        else if (!strncmp(p, "syscw:", 6))
            counters->WriteOperationCount = v;
        else if (!strncmp(p, "rchar:", 6))
            counters->ReadTransferCount = v;
        else if (!strncmp(p, "wchar:", 6))
            counters->WriteTransferCount = v;
    }
    return TRUE;
}

/* PROCESS_MEMORY_COUNTERS: cb, PageFaultCount, then eight SIZE_T values (72 bytes on x64, 40 on
 * x86); _EX adds PrivateUsage */
#define PMC_SIZE (8 + 8 * sizeof(SIZE_T))
#define PMC_FIELD(p, i) (*(SIZE_T *)((p) + 8 + (i) * sizeof(SIZE_T)))
API(kernel32, BOOL, K32GetProcessMemoryInfo, (HANDLE h, void *counters, DWORD cb))
{
    int pid = aw_process_pid(h);
    if (!pid)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!counters || cb < PMC_SIZE)
        return fail(122), FALSE; /* ERROR_INSUFFICIENT_BUFFER */
    uint8_t *p = counters;
    memset(p, 0, PMC_SIZE);
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        page = 4096;
    unsigned long long size = 0, resident = 0;
    statm_pages((pid_t)pid, &size, &resident);
    char path[64], status[8192];
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    read_small(path, status, sizeof status);
    unsigned long long hwm_kb = status_kb(status, "VmHWM:");
    unsigned long long data_kb = status_kb(status, "VmData:");
    *(DWORD *)(p + 0) = PMC_SIZE;
    *(DWORD *)(p + 4) = (DWORD)page_faults((pid_t)pid);
    PMC_FIELD(p, 0) = (SIZE_T)(hwm_kb ? hwm_kb * 1024 : resident * (unsigned long long)page); /* PeakWorkingSetSize */
    PMC_FIELD(p, 1) = (SIZE_T)(resident * (unsigned long long)page);                            /* WorkingSetSize */
    PMC_FIELD(p, 6) = (SIZE_T)(data_kb * 1024);                                                 /* PagefileUsage */
    PMC_FIELD(p, 7) = (SIZE_T)(data_kb * 1024);                                                 /* PeakPagefileUsage */
    if (cb >= PMC_SIZE + sizeof(SIZE_T))
        PMC_FIELD(p, 8) = (SIZE_T)(data_kb * 1024);                                             /* PrivateUsage */
    return TRUE;
}

/* GetSystemTimes: the whole machine's idle, kernel and user time from /proc/stat (USER_HZ ticks).
 * As on Windows, the kernel time includes the idle time. */
API(kernel32, BOOL, GetSystemTimes, (FILETIME *idle, FILETIME *kernel, FILETIME *user))
{
    FILE *f = fopen("/proc/stat", "re");
    if (!f)
        return aw_set_last_error(ERR_ACCESS_DENIED), FALSE;
    unsigned long long u = 0, ni = 0, sy = 0, id = 0, io = 0, irq = 0, sirq = 0;
    int got = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu", &u, &ni, &sy, &id, &io, &irq, &sirq);
    fclose(f);
    if (got < 4)
        return aw_set_last_error(ERR_ACCESS_DENIED), FALSE;
    long hz = sysconf(_SC_CLK_TCK);
    uint64_t per = 10000000ull / (uint64_t)(hz > 0 ? hz : 100); /* 100 ns units per tick */
    uint64_t vi = (id + io) * per, vk = (sy + irq + sirq) * per + vi, vu = (u + ni) * per;
    if (idle)
        idle->dwLowDateTime = (DWORD)vi, idle->dwHighDateTime = (DWORD)(vi >> 32);
    if (kernel)
        kernel->dwLowDateTime = (DWORD)vk, kernel->dwHighDateTime = (DWORD)(vk >> 32);
    if (user)
        user->dwLowDateTime = (DWORD)vu, user->dwHighDateTime = (DWORD)(vu >> 32);
    return TRUE;
}
