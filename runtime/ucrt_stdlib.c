/* UCRT <stdlib.h> / <time.h> pieces that are not elsewhere: getenv_s, div / ldiv / lldiv,
 * time / ctime / _wctime (msvcrt.dll names for the 64-bit time functions), and the path functions
 * _splitpath / _makepath with their wide and secure variants (namespace msvcrt).
 * Errors follow the secure-CRT convention of the neighbouring files: errno_t result, errno set,
 * output buffers emptied. */
#include "aw.h"
#include <errno.h>
#include <math.h>
#include <malloc.h>
#include <time.h>

extern char *AWCDECL __aw_msvcrt_getenv(const char *name);
extern char *AWCDECL __aw_msvcrt__ctime64(const int64_t *t);
extern int64_t AWCDECL __aw_msvcrt__time64(int64_t *t);

/* ---- getenv_s -------------------------------------------------------------------------- */

/* getenv_s(&needed, buffer, size, name): needed is the length with the terminator; 0 when the
 * variable does not exist. ERANGE when the buffer is too small (buffer left empty). */
API(msvcrt, int, getenv_s, (size_t * ret, char *buf, size_t size, const char *name))
{
    if (!ret || (buf == NULL) != (size == 0)) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    *ret = 0;
    if (buf)
        *buf = 0;
    if (!name)
        return 0;
    const char *v = __aw_msvcrt_getenv(name);
    if (!v)
        return 0;
    size_t n = strlen(v) + 1;
    *ret = n;
    if (!buf)
        return 0;
    if (size < n) {
        errno = ERANGE;
        return ERANGE;
    }
    memcpy(buf, v, n);
    return 0;
}

/* ---- div ------------------------------------------------------------------------------- */

typedef struct { int quot, rem; } win_div_t;
typedef struct { int32_t quot, rem; } win_ldiv_t;
typedef struct { int64_t quot, rem; } win_lldiv_t;

API(msvcrt, win_div_t, div, (int a, int b))
{
    win_div_t r = {a / b, a % b};
    return r;
}

API(msvcrt, win_ldiv_t, ldiv, (int32_t a, int32_t b))
{
    win_ldiv_t r = {a / b, a % b};
    return r;
}

API(msvcrt, win_lldiv_t, lldiv, (int64_t a, int64_t b))
{
    win_lldiv_t r = {a / b, a % b};
    return r;
}

/* ---- time / ctime ---------------------------------------------------------------------- */

/* x64: time_t is 64 bits, the old names are the 64-bit functions (x86: msvcrt_time_abi.c) */
#if !AW_X86
API(msvcrt, int64_t, time, (int64_t * t))
{
    return __aw_msvcrt__time64(t);
}

API(msvcrt, char *, ctime, (const int64_t *t))
{
    return __aw_msvcrt__ctime64(t);
}
#endif

static __thread WCHAR wctime_buf[32];

API(msvcrt, WCHAR *, _wctime64, (const int64_t *t))
{
    char *s = __aw_msvcrt__ctime64(t);
    if (!s)
        return NULL;
    size_t i = 0;
    for (; s[i] && i < 31; i++)
        wctime_buf[i] = (WCHAR)(unsigned char)s[i];
    wctime_buf[i] = 0;
    return wctime_buf;
}

#if !AW_X86
API(msvcrt, WCHAR *, _wctime, (const int64_t *t))
{
    return __aw_msvcrt__wctime64(t);
}
#endif

/* ---- _ftime64 --------------------------------------------------------------------------- */

/* struct __timeb64 { __time64_t time; unsigned short millitm; short timezone; short dstflag; }:
 * seconds and milliseconds since the epoch, minutes west of UTC, and the daylight flag. */
typedef struct {
    int64_t time;
    uint16_t millitm;
    int16_t timezone;
    int16_t dstflag;
    uint16_t pad;
} win_timeb64;
_Static_assert(sizeof(win_timeb64) == 16, "struct __timeb64");

API(msvcrt, void, _ftime64, (win_timeb64 * out))
{
    if (!out)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    out->time = (int64_t)ts.tv_sec;
    out->millitm = (uint16_t)(ts.tv_nsec / 1000000);
    out->timezone = (int16_t)(-tm.tm_gmtoff / 60);
    out->dstflag = tm.tm_isdst > 0;
    out->pad = 0;
}

/* ---- _mkgmtime64 ------------------------------------------------------------------------ */

/* the UTC counterpart of _mktime64: normalize the fields in place and return seconds since the
 * epoch (glibc's timegm does exactly that) */
API(msvcrt, int64_t, _mkgmtime64, (struct tm * tm))
{
    if (!tm)
        return -1;
    return (int64_t)timegm(tm);
}

/* ---- _msize ----------------------------------------------------------------------------- */

API(msvcrt, size_t, _msize, (void *p))
{
    if (!p) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return (size_t)-1;
    }
    return malloc_usable_size(p);
}

/* ---- _ecvt_s ---------------------------------------------------------------------------- */

/* count significant digits without a decimal point; *dec is the decimal-point position (digits to
 * the left of the point) and *sign the sign. The conversion is done with printf's correctly rounded
 * %e form. The UCRT needs two spare bytes beyond the digits (it also writes a sign) and reports
 * infinities and NaNs as the digits "1#INF" / "1#IND". */
API(msvcrt, int, _ecvt_s, (char *buf, size_t size, double value, int count, int *dec, int *sign))
{
    if (!buf || !dec || !sign || count < 0 || size < (size_t)count + 2) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    int neg = signbit(value) != 0;
    *sign = neg;
    if (isnan(value) || isinf(value)) {
        const char *special = isnan(value) ? "1#IND" : "1#INF";
        int n = 0;
        while (special[n] && n < count)
            buf[n] = special[n], n++;
        while (n < count)
            buf[n++] = '0';
        buf[count] = 0;
        *dec = 1;
        return 0;
    }
    if (value == 0.0) {
        memset(buf, '0', (size_t)count);
        buf[count] = 0;
        *dec = 0;
        return 0;
    }
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%.*e", count > 0 ? count - 1 : 0, neg ? -value : value);
    char *e = strchr(tmp, 'e');
    int exp10 = e ? atoi(e + 1) : 0;
    int n = 0;
    for (char *p = tmp; *p && *p != 'e' && n < count; p++)
        if (*p >= '0' && *p <= '9')
            buf[n++] = *p;
    while (n < count)
        buf[n++] = '0';
    buf[count] = 0;
    *dec = exp10 + 1;
    return 0;
}

/* ---- _splitpath / _makepath ------------------------------------------------------------ */

/* The path functions are written once for an element type (ucrt_pathfn.h) and instantiated for
 * char and for WCHAR. */
#define MAX_DRIVE_ 3
#define MAX_DIR_ 256
#define MAX_FNAME_ 256
#define MAX_EXT_ 256

static const uint64_t zero_units[1] = {0};

static size_t clen(const char *s)
{
    return strlen(s);
}

#define PF_T char
#define PF_PREFIX c
#define PF_SPLIT_S _splitpath_s
#define PF_SPLIT _splitpath
#define PF_MAKE_S _makepath_s
#define PF_MAKE _makepath
#define PF_LEN clen
#include "ucrt_pathfn.h"
#undef PF_T
#undef PF_PREFIX
#undef PF_SPLIT_S
#undef PF_SPLIT
#undef PF_MAKE_S
#undef PF_MAKE
#undef PF_LEN

#define PF_T WCHAR
#define PF_PREFIX w
#define PF_SPLIT_S _wsplitpath_s
#define PF_SPLIT _wsplitpath
#define PF_MAKE_S _wmakepath_s
#define PF_MAKE _wmakepath
#define PF_LEN aw_wcslen
#include "ucrt_pathfn.h"

void *AWCDECL __aw_msvcrt__aligned_malloc(size_t size, size_t align);
void *AWCDECL __aw_msvcrt__aligned_realloc(void *p, size_t size, size_t align);

/* ---- heap: the _base entries (the heap under malloc), _recalloc, _aligned_realloc ---------------- */
API(msvcrt, void *, _malloc_base, (size_t n)) { return malloc(n); }
API(msvcrt, void *, _calloc_base, (size_t n, size_t m)) { return calloc(n, m); }
API(msvcrt, void *, _realloc_base, (void *p, size_t n)) { return realloc(p, n); }
API(msvcrt, void, _free_base, (void *p)) { free(p); }

/* realloc that zeroes the grown part. The old size is the block's usable size (_msize). */
API(msvcrt, void *, _recalloc, (void *p, size_t n, size_t size))
{
    if (size && n > (size_t)-1 / size) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = n * size, old = p ? malloc_usable_size(p) : 0;
    void *q = realloc(p, total);
    if (q && total > old)
        memset((char *)q + old, 0, total - old);
    return q;
}

/* _aligned_malloc blocks are posix_memalign blocks: a new aligned block, the contents copied */
API(msvcrt, void *, _aligned_realloc, (void *p, size_t size, size_t align))
{
    if (!p)
        return __aw_msvcrt__aligned_malloc(size, align);
    if (!size) {
        free(p);
        return NULL;
    }
    if (align == 0 || (align & (align - 1))) {
        errno = EINVAL;
        return NULL;
    }
    if (align < sizeof(void *))
        align = sizeof(void *);
    if (((uintptr_t)p & (align - 1)) == 0 && malloc_usable_size(p) >= size)
        return p; /* already large enough and aligned */
    void *q = NULL;
    if (posix_memalign(&q, align, size))
        return NULL;
    size_t old = malloc_usable_size(p);
    memcpy(q, p, old < size ? old : size);
    free(p);
    return q;
}

API(msvcrt, void *, _aligned_recalloc, (void *p, size_t n, size_t size, size_t align))
{
    if (size && n > (size_t)-1 / size) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = n * size, old = p ? malloc_usable_size(p) : 0;
    void *q = __aw_msvcrt__aligned_realloc(p, total, align);
    if (q && total > old)
        memset((char *)q + old, 0, total - old);
    return q;
}

/* ---- bsearch_s: the comparison gets a context pointer first ------------------------------------ */
typedef int(AWCDECL *CMPSPROC)(void *, const void *, const void *);
API(msvcrt, void *, bsearch_s, (const void *key, const void *base, size_t n, size_t size, CMPSPROC cmp, void *ctx))
{
    if (!cmp || (n && (!key || !base || !size))) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return NULL;
    }
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const char *e = (const char *)base + mid * size;
        int c = cmp(ctx, key, e);
        if (c == 0)
            return (void *)e;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

/* ---- 64-bit conversions with a locale (the C locale's digits: the locale changes nothing) ------- */
API(msvcrt, long long, _strtoi64_l, (const char *s, char **end, int base, void *loc))
{
    (void)loc;
    return strtoll(s, end, base);
}
API(msvcrt, unsigned long long, _strtoui64_l, (const char *s, char **end, int base, void *loc))
{
    (void)loc;
    return strtoull(s, end, base);
}
