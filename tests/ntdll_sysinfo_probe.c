/* ntdll NtQuerySystemInformation, checked on both architectures: the basic information, the time of
 * day, the process and thread list (the own entry, its threads, the chain's bounds, the image name),
 * the processor performance, the leap second flag, an unknown class, and the ZwQuerySystemInformation
 * alias. The structures are restated from the Windows layouts, with the 8-byte alignment that MSVC
 * gives 64-bit members on x86 (mingw's i686 GCC would align them to 4); their sizes are checked at
 * compile time. Prints "ok/FAIL <name>" and "done fails=N". */
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef long long i64a __attribute__((aligned(8)));
typedef unsigned long long u64a __attribute__((aligned(8)));

typedef struct {
    ULONG Reserved, TimerResolution, PageSize, NumberOfPhysicalPages, LowestPhysicalPageNumber,
        HighestPhysicalPageNumber, AllocationGranularity;
    ULONG_PTR MinimumUserModeAddress, MaximumUserModeAddress, ActiveProcessorsAffinityMask;
    CCHAR NumberOfProcessors;
} P_BASIC;

typedef struct {
    i64a BootTime, CurrentTime, TimeZoneBias;
    ULONG TimeZoneId, Reserved;
    u64a BootTimeBias, SleepTimeBias;
} P_TOD;

typedef struct {
    USHORT Length, MaximumLength;
    WCHAR *Buffer;
} P_US;

typedef struct {
    ULONG NextEntryOffset, NumberOfThreads;
    i64a WorkingSetPrivateSize;
    ULONG HardFaultCount, NumberOfThreadsHighWatermark;
    u64a CycleTime;
    i64a CreateTime, UserTime, KernelTime;
    P_US ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
    ULONG HandleCount, SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize, VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivatePageCount;
    i64a ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount, WriteTransferCount,
        OtherTransferCount;
} P_SPI;

typedef struct {
    i64a KernelTime, UserTime, CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    HANDLE ClientProcess, ClientThread;
    LONG Priority, BasePriority;
    ULONG ContextSwitchCount, ThreadState, WaitReason;
} P_STI;

typedef struct {
    i64a IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
} P_SPPI;

typedef struct {
    UCHAR Enabled;
    ULONG Flags;
} P_LEAP;

#define X64 (sizeof(void *) == 8)
_Static_assert(sizeof(P_BASIC) == (X64 ? 0x40 : 0x2C), "SYSTEM_BASIC_INFORMATION size");
_Static_assert(sizeof(P_TOD) == 0x30, "SYSTEM_TIMEOFDAY_INFORMATION size");
_Static_assert(sizeof(P_SPI) == (X64 ? 0x100 : 0xB8), "SYSTEM_PROCESS_INFORMATION size");
_Static_assert(offsetof(P_SPI, ImageName) == 56, "ImageName offset");
_Static_assert(sizeof(P_STI) == (X64 ? 0x50 : 0x40), "SYSTEM_THREAD_INFORMATION size");
_Static_assert(sizeof(P_SPPI) == 0x30, "SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION size");
_Static_assert(sizeof(P_LEAP) == 8, "SYSTEM_LEAP_SECOND_INFORMATION size");

typedef LONG(WINAPI *query_fn)(ULONG, PVOID, ULONG, PULONG);

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

#define ST_MISMATCH ((LONG)0xC0000004)
#define ST_INVALID_CLASS ((LONG)0xC0000003)

static WCHAR up(WCHAR c) { return c >= L'A' && c <= L'Z' ? (WCHAR)(c + 32) : c; }

/* the name's last characters match suffix, ignoring case */
static int ends_with_ci(const WCHAR *s, size_t n, const WCHAR *suffix)
{
    size_t m = wcslen(suffix);
    if (n < m)
        return 0;
    for (size_t i = 0; i < m; i++)
        if (up(s[n - m + i]) != up(suffix[i]))
            return 0;
    return 1;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    query_fn q = ntdll ? (query_fn)(void *)GetProcAddress(ntdll, "NtQuerySystemInformation") : NULL;
    query_fn zw = ntdll ? (query_fn)(void *)GetProcAddress(ntdll, "ZwQuerySystemInformation") : NULL;
    CHECK("export NtQuerySystemInformation", q != NULL);
    if (!q) {
        printf("done fails=%d\n", fails + 1);
        return 1;
    }
    CHECK("export ZwQuerySystemInformation is the same function", zw == q);

    SYSTEM_INFO si;
    GetSystemInfo(&si);

    /* basic information */
    P_BASIC b;
    ULONG rl = 0;
    memset(&b, 0, sizeof b);
    LONG st = q(0, &b, sizeof b, &rl);
    CHECK("basic information status and length", st == 0 && rl == sizeof b);
    CHECK("basic information page size 4096", b.PageSize == 4096);
    CHECK("basic information allocation granularity 64 KiB", b.AllocationGranularity == 65536);
    CHECK("basic information processors >= 1", b.NumberOfProcessors >= 1);
    CHECK("basic information processors match GetSystemInfo", (DWORD)b.NumberOfProcessors == si.dwNumberOfProcessors);
    CHECK("basic information physical pages", b.NumberOfPhysicalPages > 0);
    BYTE tiny[16];
    rl = 0;
    st = q(0, tiny, 4, &rl);
    CHECK("basic information short buffer", st == ST_MISMATCH && rl == sizeof b);
    CHECK("basic information retlen may be NULL", q(0, &b, sizeof b, NULL) == 0);

    /* time of day */
    P_TOD t;
    memset(&t, 0, sizeof t);
    rl = 0;
    st = q(3, &t, sizeof t, &rl);
    CHECK("time of day status and length", st == 0 && rl == sizeof t);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    long long now = (long long)(((u64a)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
    long long diff = (long long)t.CurrentTime - now;
    CHECK("time of day CurrentTime close to GetSystemTimeAsFileTime", diff > -20000000LL && diff < 20000000LL);
    CHECK("time of day boot time before now", t.BootTime > 0 && t.BootTime < t.CurrentTime);

    /* process list: a short buffer asks for more, a big enough one gets the chain */
    BYTE *buf = NULL;
    rl = 0;
    st = q(5, tiny, sizeof tiny, &rl);
    CHECK("process information short buffer status", st == ST_MISMATCH);
    CHECK("process information short buffer asks for a size", rl > sizeof tiny);
    ULONG cap = rl;
    for (int tries = 0; tries < 4; tries++) {
        buf = realloc(buf, cap);
        rl = 0;
        st = q(5, buf, cap, &rl);
        if (st != ST_MISMATCH)
            break;
        cap = rl; /* processes came and went between the calls: take the new size */
    }
    CHECK("process information status", st == 0);
    CHECK("process information length", rl > 0 && rl <= cap);

    DWORD me = GetCurrentProcessId(), mytid = GetCurrentThreadId();
    static const WCHAR probe_name[] = L"probe.exe";
    int walk_ok = 1, entries = 0, found = 0, named = 0, thread_seen = 0;
    ULONG nthreads = 0, off = 0;
    for (;;) {
        if (off + sizeof(P_SPI) > rl) {
            walk_ok = 0;
            break;
        }
        P_SPI *e = (P_SPI *)(buf + off);
        entries++;
        size_t hdr = sizeof(P_SPI) + (size_t)e->NumberOfThreads * sizeof(P_STI);
        if (off + hdr > rl || (e->NextEntryOffset && e->NextEntryOffset < hdr)) {
            walk_ok = 0;
            break;
        }
        if (e->UniqueProcessId == (HANDLE)(ULONG_PTR)me) {
            found = 1;
            nthreads = e->NumberOfThreads;
            P_STI *th = (P_STI *)(buf + off + sizeof(P_SPI));
            for (ULONG k = 0; k < nthreads; k++)
                if (th[k].ClientThread == (HANDLE)(ULONG_PTR)mytid)
                    thread_seen = 1;
            BYTE *nb = (BYTE *)e->ImageName.Buffer;
            if (nb && nb >= buf + off + hdr && nb + e->ImageName.MaximumLength <= buf + rl)
                named = ends_with_ci(e->ImageName.Buffer, e->ImageName.Length / sizeof(WCHAR), probe_name);
            else
                walk_ok = 0;
        }
        if (!e->NextEntryOffset)
            break;
        off += e->NextEntryOffset;
        if (off >= rl || entries > 100000) {
            walk_ok = 0;
            break;
        }
    }
    CHECK("process list chain stays inside the buffer", walk_ok && entries >= 1);
    CHECK("process list has an entry for this process", found);
    CHECK("own process entry has threads", nthreads >= 1);
    CHECK("own process entry lists this thread", thread_seen);
    CHECK("own process image name ends with probe.exe", named);
    free(buf);

    /* processor performance: one entry per processor */
    DWORD ncpu = si.dwNumberOfProcessors;
    P_SPPI *pp = malloc(ncpu * sizeof *pp);
    rl = 0;
    st = q(8, pp, ncpu * sizeof *pp, &rl);
    CHECK("processor performance: one entry per processor", st == 0 && rl == ncpu * sizeof *pp);
    int kern_ok = 1;
    for (DWORD k = 0; k < ncpu; k++)
        if (pp[k].KernelTime < pp[k].IdleTime)
            kern_ok = 0;
    CHECK("processor performance: kernel time includes idle time", kern_ok);
    rl = 0;
    st = q(8, pp, 1, &rl);
    CHECK("processor performance short buffer", st == ST_MISMATCH && rl == ncpu * sizeof *pp);
    free(pp);

    /* leap seconds */
    P_LEAP lp;
    memset(&lp, 0xAA, sizeof lp);
    rl = 0;
    st = q(206, &lp, sizeof lp, &rl);
    CHECK("leap second status and length", st == 0 && rl == sizeof lp);
    CHECK("leap second disabled", lp.Enabled == 0 && lp.Flags == 0);
    rl = 0;
    st = q(206, tiny, 1, &rl);
    CHECK("leap second short buffer", st == ST_MISMATCH && rl == sizeof lp);

    /* an unknown class */
    CHECK("unknown class", q(9999, &b, sizeof b, NULL) == ST_INVALID_CLASS);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
