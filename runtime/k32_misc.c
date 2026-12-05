/* kernel32: global and local memory, pointer encoding, debugger and CPU queries, time conversions,
 * directory and current-directory calls, FormatMessageA, Beep and the unwind entry points.
 *
 * GMEM_MOVEABLE and LMEM_MOVEABLE allocations get a small header that GlobalLock resolves to the
 * data block (lock counts are kept); every other allocation is a plain heap block whose handle is
 * its address, as on Windows. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_INVALID_PARAMETER 87
#define GMEM_MOVEABLE 0x0002u
#define GMEM_ZEROINIT 0x0040u

DWORD WINAPI __aw_kernel32_FormatMessageW(DWORD flags, const void *src, DWORD id, DWORD lang, WCHAR *buf, DWORD size,
                                          void *args);
DWORD WINAPI __aw_kernel32_GetTempPathW(DWORD len, WCHAR *buf);
DWORD WINAPI __aw_kernel32_GetCurrentDirectoryW(DWORD len, WCHAR *buf);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static DWORD fail_errno(void)
{
    return fail(aw_errno_to_win(errno));
}

/* ---- global and local memory ------------------------------------------------ */
struct moveable {
    void *ptr;
    SIZE_T size;
    unsigned locks;
    struct moveable *next;
};

static struct moveable *moveables;
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

static struct moveable *find_moveable(void *h)
{
    for (struct moveable *m = moveables; m; m = m->next)
        if (m == h)
            return m;
    return NULL;
}

static void *alloc_mem(DWORD flags, SIZE_T bytes)
{
    void *p = (flags & GMEM_ZEROINIT) ? calloc(1, bytes ? bytes : 1) : malloc(bytes ? bytes : 1);
    if (!p) {
        fail(ERR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (!(flags & GMEM_MOVEABLE))
        return p;
    struct moveable *m = malloc(sizeof *m);
    if (!m) {
        free(p);
        fail(ERR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    m->ptr = p;
    m->size = bytes;
    m->locks = 0;
    pthread_mutex_lock(&mem_lock);
    m->next = moveables;
    moveables = m;
    pthread_mutex_unlock(&mem_lock);
    return m;
}

static void *free_mem(void *h)
{
    if (!h)
        return NULL;
    pthread_mutex_lock(&mem_lock);
    struct moveable *m = find_moveable(h);
    if (m) {
        for (struct moveable **pp = &moveables; *pp; pp = &(*pp)->next)
            if (*pp == m) {
                *pp = m->next;
                break;
            }
    }
    pthread_mutex_unlock(&mem_lock);
    if (m) {
        free(m->ptr);
        free(m);
    } else {
        free(h);
    }
    return NULL;
}

static void *lock_mem(void *h)
{
    if (!h)
        return fail(ERR_INVALID_HANDLE), NULL;
    pthread_mutex_lock(&mem_lock);
    struct moveable *m = find_moveable(h);
    void *p = m ? m->ptr : h;
    if (m)
        m->locks++;
    pthread_mutex_unlock(&mem_lock);
    return p;
}

static BOOL unlock_mem(void *h)
{
    if (!h)
        return fail(ERR_INVALID_HANDLE), FALSE;
    pthread_mutex_lock(&mem_lock);
    struct moveable *m = find_moveable(h);
    int still = 0;
    if (m && m->locks) {
        m->locks--;
        still = m->locks != 0;
    }
    pthread_mutex_unlock(&mem_lock);
    if (still)
        return TRUE;
    aw_set_last_error(0); /* unlocked: GetLastError reports NO_ERROR */
    return FALSE;
}

/* GlobalReAlloc / LocalReAlloc. A moveable block keeps its handle and its memory may move. A fixed
 * block moves only when GMEM_MOVEABLE is passed, otherwise it must fit where it is. GMEM_ZEROINIT
 * clears the bytes past the old size; GMEM_MODIFY changes only the flags (a no-op here). */
#ifndef GMEM_MODIFY
#define GMEM_MODIFY 0x80
#endif
static void *realloc_mem(void *h, SIZE_T bytes, DWORD flags)
{
    if (!h)
        return fail(ERR_INVALID_HANDLE), NULL;
    if (flags & GMEM_MODIFY)
        return h;
    SIZE_T want = bytes ? bytes : 1;
    pthread_mutex_lock(&mem_lock);
    struct moveable *m = find_moveable(h);
    if (m) {
        void *p = realloc(m->ptr, want);
        if (!p) {
            pthread_mutex_unlock(&mem_lock);
            return fail(ERR_NOT_ENOUGH_MEMORY), NULL;
        }
        if ((flags & GMEM_ZEROINIT) && want > m->size)
            memset((char *)p + m->size, 0, want - m->size);
        m->ptr = p;
        m->size = bytes;
        pthread_mutex_unlock(&mem_lock);
        return h;
    }
    pthread_mutex_unlock(&mem_lock);
    SIZE_T old = malloc_usable_size(h);
    if (want <= old) /* fits in place */
        return h;
    if (!(flags & GMEM_MOVEABLE))
        return fail(ERR_NOT_ENOUGH_MEMORY), NULL;
    void *p = realloc(h, want);
    if (!p)
        return fail(ERR_NOT_ENOUGH_MEMORY), NULL;
    if (flags & GMEM_ZEROINIT)
        memset((char *)p + old, 0, want - old);
    return p;
}

API(kernel32, HGLOBAL, GlobalAlloc, (DWORD flags, SIZE_T bytes)) { return alloc_mem(flags, bytes); }
API(kernel32, HGLOBAL, GlobalReAlloc, (HGLOBAL h, SIZE_T bytes, DWORD flags)) { return realloc_mem(h, bytes, flags); }
API(kernel32, HGLOBAL, GlobalFree, (HGLOBAL h)) { return free_mem(h); }
API(kernel32, LPVOID, GlobalLock, (HGLOBAL h)) { return lock_mem(h); }
API(kernel32, BOOL, GlobalUnlock, (HGLOBAL h)) { return unlock_mem(h); }
/* Size of a global block: the requested size for GMEM_MOVEABLE handles, the usable heap size otherwise */
API(kernel32, SIZE_T, GlobalSize, (HGLOBAL h))
{
    if (!h)
        return fail(ERR_INVALID_HANDLE), 0;
    pthread_mutex_lock(&mem_lock);
    struct moveable *m = find_moveable(h);
    SIZE_T n = m ? m->size : 0;
    pthread_mutex_unlock(&mem_lock);
    return m ? n : malloc_usable_size(h);
}
API(kernel32, HLOCAL, LocalAlloc, (DWORD flags, SIZE_T bytes)) { return alloc_mem(flags, bytes); }
API(kernel32, HLOCAL, LocalReAlloc, (HLOCAL h, SIZE_T bytes, DWORD flags)) { return realloc_mem(h, bytes, flags); }
API(kernel32, HLOCAL, LocalFree, (HLOCAL h)) { return free_mem(h); }
API(kernel32, LPVOID, LocalLock, (HLOCAL h)) { return lock_mem(h); }
API(kernel32, BOOL, LocalUnlock, (HLOCAL h)) { return unlock_mem(h); }
ALIAS(kernel32, LocalSize, __aw_kernel32_GlobalSize); /* local and global blocks are the same allocation */

/* HeapWalk: the heaps are the C allocator's, whose blocks cannot be enumerated: a walk sees no entry */
API(kernel32, BOOL, HeapWalk, (HANDLE heap, void *entry))
{
    if (!heap || !entry)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    return fail(259 /* ERROR_NO_MORE_ITEMS */), FALSE;
}

API(kernel32, SIZE_T, HeapSize, (HANDLE heap, DWORD flags, const void *mem))
{
    (void)heap;
    (void)flags;
    if (!mem)
        return fail(ERR_INVALID_PARAMETER), (SIZE_T)-1;
    /* the C allocator does not keep the requested size; the usable size is at least that */
    return malloc_usable_size((void *)mem);
}

/* MEMORYSTATUS: all sizes are SIZE_T on x64 */
typedef struct {
    DWORD dwLength, dwMemoryLoad;
    SIZE_T dwTotalPhys, dwAvailPhys, dwTotalPageFile, dwAvailPageFile, dwTotalVirtual, dwAvailVirtual;
} MEMORYSTATUS_L;

API(kernel32, void, GlobalMemoryStatus, (MEMORYSTATUS_L * ms))
{
    if (!ms)
        return;
    SIZE_T page = (SIZE_T)sysconf(_SC_PAGESIZE);
    SIZE_T total = (SIZE_T)sysconf(_SC_PHYS_PAGES) * page;
    SIZE_T avail = (SIZE_T)sysconf(_SC_AVPHYS_PAGES) * page;
    ms->dwLength = sizeof *ms;
    ms->dwTotalPhys = total;
    ms->dwAvailPhys = avail;
    ms->dwMemoryLoad = total ? (DWORD)((total - avail) * 100 / total) : 0;
    ms->dwTotalPageFile = 0;
    ms->dwAvailPageFile = 0;
    ms->dwTotalVirtual = (SIZE_T)(aw_va_limit() - 0x20000); /* user address space */
    ms->dwAvailVirtual = ms->dwTotalVirtual;
}

/* ---- pointer encoding ------------------------------------------------------- */
/* Encoded pointers are the pointer xor a per-process cookie: enough to keep raw pointers out of
 * memory, which is what callers rely on (the Windows cookie is also process-private). */
static uintptr_t cookie_value;
static pthread_once_t cookie_once = PTHREAD_ONCE_INIT;

static void init_cookie(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    cookie_value = (uintptr_t)((uint64_t)getpid() << 32) ^ (uintptr_t)ts.tv_nsec ^ ((uintptr_t)ts.tv_sec * 0x9E3779B97F4A7C15ull);
}

static uintptr_t pointer_cookie(void)
{
    pthread_once(&cookie_once, init_cookie);
    return cookie_value;
}

API(kernel32, LPVOID, EncodePointer, (void *p)) { return (void *)((uintptr_t)p ^ pointer_cookie()); }
API(kernel32, LPVOID, DecodePointer, (void *p)) { return (void *)((uintptr_t)p ^ pointer_cookie()); }

/* ---- debugger and processor queries ------------------------------------------ */
API(kernel32, BOOL, IsDebuggerPresent, (void)) { return FALSE; }

API(kernel32, void, OutputDebugStringW, (const WCHAR *s))
{
    /* with no debugger attached Windows discards the text; the runtime shows it under AW_DEBUG */
    if (!aw_debug || !s)
        return;
    char *u = aw_w2u(s, -1);
    if (u)
        fprintf(stderr, "[debug] %s", u);
    free(u);
}

API(kernel32, BOOL, IsProcessorFeaturePresent, (DWORD feature))
{
    __builtin_cpu_init();
    switch (feature) {
    case 2: /* PF_COMPARE_EXCHANGE_DOUBLE */
    case 8: /* PF_RDTSC_INSTRUCTION_AVAILABLE */
    case 12: /* PF_NX_ENABLED */
    case 14: /* PF_COMPARE_EXCHANGE128 */
    case 15: /* PF_COMPARE64_EXCHANGE128 */
        return TRUE;
    case 3: return __builtin_cpu_supports("mmx");
    case 6: return __builtin_cpu_supports("sse");          /* PF_XMMI_INSTRUCTIONS_AVAILABLE */
    case 10: return __builtin_cpu_supports("sse2");         /* PF_XMMI64_INSTRUCTIONS_AVAILABLE */
    case 13: return __builtin_cpu_supports("sse3");         /* PF_SSE3_INSTRUCTIONS_AVAILABLE */
    case 36: return __builtin_cpu_supports("ssse3");        /* PF_SSSE3_INSTRUCTIONS_AVAILABLE */
    case 37: return __builtin_cpu_supports("sse4.1");       /* PF_SSE4_1_INSTRUCTIONS_AVAILABLE */
    case 38: return __builtin_cpu_supports("sse4.2");       /* PF_SSE4_2_INSTRUCTIONS_AVAILABLE */
    case 39: return __builtin_cpu_supports("avx");          /* PF_AVX_INSTRUCTIONS_AVAILABLE */
    case 40: return __builtin_cpu_supports("avx2");         /* PF_AVX2_INSTRUCTIONS_AVAILABLE */
    default: return FALSE;
    }
}

/* Sound hardware is not reached from the runtime: the call validates its arguments as Windows
 * does and reports success, so programs that beep for feedback keep running. */
API(kernel32, BOOL, Beep, (DWORD freq, DWORD dur))
{
    (void)dur;
    if (freq < 37 || freq > 32767)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    return TRUE;
}

/* ---- unwinding ----------------------------------------------------------------- */
/* module lookup by program counter: the module table answers (modules.c) */
void *WINAPI __aw_ntdll_RtlPcToFileHeader(void *pc, void **base);
API(kernel32, void *, RtlPcToFileHeader, (void *pc, void **base))
{
    return __aw_ntdll_RtlPcToFileHeader(pc, base);
}

/* ---- time ------------------------------------------------------------------------- */
static uint64_t ft_value(FILETIME f) { return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime; }

static void ft_store(FILETIME *f, uint64_t v)
{
    f->dwLowDateTime = (DWORD)v;
    f->dwHighDateTime = (DWORD)(v >> 32);
}

API(kernel32, void, GetSystemTimeAsFileTime, (FILETIME * ft)) { ft_store(ft, aw_now_filetime()); }

/* the 100 ns resolution of GetSystemTimeAsFileTime is as precise as this clock gets */
API(kernel32, void, GetSystemTimePreciseAsFileTime, (FILETIME * ft)) { ft_store(ft, aw_now_filetime()); }

API(kernel32, LONG, CompareFileTime, (const FILETIME *a, const FILETIME *b))
{
    uint64_t x = ft_value(*a), y = ft_value(*b);
    return x < y ? -1 : x > y ? 1 : 0;
}

typedef struct {
    LONG Bias;
    WCHAR StandardName[32];
    SYSTEMTIME StandardDate;
    LONG StandardBias;
    WCHAR DaylightName[32];
    SYSTEMTIME DaylightDate;
    LONG DaylightBias;
} tz_info_l;

DWORD WINAPI __aw_kernel32_GetTimeZoneInformation(tz_info_l *tzi);

/* UTC calendar fields to local fields: the zone given (NULL = the process zone) supplies the offset */
API(kernel32, BOOL, SystemTimeToTzSpecificLocalTime, (const void *tz, const SYSTEMTIME *utc, SYSTEMTIME *local))
{
    if (!utc || !local)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct tm t = {0};
    t.tm_year = utc->wYear - 1900;
    t.tm_mon = utc->wMonth - 1;
    t.tm_mday = utc->wDay;
    t.tm_hour = utc->wHour;
    t.tm_min = utc->wMinute;
    t.tm_sec = utc->wSecond;
    t.tm_isdst = -1;
    time_t secs = timegm(&t);
    struct tm lt;
    if (tz) {
        const tz_info_l *z = tz;
        secs -= (time_t)z->Bias * 60; /* Windows Bias: local = UTC - Bias */
        if (!gmtime_r(&secs, &lt))
            return fail(ERR_INVALID_PARAMETER), FALSE;
    } else if (!localtime_r(&secs, &lt)) {
        return fail(ERR_INVALID_PARAMETER), FALSE;
    }
    memset(local, 0, sizeof *local);
    local->wYear = (WORD)(lt.tm_year + 1900);
    local->wMonth = (WORD)(lt.tm_mon + 1);
    local->wDayOfWeek = (WORD)lt.tm_wday;
    local->wDay = (WORD)lt.tm_mday;
    local->wHour = (WORD)lt.tm_hour;
    local->wMinute = (WORD)lt.tm_min;
    local->wSecond = (WORD)lt.tm_sec;
    local->wMilliseconds = utc->wMilliseconds;
    return TRUE;
}

/* local calendar fields to UTC: the inverse of SystemTimeToTzSpecificLocalTime */
API(kernel32, BOOL, TzSpecificLocalTimeToSystemTime, (const void *tz, const SYSTEMTIME *local, SYSTEMTIME *utc))
{
    if (!utc || !local)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct tm t = {0};
    t.tm_year = local->wYear - 1900;
    t.tm_mon = local->wMonth - 1;
    t.tm_mday = local->wDay;
    t.tm_hour = local->wHour;
    t.tm_min = local->wMinute;
    t.tm_sec = local->wSecond;
    t.tm_isdst = -1;
    time_t secs;
    if (tz) {
        secs = timegm(&t) + (time_t)((const tz_info_l *)tz)->Bias * 60; /* UTC = local + Bias */
    } else {
        secs = mktime(&t);
    }
    struct tm ut;
    if (secs == (time_t)-1 || !gmtime_r(&secs, &ut))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    memset(utc, 0, sizeof *utc);
    utc->wYear = (WORD)(ut.tm_year + 1900);
    utc->wMonth = (WORD)(ut.tm_mon + 1);
    utc->wDayOfWeek = (WORD)ut.tm_wday;
    utc->wDay = (WORD)ut.tm_mday;
    utc->wHour = (WORD)ut.tm_hour;
    utc->wMinute = (WORD)ut.tm_min;
    utc->wSecond = (WORD)ut.tm_sec;
    utc->wMilliseconds = local->wMilliseconds;
    return TRUE;
}

/* DYNAMIC_TIME_ZONE_INFORMATION is TIME_ZONE_INFORMATION plus the key name and the disabled flag */
API(kernel32, DWORD, GetDynamicTimeZoneInformation, (void *dtzi))
{
    if (!dtzi)
        return fail(ERR_INVALID_PARAMETER), 0xFFFFFFFFu;
    memset(dtzi, 0, sizeof(tz_info_l) + 128 * sizeof(WCHAR) + 4);
    DWORD r = __aw_kernel32_GetTimeZoneInformation(dtzi);
    WCHAR *key = (WCHAR *)((uint8_t *)dtzi + sizeof(tz_info_l));
    const char *name = tzname[0] ? tzname[0] : "UTC";
    WCHAR *w = aw_u2w(name, -1);
    if (w) {
        size_t k = 0;
        for (; w[k] && k < 127; k++)
            key[k] = w[k];
        free(w);
    }
    return r;
}

/* The working set is the host's concern: the limits a program sets are kept and reported back, and
 * nothing enforces or trims them (there is no Windows working-set manager to ask). The defaults are
 * Windows' own (345 and 1,413 pages of 4 kB). */
static SIZE_T ws_min = 345 * 4096, ws_max = 1413 * 4096;

static int ws_process_ok(HANDLE process)
{
    return process == (HANDLE)(intptr_t)-1 || aw_handle_object(process) != NULL;
}

API(kernel32, BOOL, GetProcessWorkingSetSize, (HANDLE process, SIZE_T *min, SIZE_T *max))
{
    if (!ws_process_ok(process))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!min || !max)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *min = __atomic_load_n(&ws_min, __ATOMIC_RELAXED);
    *max = __atomic_load_n(&ws_max, __ATOMIC_RELAXED);
    return TRUE;
}

API(kernel32, BOOL, SetProcessWorkingSetSize, (HANDLE process, SIZE_T min, SIZE_T max))
{
    if (!ws_process_ok(process))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (min == (SIZE_T)-1 && max == (SIZE_T)-1) /* (-1, -1) trims the working set: nothing to do */
        return TRUE;
    if (min > max)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    __atomic_store_n(&ws_min, min, __ATOMIC_RELAXED);
    __atomic_store_n(&ws_max, max, __ATOMIC_RELAXED);
    return TRUE;
}

/* VerLanguageName: the English name of a language ID (a table of the common ones; another ID gets
 * "Language Neutral"). The return value is the length without the terminator when the name fits,
 * otherwise the buffer size the whole name needs, with as much as fits copied (terminated). */
static const struct { WORD id; const char *name; } ver_languages[] = {
    {0x0000, "Language Neutral"}, {0x0403, "Catalan"},           {0x0405, "Czech"},
    {0x0407, "German (Standard)"}, {0x0409, "English (United States)"}, {0x040a, "Spanish (Traditional Sort)"},
    {0x040c, "French (Standard)"}, {0x0410, "Italian (Standard)"}, {0x0411, "Japanese"},
    {0x0412, "Korean"},           {0x0413, "Dutch (Standard)"},    {0x0415, "Polish"},
    {0x0416, "Portuguese (Brazil)"}, {0x0418, "Romanian"},         {0x0419, "Russian"},
    {0x041d, "Swedish"},          {0x041f, "Turkish"},            {0x0404, "Chinese (Taiwan)"},
    {0x0804, "Chinese (PRC)"},    {0x0809, "English (United Kingdom)"}, {0x0c0a, "Spanish (International Sort)"},
};

static const char *ver_language(WORD lang)
{
    for (size_t i = 0; i < sizeof ver_languages / sizeof ver_languages[0]; i++)
        if (ver_languages[i].id == lang)
            return ver_languages[i].name;
    return ver_languages[0].name;
}

API(kernel32, DWORD, VerLanguageNameA, (DWORD lang, char *buf, DWORD cch))
{
    const char *n = ver_language((WORD)lang);
    DWORD len = (DWORD)strlen(n); /* the names are ASCII */
    if (buf && cch) {
        DWORD k = len < cch ? len : cch - 1;
        memcpy(buf, n, k);
        buf[k] = 0;
    }
    return buf && len < cch ? len : len + 1;
}

API(kernel32, DWORD, VerLanguageNameW, (DWORD lang, WCHAR *buf, DWORD cch))
{
    const char *n = ver_language((WORD)lang);
    DWORD len = (DWORD)strlen(n);
    if (buf && cch) {
        DWORD k = len < cch ? len : cch - 1;
        for (DWORD i = 0; i < k; i++)
            buf[i] = (WCHAR)(unsigned char)n[i];
        buf[k] = 0;
    }
    return buf && len < cch ? len : len + 1;
}
ALIAS(version, VerLanguageNameA, __aw_kernel32_VerLanguageNameA)
ALIAS(version, VerLanguageNameW, __aw_kernel32_VerLanguageNameW)

/* local time to UTC with the UTC offset in force at that instant */
API(kernel32, BOOL, LocalFileTimeToFileTime, (const FILETIME *local, FILETIME *utc))
{
    uint64_t v = ft_value(*local);
    time_t secs = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm lt;
    if (!localtime_r(&secs, &lt))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int64_t delta = (int64_t)lt.tm_gmtoff * 10000000ll;
    ft_store(utc, (uint64_t)((int64_t)v - delta));
    return TRUE;
}

/* UTC to local time with the UTC offset in force at that instant (inverse of LocalFileTimeToFileTime) */
API(kernel32, BOOL, FileTimeToLocalFileTime, (const FILETIME *utc, FILETIME *local))
{
    if (!utc || !local)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t v = ft_value(*utc);
    if (v >= 0x8000000000000000ull)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    time_t secs = (time_t)(v / 10000000ull) - (time_t)11644473600ll;
    struct tm lt;
    if (!localtime_r(&secs, &lt))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int64_t r = (int64_t)v + (int64_t)lt.tm_gmtoff * 10000000ll;
    if (r < 0)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    ft_store(local, (uint64_t)r);
    return TRUE;
}

/* FILETIME (100 ns ticks since 1601-01-01) to calendar fields, proleptic Gregorian, no time zone */
API(kernel32, BOOL, FileTimeToSystemTime, (const FILETIME *ft, SYSTEMTIME *st))
{
    if (!ft || !st)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t v = ft_value(*ft);
    if (v >= 0x8000000000000000ull)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t ms_total = v / 10000ull;
    uint64_t days = ms_total / 86400000ull, ms_day = ms_total % 86400000ull;
    st->wDayOfWeek = (WORD)((days + 1) % 7); /* 1601-01-01 was a Monday */
    /* days since 1600-03-01, the start of a 400-year cycle with the leap day last */
    int64_t zz = (int64_t)days + 306;
    int64_t era = (zz >= 0 ? zz : zz - 146096) / 146097;
    int64_t doe = zz - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = 1600 + yoe + era * 400 + (m <= 2);
    st->wYear = (WORD)y;
    st->wMonth = (WORD)m;
    st->wDay = (WORD)d;
    st->wHour = (WORD)(ms_day / 3600000ull);
    st->wMinute = (WORD)(ms_day / 60000ull % 60);
    st->wSecond = (WORD)(ms_day / 1000ull % 60);
    st->wMilliseconds = (WORD)(ms_day % 1000ull);
    return TRUE;
}

/* ---- directories ----------------------------------------------------------------- */
static BOOL set_cwd(const char *win)
{
    char *u = aw_unix_path(win);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int r = chdir(u);
    free(u);
    if (r != 0)
        return fail_errno(), FALSE;
    char cwd[4096];
    if (getcwd(cwd, sizeof cwd)) {
        char *w = aw_win_path(cwd);
        if (w) {
            snprintf(aw_curdir_win, sizeof aw_curdir_win, "%s", w);
            free(w);
        }
    }
    return TRUE;
}

API(kernel32, BOOL, SetCurrentDirectoryA, (const char *dir)) { return set_cwd(dir); }

API(kernel32, BOOL, SetCurrentDirectoryW, (const WCHAR *dir))
{
    char *u = aw_w2u(dir, -1);
    BOOL r = set_cwd(u ? u : "");
    free(u);
    return r;
}

/* FormatMessageA: the wide formatter does the work; the text is converted to the ANSI code page */
API(kernel32, DWORD, FormatMessageA, (DWORD flags, const void *src, DWORD id, DWORD lang, char *buf, DWORD size,
                                      void *args))
{
    if (flags & 0x100u) { /* FORMAT_MESSAGE_ALLOCATE_BUFFER: buf is a char** */
        WCHAR *w = NULL;
        DWORD n = __aw_kernel32_FormatMessageW(flags, src, id, lang, (WCHAR *)&w, 0, args);
        if (!n || !w)
            return 0;
        char *u = aw_w2u(w, -1);
        free(w);
        if (!u)
            return fail(ERR_NOT_ENOUGH_MEMORY), 0;
        *(char **)buf = u;
        return (DWORD)strlen(u);
    }
    if (!buf || !size)
        return fail(ERR_INVALID_PARAMETER), 0;
    WCHAR *w = malloc((size_t)size * sizeof(WCHAR));
    if (!w)
        return fail(ERR_NOT_ENOUGH_MEMORY), 0;
    DWORD n = __aw_kernel32_FormatMessageW(flags, src, id, lang, w, size, args);
    char *u = n ? aw_w2u(w, -1) : NULL;
    free(w);
    if (!u)
        return 0;
    size_t len = strlen(u);
    if (len > size - 1)
        len = size - 1;
    memcpy(buf, u, len);
    buf[len] = 0;
    free(u);
    return (DWORD)len;
}
