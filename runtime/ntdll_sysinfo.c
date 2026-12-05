/* ntdll: NtQuerySystemInformation (ZwQuerySystemInformation is its alias) for the classes programs
 * read: basic information, time of day, the process and thread list, processor performance and the
 * leap second flag. The values come from Linux (/proc, sysconf) and from GetSystemInfo, so they agree
 * with the other kernel32 answers.
 *
 * The structures are the Windows (MSVC) layouts on both builds. 64-bit members are 8-byte aligned
 * (aw_i64 / aw_u64, as LARGE_INTEGER and ULONGLONG are on x86 Windows; GCC -m32 would align them to
 * 4), and pointer-sized members are pointer-sized. The _Static_asserts pin the sizes.
 * SYSTEM_PROCESS_INFORMATION here is the header only: the entry's SYSTEM_THREAD_INFORMATION array
 * starts at sizeof(SYSTEM_PROCESS_INFORMATION), and the ImageName characters follow the threads.
 *
 * The process list is read once per call into a snapshot, and the size and the filled entries are
 * made from that snapshot, so they always agree. The current process reports its Windows program
 * name (the base name of aw_exe_win); other processes report their Linux name (the comm in
 * /proc/PID/stat). Thread ids are Linux tids, which GetCurrentThreadId returns (sync.c). */
#include "aw.h"
#include <dirent.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define STATUS_SUCCESS 0
#define STATUS_ACCESS_VIOLATION ((LONG)0xC0000005u)
#define STATUS_INFO_LENGTH_MISMATCH ((LONG)0xC0000004u)
#define STATUS_INVALID_INFO_CLASS ((LONG)0xC0000003u)

#define CLASS_BASIC 0
#define CLASS_TIMEOFDAY 3
#define CLASS_PROCESS 5
#define CLASS_PROCESSOR_PERF 8
#define CLASS_LEAP_SECOND 206

#define HNS_PER_SEC 10000000ULL           /* 100 ns units per second */
#define FILETIME_UNIX_EPOCH 116444736000000000ULL /* 1601 -> 1970 in 100 ns units */
#define RES_COARSEST 156250u              /* the default timer resolution, 15.625 ms (ntdll_time.c) */
#define PROCESS_SLACK 8192                /* reported above the need with STATUS_INFO_LENGTH_MISMATCH */
#define MAX_CPUS 64                       /* GetSystemInfo never reports more */

typedef int64_t aw_i64 __attribute__((aligned(8)));
typedef uint64_t aw_u64 __attribute__((aligned(8)));

extern char aw_exe_win[4096];
void WINAPI __aw_kernel32_GetSystemInfo(void *si);

/* SYSTEM_INFO as GetSystemInfo fills it: 48 bytes on x64, 36 on x86 */
typedef struct {
    WORD ProcessorArchitecture, Reserved;
    DWORD PageSize;
    void *MinimumApplicationAddress, *MaximumApplicationAddress;
    ULONG_PTR ActiveProcessorMask;
    DWORD NumberOfProcessors, ProcessorType, AllocationGranularity;
    WORD ProcessorLevel, ProcessorRevision;
} aw_sysinfo;

typedef struct {
    ULONG Reserved, TimerResolution, PageSize, NumberOfPhysicalPages, LowestPhysicalPageNumber,
        HighestPhysicalPageNumber, AllocationGranularity;
    ULONG_PTR MinimumUserModeAddress, MaximumUserModeAddress, ActiveProcessorsAffinityMask;
    signed char NumberOfProcessors; /* CCHAR */
} SYSTEM_BASIC_INFORMATION;

typedef struct {
    aw_i64 BootTime, CurrentTime, TimeZoneBias;
    ULONG TimeZoneId, Reserved;
    aw_u64 BootTimeBias, SleepTimeBias;
} SYSTEM_TIMEOFDAY_INFORMATION;

typedef struct {
    USHORT Length, MaximumLength;
    WCHAR *Buffer;
} UNICODE_STRING;

/* the header of SYSTEM_PROCESS_INFORMATION; its threads follow it */
typedef struct {
    ULONG NextEntryOffset, NumberOfThreads;
    aw_i64 WorkingSetPrivateSize;
    ULONG HardFaultCount, NumberOfThreadsHighWatermark;
    aw_u64 CycleTime;
    aw_i64 CreateTime, UserTime, KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
    ULONG HandleCount, SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize, VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage,
        PrivatePageCount;
    aw_i64 ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount,
        WriteTransferCount, OtherTransferCount;
} SYSTEM_PROCESS_INFORMATION;

typedef struct {
    HANDLE UniqueProcess, UniqueThread;
} CLIENT_ID;

typedef struct {
    aw_i64 KernelTime, UserTime, CreateTime;
    ULONG WaitTime;
    void *StartAddress;
    CLIENT_ID ClientId;
    LONG Priority, BasePriority;
    ULONG ContextSwitchCount, ThreadState, WaitReason;
} SYSTEM_THREAD_INFORMATION;

typedef struct {
    aw_i64 IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
} SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION;

typedef struct {
    BYTE Enabled;
    ULONG Flags;
} SYSTEM_LEAP_SECOND_INFORMATION;

_Static_assert(sizeof(aw_sysinfo) == (AW_X86 ? 36 : 48), "SYSTEM_INFO size");
_Static_assert(sizeof(SYSTEM_BASIC_INFORMATION) == (AW_X86 ? 0x2C : 0x40), "SYSTEM_BASIC_INFORMATION size");
_Static_assert(sizeof(SYSTEM_TIMEOFDAY_INFORMATION) == 0x30, "SYSTEM_TIMEOFDAY_INFORMATION size");
_Static_assert(sizeof(SYSTEM_PROCESS_INFORMATION) == (AW_X86 ? 0xB8 : 0x100), "SYSTEM_PROCESS_INFORMATION size");
_Static_assert(offsetof(SYSTEM_PROCESS_INFORMATION, ImageName) == 56, "ImageName offset");
_Static_assert(offsetof(SYSTEM_PROCESS_INFORMATION, UniqueProcessId) == (AW_X86 ? 68 : 80), "UniqueProcessId offset");
_Static_assert(sizeof(SYSTEM_THREAD_INFORMATION) == (AW_X86 ? 0x40 : 0x50), "SYSTEM_THREAD_INFORMATION size");
_Static_assert(offsetof(SYSTEM_THREAD_INFORMATION, ClientId) == (AW_X86 ? 32 : 40), "ClientId offset");
_Static_assert(sizeof(SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION) == 0x30, "processor performance size");
_Static_assert(sizeof(SYSTEM_LEAP_SECOND_INFORMATION) == 8, "SYSTEM_LEAP_SECOND_INFORMATION size");

/* ---- /proc readers ------------------------------------------------------------------------ */

static uint64_t ticks_hns(uint64_t ticks)
{
    long hz = sysconf(_SC_CLK_TCK);
    return ticks * HNS_PER_SEC / (uint64_t)(hz > 0 ? hz : 100);
}

/* reads a whole small file (NUL-terminated); 0 when it cannot be read */
static size_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = 0;
    return n;
}

struct cpu_stat {
    uint64_t f[7]; /* user nice system idle iowait irq softirq, in clock ticks */
    int have;
};

struct host_stat {
    uint64_t btime;                 /* boot time, seconds since the Unix epoch; 0 when unknown */
    struct cpu_stat cpu[MAX_CPUS];  /* cpuN lines of /proc/stat */
};

/* /proc/stat, read line by line: its intr line can be longer than any buffer worth keeping */
static void read_host_stat(struct host_stat *h)
{
    memset(h, 0, sizeof *h);
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return;
    char line[512];
    int line_start = 1;
    while (fgets(line, sizeof line, f)) {
        int first = line_start; /* a piece after a long line's start is not a record */
        line_start = strchr(line, '\n') != NULL;
        if (!first)
            continue;
        if (!strncmp(line, "btime ", 6)) {
            h->btime = strtoull(line + 6, NULL, 10);
        } else if (!strncmp(line, "cpu", 3) && line[3] >= '0' && line[3] <= '9') {
            unsigned long k = strtoul(line + 3, NULL, 10);
            unsigned long long v[7] = {0};
            if (k < MAX_CPUS && sscanf(line, "%*s %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2],
                                       &v[3], &v[4], &v[5], &v[6]) >= 4) {
                struct cpu_stat *c = &h->cpu[k];
                for (int i = 0; i < 7; i++)
                    c->f[i] = v[i];
                c->have = 1;
            }
        }
    }
    fclose(f);
}

/* the boot time as FILETIME; /proc/uptime gives it when /proc/stat has no btime */
static uint64_t boot_ft(const struct host_stat *h, uint64_t now)
{
    if (h->btime)
        return h->btime * HNS_PER_SEC + FILETIME_UNIX_EPOCH;
    char buf[64];
    size_t n = slurp("/proc/uptime", buf, sizeof buf);
    uint64_t up = n ? strtoull(buf, NULL, 10) * HNS_PER_SEC : 0;
    return now > up ? now - up : 0;
}

struct pstat {
    char state;
    int ppid;
    uint64_t minflt, majflt, utime, stime, start; /* ticks; start is since boot */
    long threads;
};

/* /proc/PID/stat: the comm may hold spaces and parentheses, so the fields start after the last ')' */
static int parse_stat(const char *s, struct pstat *p, char *comm, size_t commcap)
{
    const char *open = strchr(s, '(');
    const char *close = strrchr(s, ')');
    if (!open || !close || close < open)
        return 0;
    if (comm) {
        size_t n = (size_t)(close - open - 1);
        if (n >= commcap)
            n = commcap - 1;
        memcpy(comm, open + 1, n);
        comm[n] = 0;
    }
    char state = 0;
    int ppid = 0;
    unsigned long long minflt = 0, majflt = 0, ut = 0, st = 0, start = 0;
    long threads = 0;
    int got = sscanf(close + 1,
                     " %c %d %*d %*d %*d %*d %*u %llu %*u %llu %*u %llu %llu %*d %*d %*d %*d %ld %*d %llu",
                     &state, &ppid, &minflt, &majflt, &ut, &st, &threads, &start);
    if (got != 8)
        return 0;
    p->state = state;
    p->ppid = ppid;
    p->minflt = minflt;
    p->majflt = majflt;
    p->utime = ut;
    p->stime = st;
    p->threads = threads;
    p->start = start;
    return 1;
}

/* the VmSize-style lines of /proc/PID/status, in bytes */
struct pmem {
    uint64_t vsize, vpeak, rss, rsspeak, vdata;
};

static void kb_line(const char *line, const char *key, uint64_t *out)
{
    size_t n = strlen(key);
    if (!strncmp(line, key, n))
        *out = strtoull(line + n, NULL, 10) * 1024;
}

static void read_status(int pid, struct pmem *m)
{
    memset(m, 0, sizeof *m);
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        kb_line(line, "VmSize:", &m->vsize);
        kb_line(line, "VmPeak:", &m->vpeak);
        kb_line(line, "VmRSS:", &m->rss);
        kb_line(line, "VmHWM:", &m->rsspeak);
        kb_line(line, "VmData:", &m->vdata);
    }
    fclose(f);
}

/* ---- the process snapshot --------------------------------------------------------------- */

struct proc {
    int pid, ppid;
    char name[256];
    uint64_t create, user, kern, minflt, majflt;
    DWORD handles;
    struct pmem mem;
    size_t thr0, nthr; /* this process's threads: snap.t[thr0 .. thr0 + nthr) */
};

struct thr {
    int tid;
    int running;
    uint64_t create, user, kern;
};

struct snap {
    struct proc *p;
    size_t np, pcap;
    struct thr *t;
    size_t nt, tcap;
};

static int reserve(void **arr, size_t *cap, size_t need, size_t sz)
{
    if (need <= *cap)
        return 1;
    size_t nc = *cap ? *cap : 64;
    while (nc < need)
        nc *= 2;
    void *p = realloc(*arr, nc * sz);
    if (!p)
        return 0;
    *arr = p;
    *cap = nc;
    return 1;
}

static int is_pid_name(const char *s) { return *s >= '0' && *s <= '9'; }

/* the file name part of a Windows path */
static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/')
            b = p + 1;
    return b;
}

/* open file descriptors: the entries of /proc/PID/fd (approximate for this process: the scan's own
 * directory descriptors are left out) */
static DWORD count_handles(int pid, int self)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/fd", pid);
    DIR *d = opendir(path);
    if (!d)
        return 0;
    DWORD n = 0;
    struct dirent *de;
    while ((de = readdir(d)))
        if (de->d_name[0] != '.')
            n++;
    closedir(d);
    if (pid == self && n >= 2)
        n -= 2; /* the open /proc and fd directories of this scan */
    return n;
}

static void collect(struct snap *s, uint64_t boot)
{
    DIR *d = opendir("/proc");
    if (!d)
        return;
    int self = getpid();
    char path[64], sbuf[1024];
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!is_pid_name(de->d_name))
            continue;
        int pid = atoi(de->d_name);
        snprintf(path, sizeof path, "/proc/%d/stat", pid);
        if (!slurp(path, sbuf, sizeof sbuf))
            continue; /* the process ended */
        struct pstat ps;
        char comm[256];
        if (!parse_stat(sbuf, &ps, comm, sizeof comm))
            continue;
        if (!reserve((void **)&s->p, &s->pcap, s->np + 1, sizeof *s->p))
            break;
        struct proc *p = &s->p[s->np++];
        memset(p, 0, sizeof *p);
        p->pid = pid;
        p->ppid = ps.ppid;
        p->create = boot + ticks_hns(ps.start);
        p->user = ticks_hns(ps.utime);
        p->kern = ticks_hns(ps.stime);
        p->minflt = ps.minflt;
        p->majflt = ps.majflt;
        if (pid == self && aw_exe_win[0])
            snprintf(p->name, sizeof p->name, "%.255s", base_name(aw_exe_win));
        else
            snprintf(p->name, sizeof p->name, "%.255s", comm);
        read_status(pid, &p->mem);
        p->handles = count_handles(pid, self);

        p->thr0 = s->nt;
        snprintf(path, sizeof path, "/proc/%d/task", pid);
        DIR *td = opendir(path);
        if (td) {
            struct dirent *te;
            while ((te = readdir(td))) {
                if (!is_pid_name(te->d_name))
                    continue;
                char tpath[320];
                snprintf(tpath, sizeof tpath, "/proc/%d/task/%s/stat", pid, te->d_name);
                if (!slurp(tpath, sbuf, sizeof sbuf))
                    continue;
                struct pstat ts;
                if (!parse_stat(sbuf, &ts, NULL, 0))
                    continue;
                if (!reserve((void **)&s->t, &s->tcap, s->nt + 1, sizeof *s->t))
                    break;
                struct thr *t = &s->t[s->nt++];
                t->tid = atoi(te->d_name);
                t->running = ts.state == 'R';
                t->create = boot + ticks_hns(ts.start);
                t->user = ticks_hns(ts.utime);
                t->kern = ticks_hns(ts.stime);
            }
            closedir(td);
        }
        p->nthr = s->nt - p->thr0;
    }
    closedir(d);
}

/* bytes of one entry: header, threads, then the NUL-terminated UTF-16 name; 8-byte aligned */
static size_t entry_size(const struct proc *p)
{
    size_t n = sizeof(SYSTEM_PROCESS_INFORMATION) + p->nthr * sizeof(SYSTEM_THREAD_INFORMATION) +
               (strlen(p->name) + 1) * sizeof(WCHAR);
    return (n + 7) & ~(size_t)7;
}

static void fill_processes(const struct snap *s, uint8_t *out)
{
    uint8_t *cur = out;
    for (size_t i = 0; i < s->np; i++) {
        const struct proc *p = &s->p[i];
        size_t sz = entry_size(p);
        SYSTEM_PROCESS_INFORMATION *e = (SYSTEM_PROCESS_INFORMATION *)cur;
        memset(e, 0, sizeof *e);
        e->NextEntryOffset = i + 1 < s->np ? (ULONG)sz : 0;
        e->NumberOfThreads = (ULONG)p->nthr;
        e->CreateTime = (aw_i64)p->create;
        e->UserTime = (aw_i64)p->user;
        e->KernelTime = (aw_i64)p->kern;
        e->HardFaultCount = (ULONG)p->majflt;
        e->PageFaultCount = (ULONG)(p->minflt + p->majflt);
        e->BasePriority = 8;
        e->UniqueProcessId = (HANDLE)(uintptr_t)p->pid;
        e->InheritedFromUniqueProcessId = (HANDLE)(uintptr_t)p->ppid;
        e->HandleCount = p->handles;
        e->SessionId = 1; /* an interactive session: there is no session model on Linux */
        e->PeakVirtualSize = p->mem.vpeak;
        e->VirtualSize = p->mem.vsize;
        e->PeakWorkingSetSize = p->mem.rsspeak;
        e->WorkingSetSize = p->mem.rss;
        /* No commit charge exists on Linux: the private writable data (VmData) stands for it */
        e->PrivatePageCount = p->mem.vdata;
        e->PagefileUsage = p->mem.vdata;
        e->PeakPagefileUsage = p->mem.vdata;

        SYSTEM_THREAD_INFORMATION *t = (SYSTEM_THREAD_INFORMATION *)(cur + sizeof *e);
        for (size_t k = 0; k < p->nthr; k++, t++) {
            const struct thr *src = &s->t[p->thr0 + k];
            memset(t, 0, sizeof *t);
            t->KernelTime = (aw_i64)src->kern;
            t->UserTime = (aw_i64)src->user;
            t->CreateTime = (aw_i64)src->create;
            t->ClientId.UniqueProcess = (HANDLE)(uintptr_t)p->pid;
            t->ClientId.UniqueThread = (HANDLE)(uintptr_t)src->tid;
            t->Priority = 8;
            t->BasePriority = 8;
            t->ThreadState = src->running ? 2 : 5; /* Running / Waiting */
        }

        WCHAR *nm = (WCHAR *)(cur + sizeof *e + p->nthr * sizeof(SYSTEM_THREAD_INFORMATION));
        size_t len = strlen(p->name);
        for (size_t j = 0; j < len; j++)
            nm[j] = (unsigned char)p->name[j];
        nm[len] = 0;
        e->ImageName.Length = (USHORT)(len * sizeof(WCHAR));
        e->ImageName.MaximumLength = (USHORT)((len + 1) * sizeof(WCHAR));
        e->ImageName.Buffer = nm;
        cur += sz;
    }
}

/* ---- the classes -------------------------------------------------------------------------- */

/* the size check every class shares: a short buffer gets STATUS_INFO_LENGTH_MISMATCH and the size it
 * needs (plus extra, for lists that change between calls); otherwise *retlen is the size used */
static LONG room(const void *info, ULONG len, ULONG *retlen, size_t need, ULONG extra)
{
    if (len < need) {
        if (retlen)
            *retlen = (ULONG)(need + extra);
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    if (retlen)
        *retlen = (ULONG)need;
    return info ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
}

static LONG basic_info(void *info, ULONG len, ULONG *retlen)
{
    aw_sysinfo si;
    memset(&si, 0, sizeof si);
    __aw_kernel32_GetSystemInfo(&si);
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    uint64_t phys = pages > 0 && psz > 0 ? (uint64_t)pages * (uint64_t)psz / si.PageSize : 0;
    SYSTEM_BASIC_INFORMATION bi;
    memset(&bi, 0, sizeof bi);
    bi.TimerResolution = RES_COARSEST;
    bi.PageSize = si.PageSize;
    bi.NumberOfPhysicalPages = (ULONG)(phys > 0xffffffffu ? 0xffffffffu : phys);
    bi.LowestPhysicalPageNumber = 1;
    bi.HighestPhysicalPageNumber = bi.NumberOfPhysicalPages;
    bi.AllocationGranularity = si.AllocationGranularity;
    bi.MinimumUserModeAddress = (ULONG_PTR)si.MinimumApplicationAddress;
    bi.MaximumUserModeAddress = (ULONG_PTR)si.MaximumApplicationAddress;
    bi.ActiveProcessorsAffinityMask = si.ActiveProcessorMask;
    bi.NumberOfProcessors = (signed char)si.NumberOfProcessors;
    LONG st = room(info, len, retlen, sizeof bi, 0);
    if (st == STATUS_SUCCESS)
        memcpy(info, &bi, sizeof bi);
    return st;
}

static LONG timeofday_info(void *info, ULONG len, ULONG *retlen)
{
    struct host_stat h;
    read_host_stat(&h);
    uint64_t now = aw_now_filetime();
    SYSTEM_TIMEOFDAY_INFORMATION ti;
    memset(&ti, 0, sizeof ti);
    ti.BootTime = (aw_i64)boot_ft(&h, now);
    ti.CurrentTime = (aw_i64)now;
    time_t secs = time(NULL);
    struct tm tm;
    localtime_r(&secs, &tm);
    ti.TimeZoneBias = -(aw_i64)tm.tm_gmtoff * (aw_i64)HNS_PER_SEC; /* UTC minus local, as Windows keeps it */
    ti.TimeZoneId = tm.tm_isdst > 0 ? 2 : 1; /* TIME_ZONE_ID_DAYLIGHT / _STANDARD */
    LONG st = room(info, len, retlen, sizeof ti, 0);
    if (st == STATUS_SUCCESS)
        memcpy(info, &ti, sizeof ti);
    return st;
}

static LONG process_info(void *info, ULONG len, ULONG *retlen)
{
    struct host_stat h;
    read_host_stat(&h);
    struct snap s;
    memset(&s, 0, sizeof s);
    collect(&s, boot_ft(&h, aw_now_filetime()));
    size_t need = 0;
    for (size_t i = 0; i < s.np; i++)
        need += entry_size(&s.p[i]);
    LONG st = room(info, len, retlen, need, PROCESS_SLACK);
    if (st == STATUS_SUCCESS)
        fill_processes(&s, info);
    free(s.p);
    free(s.t);
    return st;
}

static LONG processor_perf_info(void *info, ULONG len, ULONG *retlen)
{
    aw_sysinfo si;
    memset(&si, 0, sizeof si);
    __aw_kernel32_GetSystemInfo(&si);
    ULONG n = si.NumberOfProcessors;
    LONG st = room(info, len, retlen, (size_t)n * sizeof(SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION), 0);
    if (st != STATUS_SUCCESS)
        return st;
    struct host_stat h;
    read_host_stat(&h);
    SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION *o = info;
    for (ULONG k = 0; k < n; k++) {
        uint64_t f[7] = {0};
        if (k < MAX_CPUS && h.cpu[k].have)
            memcpy(f, h.cpu[k].f, sizeof f);
        uint64_t user = f[0] + f[1], sys = f[2], idle = f[3], iowait = f[4], irq = f[5], sirq = f[6];
        /* Windows: KernelTime includes the idle, DPC and interrupt time; IdleTime counts iowait too */
        memset(&o[k], 0, sizeof o[k]);
        o[k].IdleTime = (aw_i64)ticks_hns(idle + iowait);
        o[k].UserTime = (aw_i64)ticks_hns(user);
        o[k].KernelTime = (aw_i64)ticks_hns(sys + irq + sirq + idle + iowait);
        o[k].DpcTime = (aw_i64)ticks_hns(sirq);
        o[k].InterruptTime = (aw_i64)ticks_hns(irq);
        o[k].InterruptCount = 0; /* the per-CPU count is not in /proc/stat */
    }
    return STATUS_SUCCESS;
}

static LONG leap_second_info(void *info, ULONG len, ULONG *retlen)
{
    SYSTEM_LEAP_SECOND_INFORMATION li;
    memset(&li, 0, sizeof li); /* no leap second is scheduled, and the flags are unused */
    LONG st = room(info, len, retlen, sizeof li, 0);
    if (st == STATUS_SUCCESS)
        memcpy(info, &li, sizeof li);
    return st;
}

API(ntdll, LONG, NtQuerySystemInformation, (ULONG cls, void *info, ULONG len, ULONG *retlen))
{
    switch (cls) {
    case CLASS_BASIC:
        return basic_info(info, len, retlen);
    case CLASS_TIMEOFDAY:
        return timeofday_info(info, len, retlen);
    case CLASS_PROCESS:
        return process_info(info, len, retlen);
    case CLASS_PROCESSOR_PERF:
        return processor_perf_info(info, len, retlen);
    case CLASS_LEAP_SECOND:
        return leap_second_info(info, len, retlen);
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}

ALIAS(ntdll, ZwQuerySystemInformation, __aw_ntdll_NtQuerySystemInformation)
