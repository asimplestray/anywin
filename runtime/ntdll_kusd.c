/* anywin runtime - KUSER_SHARED_DATA, the read-only page Windows maps at 0x7ffe0000 in every process.
 *
 * Code reads the system time, tick count, time zone bias, Windows version, processor features and
 * the like straight from this page instead of calling an API (the page is part of the Windows ABI;
 * compilers inline some reads, protection layers read it to fingerprint the system). The runtime
 * reserves the page at startup with no access, so a program that never reads it pays nothing. The
 * first read faults: the fault handler (seh.c) calls aw_kusd_fault, which fills the page, makes it
 * readable and wakes an updater thread that keeps the time fields current at the Windows clock tick
 * (15.625 ms). The page is a memfd mapped twice: read-only at 0x7ffe0000 for the program, writable
 * elsewhere for the runtime, so updates need no mprotect (and no TLB shootdown on every tick).
 * The time fields are KSYSTEM_TIME triples written in the Windows order (High2Time,
 * LowPart, High1Time) so readers that loop until High1Time == High2Time see consistent values. */
#include "aw.h"
#include <linux/futex.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define KUSD_ADDR 0x7ffe0000ul
#define KUSD_SIZE 0x1000ul
#define TICK_100NS 156250 /* 15.625 ms */

extern BOOL WINAPI __aw_kernel32_IsProcessorFeaturePresent(DWORD feature);
extern BOOL WINAPI __aw_kernel32_QueryPerformanceFrequency(int64_t *freq);

static uint8_t *view;         /* the program's read-only mapping at 0x7ffe0000, NULL when the address was taken */
static uint8_t *kusd;         /* the runtime's writable mapping of the same page */
static int enable_lock;
static volatile int enabled;  /* filled and readable; the updater runs */
static int updater_futex;     /* 0 until the first fault wakes the updater */

static void ksystem_time_set(size_t off, uint64_t v)
{
    volatile uint32_t *p = (volatile uint32_t *)(kusd + off);
    p[2] = (uint32_t)(v >> 32); /* High2Time */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[0] = (uint32_t)v; /* LowPart */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[1] = (uint32_t)(v >> 32); /* High1Time */
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* the time fields, written through the runtime's mapping */
static void update_times(void)
{
    uint64_t interrupt = mono_ns() / 100; /* 100 ns since boot: the clock GetTickCount counts from */
    uint64_t ticks = interrupt / TICK_100NS;
    ksystem_time_set(0x008, interrupt);         /* InterruptTime */
    ksystem_time_set(0x014, aw_now_filetime()); /* SystemTime (UTC FILETIME) */
    ksystem_time_set(0x320, ticks);             /* TickCount (15.625 ms ticks) */
    *(volatile uint32_t *)(kusd + 0x000) = (uint32_t)ticks; /* TickCountLowDeprecated */
    struct tm lt;
    time_t now = time(NULL);
    localtime_r(&now, &lt);
    ksystem_time_set(0x020, (uint64_t)(-(int64_t)lt.tm_gmtoff * 10000000)); /* TimeZoneBias: UTC - local */
}

static void fill_static(void)
{
    *(uint32_t *)(kusd + 0x004) = 0x0fa00000; /* TickCountMultiplier: 15.625 * 2^24 */
    *(uint16_t *)(kusd + 0x02c) = AW_X86 ? 0x14c : 0x8664; /* ImageNumberLow */
    *(uint16_t *)(kusd + 0x02e) = AW_X86 ? 0x14c : 0x8664; /* ImageNumberHigh */
    static const char root[] = "C:\\Windows";
    for (size_t i = 0; i < sizeof root; i++)
        ((WCHAR *)(kusd + 0x030))[i] = (WCHAR)root[i]; /* NtSystemRoot */
    *(uint32_t *)(kusd + 0x238) = 0x10;       /* MaxStackTraceDepth */
    *(uint32_t *)(kusd + 0x260) = 19045;      /* NtBuildNumber (the version the PEB reports) */
    *(uint32_t *)(kusd + 0x264) = 1;          /* NtProductType: NtProductWinNt */
    *(uint8_t *)(kusd + 0x268) = 1;           /* ProductTypeIsValid */
    *(uint16_t *)(kusd + 0x26a) = AW_X86 ? 0 : 9; /* NativeProcessorArchitecture: INTEL / AMD64 */
    *(uint32_t *)(kusd + 0x26c) = 10;         /* NtMajorVersion */
    *(uint32_t *)(kusd + 0x270) = 0;          /* NtMinorVersion */
    for (DWORD f = 0; f < 64; f++)
        kusd[0x274 + f] = __aw_kernel32_IsProcessorFeaturePresent(f) ? 1 : 0; /* ProcessorFeatures */
    *(uint32_t *)(kusd + 0x2d0) = 0x110;      /* SuiteMask: VER_SUITE_SINGLEUSERTS | VER_SUITE_TERMINAL */
    *(uint8_t *)(kusd + 0x2d4) = 0;           /* KdDebuggerEnabled */
    *(uint32_t *)(kusd + 0x2d8) = 1;          /* ActiveConsoleId */
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0)
        *(uint32_t *)(kusd + 0x2e8) = (uint32_t)((uint64_t)pages * (uint64_t)psz / 4096); /* NumberOfPhysicalPages */
    *(uint64_t *)(kusd + 0x2f8) = 0xc3;       /* TestRetInstruction: ret */
    int64_t qf = 0;
    __aw_kernel32_QueryPerformanceFrequency(&qf);
    *(int64_t *)(kusd + 0x300) = qf;          /* QpcFrequency */
    *(uint32_t *)(kusd + 0x308) = 1;          /* SystemCall: the syscall instruction is used */
    *(uint32_t *)(kusd + 0x330) = (uint32_t)(mono_ns() ^ (uint64_t)getpid() * 2654435761u); /* Cookie */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    *(uint32_t *)(kusd + 0x3c0) = ncpu > 0 ? (uint32_t)ncpu : 1; /* ActiveProcessorCount */
    *(uint8_t *)(kusd + 0x3c4) = 1;           /* ActiveGroupCount */
}

static void *updater(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&updater_futex, __ATOMIC_ACQUIRE))
        syscall(SYS_futex, &updater_futex, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    for (;;) {
        struct timespec d = {0, TICK_100NS * 100};
        nanosleep(&d, NULL);
        update_times();
    }
    return NULL;
}

/* startup (start.c): the two mappings of the page and the (sleeping) updater thread */
void aw_kusd_init(void)
{
    int fd = (int)syscall(SYS_memfd_create, "kuser_shared_data", 1u /* MFD_CLOEXEC */);
    if (fd < 0)
        return;
    if (ftruncate(fd, KUSD_SIZE)) {
        close(fd);
        return;
    }
    void *rw = mmap(NULL, KUSD_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void *ro = mmap((void *)KUSD_ADDR, KUSD_SIZE, PROT_NONE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    close(fd);
    if (rw == MAP_FAILED || ro != (void *)KUSD_ADDR) {
        if (rw != MAP_FAILED)
            munmap(rw, KUSD_SIZE);
        if (ro != MAP_FAILED)
            munmap(ro, KUSD_SIZE);
        return;
    }
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 * 1024);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    if (pthread_create(&t, &at, updater, NULL) == 0) {
        kusd = rw;
        view = ro;
    } else { /* without the updater the times would freeze: leave the address unmapped */
        munmap(rw, KUSD_SIZE);
        munmap(ro, KUSD_SIZE);
    }
    pthread_attr_destroy(&at);
}

/* Fault handler hook (seh.c): a read of the page before it was enabled. Fills it, makes the program's
 * view readable and starts the updater; returns 1 when the faulting access can be retried. Only
 * async-signal-safe calls: mprotect, clock_gettime, futex. (localtime_r in update_times is not, but
 * its time zone data was loaded by the runtime before any program code ran.) */
int aw_kusd_fault(const void *addr)
{
    uintptr_t a = (uintptr_t)addr;
    if (!view || a < KUSD_ADDR || a >= KUSD_ADDR + KUSD_SIZE)
        return 0;
    if (__atomic_load_n(&enabled, __ATOMIC_ACQUIRE))
        return 0; /* readable already: this is a write, which faults on Windows too */
    while (__atomic_exchange_n(&enable_lock, 1, __ATOMIC_ACQUIRE)) /* two threads at once: one fills */
        ;
    if (!enabled) {
        fill_static();
        update_times();
        mprotect(view, KUSD_SIZE, PROT_READ);
        __atomic_store_n(&enabled, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&updater_futex, 1, __ATOMIC_RELEASE);
        syscall(SYS_futex, &updater_futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
    __atomic_store_n(&enable_lock, 0, __ATOMIC_RELEASE);
    return 1;
}
