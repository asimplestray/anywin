/* UCRT string, number-conversion, ctype, multibyte and locale-data functions (namespace msvcrt).
 * Wide characters are UTF-16 (WCHAR). The "_s" functions follow MSVC: they return errno_t, set errno,
 * empty the destination on error and do not invoke an invalid-parameter handler. The ANSI code page is
 * UTF-8 (see ___lc_codepage_func), so multibyte functions decode and encode UTF-8. */
#include "aw.h"
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <wctype.h>
#include <sys/random.h>

#define WIN_EILSEQ 42
#define WIN_STRUNCATE 80
#define TRUNCATE ((size_t)-1)

/* implemented in msvcrt.c / msvcrt2.c */
extern unsigned AWCDECL __aw_msvcrt_towlower(unsigned c);
extern unsigned AWCDECL __aw_msvcrt_towupper(unsigned c);
struct win_tm;
extern size_t AWCDECL __aw_msvcrt_strftime(char *s, size_t max, const char *fmt, const struct win_tm *w);
extern size_t AWCDECL __aw_msvcrt_wcsftime(WCHAR *s, size_t max, const WCHAR *fmt, const struct win_tm *w);

static size_t wnlen(const WCHAR *s, size_t n)
{
    size_t i = 0;
    while (i < n && s[i])
        i++;
    return i;
}
static size_t cnlen(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n && s[i])
        i++;
    return i;
}

/* ---- the "_s" family, instantiated for char and WCHAR ------------------------------------------ */

#define SAFE_FAMILY(T, P, LEN, NLEN)                                                                       \
    static int P##cpy_s(T *d, size_t n, const T *s)                                                        \
    {                                                                                                      \
        if (!d || !n) { errno = EINVAL; return EINVAL; }                                                   \
        if (!s) { *d = 0; errno = EINVAL; return EINVAL; }                                                 \
        size_t l = LEN(s);                                                                                 \
        if (l >= n) { *d = 0; errno = ERANGE; return ERANGE; }                                             \
        memmove(d, s, (l + 1) * sizeof(T));                                                                \
        return 0;                                                                                          \
    }                                                                                                      \
    static int P##cat_s(T *d, size_t n, const T *s)                                                        \
    {                                                                                                      \
        if (!d || !n) { errno = EINVAL; return EINVAL; }                                                   \
        size_t dl = NLEN(d, n);                                                                            \
        if (dl == n) { *d = 0; errno = EINVAL; return EINVAL; }                                            \
        if (!s) { *d = 0; errno = EINVAL; return EINVAL; }                                                 \
        size_t sl = LEN(s);                                                                                \
        if (dl + sl >= n) { *d = 0; errno = ERANGE; return ERANGE; }                                       \
        memmove(d + dl, s, (sl + 1) * sizeof(T));                                                          \
        return 0;                                                                                          \
    }                                                                                                      \
    static int P##ncpy_s(T *d, size_t n, const T *s, size_t cnt)                                           \
    {                                                                                                      \
        if (cnt == 0 && !d && n == 0) return 0;                                                            \
        if (!d || !n) { errno = EINVAL; return EINVAL; }                                                   \
        if (cnt == 0) { *d = 0; return 0; }                                                                \
        if (!s) { *d = 0; errno = EINVAL; return EINVAL; }                                                 \
        if (cnt == TRUNCATE) {                                                                             \
            size_t l = NLEN(s, n - 1);                                                                     \
            memmove(d, s, l * sizeof(T));                                                                  \
            d[l] = 0;                                                                                      \
            return s[l] ? WIN_STRUNCATE : 0;                                                               \
        }                                                                                                  \
        size_t l = NLEN(s, cnt);                                                                           \
        if (l >= n) { *d = 0; errno = ERANGE; return ERANGE; }                                             \
        memmove(d, s, l * sizeof(T));                                                                      \
        d[l] = 0;                                                                                          \
        return 0;                                                                                          \
    }                                                                                                      \
    static int P##ncat_s(T *d, size_t n, const T *s, size_t cnt)                                           \
    {                                                                                                      \
        if (cnt == 0 && !d && n == 0) return 0;                                                            \
        if (!d || !n) { errno = EINVAL; return EINVAL; }                                                   \
        if (cnt == 0) return 0;                                                                            \
        size_t dl = NLEN(d, n);                                                                            \
        if (dl == n) { *d = 0; errno = EINVAL; return EINVAL; }                                            \
        if (!s) { *d = 0; errno = EINVAL; return EINVAL; }                                                 \
        if (cnt == TRUNCATE) {                                                                             \
            size_t l = NLEN(s, n - dl - 1);                                                                \
            memmove(d + dl, s, l * sizeof(T));                                                             \
            d[dl + l] = 0;                                                                                 \
            return s[l] ? WIN_STRUNCATE : 0;                                                               \
        }                                                                                                  \
        size_t l = NLEN(s, cnt);                                                                           \
        if (dl + l >= n) { *d = 0; errno = ERANGE; return ERANGE; }                                        \
        memmove(d + dl, s, l * sizeof(T));                                                                 \
        d[dl + l] = 0;                                                                                     \
        return 0;                                                                                          \
    }                                                                                                      \
    static T *P##tok_s(T *s, const T *delim, T **ctx)                                                      \
    {                                                                                                      \
        if (!delim || !ctx || (!s && !*ctx)) { errno = EINVAL; return NULL; }                              \
        if (!s) s = *ctx;                                                                                  \
        const T *dp;                                                                                       \
        for (; *s; s++) {                                                                                  \
            for (dp = delim; *dp && *dp != *s; dp++) ;                                                     \
            if (!*dp) break;                                                                               \
        }                                                                                                  \
        if (!*s) { *ctx = s; return NULL; }                                                                \
        T *tok = s;                                                                                        \
        for (; *s; s++) {                                                                                  \
            for (dp = delim; *dp && *dp != *s; dp++) ;                                                     \
            if (*dp) { *s++ = 0; break; }                                                                  \
        }                                                                                                  \
        *ctx = s;                                                                                          \
        return tok;                                                                                        \
    }

SAFE_FAMILY(char, s, strlen, cnlen)
SAFE_FAMILY(WCHAR, w, aw_wcslen, wnlen)

API(msvcrt, int, strcpy_s, (char *d, size_t n, const char *s)) { return scpy_s(d, n, s); }
API(msvcrt, int, strcat_s, (char *d, size_t n, const char *s)) { return scat_s(d, n, s); }
API(msvcrt, int, strncpy_s, (char *d, size_t n, const char *s, size_t c)) { return sncpy_s(d, n, s, c); }
API(msvcrt, int, strncat_s, (char *d, size_t n, const char *s, size_t c)) { return sncat_s(d, n, s, c); }
API(msvcrt, int, wcscpy_s, (WCHAR *d, size_t n, const WCHAR *s)) { return wcpy_s(d, n, s); }
API(msvcrt, int, wcscat_s, (WCHAR *d, size_t n, const WCHAR *s)) { return wcat_s(d, n, s); }
API(msvcrt, int, wcsncpy_s, (WCHAR *d, size_t n, const WCHAR *s, size_t c)) { return wncpy_s(d, n, s, c); }
API(msvcrt, int, wcsncat_s, (WCHAR *d, size_t n, const WCHAR *s, size_t c)) { return wncat_s(d, n, s, c); }
API(msvcrt, char *, strtok_s, (char *s, const char *delim, char **ctx)) { return stok_s(s, delim, ctx); }
API(msvcrt, WCHAR *, wcstok_s, (WCHAR *s, const WCHAR *delim, WCHAR **ctx)) { return wtok_s(s, delim, ctx); }

API(msvcrt, char *, strtok, (char *s, const char *delim))
{
    static __thread char *ctx;
    return stok_s(s, delim, &ctx);
}
/* the exported wcstok takes a context; a NULL context falls back to per-thread state */
API(msvcrt, WCHAR *, wcstok, (WCHAR *s, const WCHAR *delim, WCHAR **ctx))
{
    static __thread WCHAR *tls;
    return wtok_s(s, delim, ctx ? ctx : &tls);
}

API(msvcrt, int, memcpy_s, (void *d, size_t dn, const void *s, size_t n))
{
    if (!n)
        return 0;
    if (!d) { errno = EINVAL; return EINVAL; }
    if (!s) { memset(d, 0, dn); errno = EINVAL; return EINVAL; }
    if (dn < n) { memset(d, 0, dn); errno = ERANGE; return ERANGE; }
    memcpy(d, s, n);
    return 0;
}
API(msvcrt, int, memmove_s, (void *d, size_t dn, const void *s, size_t n))
{
    if (!n)
        return 0;
    if (!d || !s) { errno = EINVAL; return EINVAL; }
    if (dn < n) { errno = ERANGE; return ERANGE; }
    memmove(d, s, n);
    return 0;
}

API(msvcrt, int, strerror_s, (char *buf, size_t n, int err))
{
    if (!buf || !n) { errno = EINVAL; return EINVAL; }
    char tmp[128];
    const char *m = strerror_r(err, tmp, sizeof tmp);
    if (err < 0 || !strncmp(m, "Unknown error", 13))
        m = "Unknown error";
    return sncpy_s(buf, n, m, TRUNCATE);
}

/* ---- plain narrow / wide string functions ------------------------------------------------------- */

API(msvcrt, char *, strncat, (char *d, const char *s, size_t n))
{
    char *e = d + strlen(d);
    size_t l = cnlen(s, n);
    memcpy(e, s, l);
    e[l] = 0;
    return d;
}
API(msvcrt, size_t, strnlen, (const char *s, size_t n)) { return s ? cnlen(s, n) : 0; }
API(msvcrt, size_t, wcsnlen, (const WCHAR *s, size_t n)) { return s ? wnlen(s, n) : 0; }
API(msvcrt, size_t, __strncnt, (const char *s, size_t n)) { return cnlen(s, n); }
API(msvcrt, size_t, __wcsncnt, (const WCHAR *s, size_t n)) { return wnlen(s, n); }

API(msvcrt, WCHAR *, wcschr, (const WCHAR *s, WCHAR c))
{
    for (;; s++) {
        if (*s == c)
            return (WCHAR *)s;
        if (!*s)
            return NULL;
    }
}
API(msvcrt, WCHAR *, wcsrchr, (const WCHAR *s, WCHAR c))
{
    const WCHAR *r = NULL;
    for (;; s++) {
        if (*s == c)
            r = s;
        if (!*s)
            return (WCHAR *)r;
    }
}
API(msvcrt, WCHAR *, wcscat, (WCHAR *d, const WCHAR *s))
{
    WCHAR *e = d + aw_wcslen(d);
    while ((*e++ = *s++))
        ;
    return d;
}
API(msvcrt, WCHAR *, wcsncpy, (WCHAR *d, const WCHAR *s, size_t n))
{
    size_t i = 0;
    for (; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}
API(msvcrt, WCHAR *, wcsncat, (WCHAR *d, const WCHAR *s, size_t n))
{
    WCHAR *e = d + aw_wcslen(d);
    size_t l = wnlen(s, n);
    memcpy(e, s, l * sizeof(WCHAR));
    e[l] = 0;
    return d;
}
API(msvcrt, size_t, wcsspn, (const WCHAR *s, const WCHAR *set))
{
    size_t i = 0;
    for (; s[i]; i++) {
        const WCHAR *p = set;
        while (*p && *p != s[i])
            p++;
        if (!*p)
            break;
    }
    return i;
}
API(msvcrt, size_t, wcscspn, (const WCHAR *s, const WCHAR *set))
{
    size_t i = 0;
    for (; s[i]; i++)
        for (const WCHAR *p = set; *p; p++)
            if (*p == s[i])
                return i;
    return i;
}
API(msvcrt, WCHAR *, wcspbrk, (const WCHAR *s, const WCHAR *set))
{
    for (; *s; s++)
        for (const WCHAR *p = set; *p; p++)
            if (*p == *s)
                return (WCHAR *)s;
    return NULL;
}
API(msvcrt, WCHAR *, _wcsdup, (const WCHAR *s))
{
    if (!s)
        return NULL;
    size_t n = aw_wcslen(s) + 1;
    WCHAR *r = malloc(n * sizeof(WCHAR));
    if (r)
        memcpy(r, s, n * sizeof(WCHAR));
    else
        errno = ENOMEM;
    return r;
}
API(msvcrt, WCHAR *, _wcslwr, (WCHAR *s))
{
    for (WCHAR *p = s; *p; p++)
        *p = (WCHAR)__aw_msvcrt_towlower(*p);
    return s;
}
API(msvcrt, WCHAR *, _wcsupr, (WCHAR *s))
{
    for (WCHAR *p = s; *p; p++)
        *p = (WCHAR)__aw_msvcrt_towupper(*p);
    return s;
}
API(msvcrt, WCHAR *, _wcsrev, (WCHAR *s))
{
    size_t n = aw_wcslen(s);
    for (size_t i = 0; i < n / 2; i++) {
        WCHAR t = s[i];
        s[i] = s[n - 1 - i];
        s[n - 1 - i] = t;
    }
    return s;
}
API(msvcrt, WCHAR *, wmemcpy, (WCHAR *d, const WCHAR *s, size_t n)) { return memcpy(d, s, n * sizeof(WCHAR)); }
API(msvcrt, WCHAR *, wmemmove, (WCHAR *d, const WCHAR *s, size_t n)) { return memmove(d, s, n * sizeof(WCHAR)); }
API(msvcrt, WCHAR *, wmemset, (WCHAR *d, WCHAR c, size_t n))
{
    for (size_t i = 0; i < n; i++)
        d[i] = c;
    return d;
}
API(msvcrt, WCHAR *, wmemchr, (const WCHAR *s, WCHAR c, size_t n))
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == c)
            return (WCHAR *)(s + i);
    return NULL;
}
API(msvcrt, int, wmemcmp, (const WCHAR *a, const WCHAR *b, size_t n))
{
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}

/* ---- numeric conversion --------------------------------------------------------------------------- */

static locale_t c_locale(void)
{
    static locale_t l;
    if (!l)
        l = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    return l;
}

API(msvcrt, double, strtod, (const char *s, char **end)) { return strtod_l(s, end, c_locale()); }
API(msvcrt, float, strtof, (const char *s, char **end)) { return strtof_l(s, end, c_locale()); }
API(msvcrt, double, strtold, (const char *s, char **end)) { return strtod_l(s, end, c_locale()); }
API(msvcrt, long long, strtoll, (const char *s, char **end, int base)) { return strtoll(s, end, base); }
API(msvcrt, unsigned long long, strtoull, (const char *s, char **end, int base)) { return strtoull(s, end, base); }
API(msvcrt, long long, _strtoi64, (const char *s, char **end, int base)) { return strtoll(s, end, base); }
API(msvcrt, unsigned long long, _strtoui64, (const char *s, char **end, int base)) { return strtoull(s, end, base); }
API(msvcrt, long long, _atoi64, (const char *s)) { return strtoll(s, NULL, 10); }
API(msvcrt, int64_t, atoll, (const char *s)) { return s ? strtoll(s, NULL, 10) : 0; }

static int wspace(unsigned c)
{
    return c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
           c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}
static int wdigit(unsigned c)
{
    if (c >= '0' && c <= '9')
        return (int)(c - '0');
    if (c >= 'a' && c <= 'z')
        return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'Z')
        return (int)(c - 'A' + 10);
    return 99;
}

/* Parses an integer; returns its magnitude (saturated to 2^64-1, *ovf set). */
static unsigned long long wparse(const WCHAR *s, WCHAR **end, int base, int *neg, int *ovf)
{
    const WCHAR *p = s;
    unsigned long long v = 0;
    *neg = *ovf = 0;
    if (end)
        *end = (WCHAR *)s;
    if (!s || base == 1 || base < 0 || base > 36) {
        errno = EINVAL;
        return 0;
    }
    while (wspace(*p))
        p++;
    if (*p == '-' || *p == '+')
        *neg = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && wdigit(p[2]) < 16) {
        p += 2;
        base = 16;
    } else if (base == 0) {
        base = p[0] == '0' ? 8 : 10;
    }
    const WCHAR *start = p;
    for (int d; (d = wdigit(*p)) < base; p++) {
        if (v > (~0ull - (unsigned)d) / (unsigned)base)
            *ovf = 1, v = ~0ull;
        else if (!*ovf)
            v = v * (unsigned)base + (unsigned)d;
    }
    if (p == start)
        return 0; /* no digits: end stays at the start of the string */
    if (end)
        *end = (WCHAR *)p;
    return v;
}

static long long wcs_signed(const WCHAR *s, WCHAR **end, int base, long long lo, long long hi)
{
    int neg, ovf;
    unsigned long long v = wparse(s, end, base, &neg, &ovf);
    unsigned long long lim = neg ? (unsigned long long)0 - (unsigned long long)lo : (unsigned long long)hi;
    if (ovf || v > lim) {
        errno = ERANGE;
        return neg ? lo : hi;
    }
    return neg ? (long long)(0 - v) : (long long)v;
}
static unsigned long long wcs_unsigned(const WCHAR *s, WCHAR **end, int base, unsigned long long max)
{
    int neg, ovf;
    unsigned long long v = wparse(s, end, base, &neg, &ovf);
    if (ovf || v > max) {
        errno = ERANGE;
        return max;
    }
    return neg ? (0 - v) & max : v;
}

API(msvcrt, int32_t, wcstol, (const WCHAR *s, WCHAR **e, int b)) { return (int32_t)wcs_signed(s, e, b, INT32_MIN, INT32_MAX); }
API(msvcrt, uint32_t, wcstoul, (const WCHAR *s, WCHAR **e, int b)) { return (uint32_t)wcs_unsigned(s, e, b, UINT32_MAX); }
API(msvcrt, long long, wcstoll, (const WCHAR *s, WCHAR **e, int b)) { return wcs_signed(s, e, b, INT64_MIN, INT64_MAX); }
API(msvcrt, unsigned long long, wcstoull, (const WCHAR *s, WCHAR **e, int b)) { return wcs_unsigned(s, e, b, UINT64_MAX); }
API(msvcrt, long long, _wcstoi64, (const WCHAR *s, WCHAR **e, int b)) { return wcs_signed(s, e, b, INT64_MIN, INT64_MAX); }
API(msvcrt, unsigned long long, _wcstoui64, (const WCHAR *s, WCHAR **e, int b)) { return wcs_unsigned(s, e, b, UINT64_MAX); }
API(msvcrt, int, _wtoi, (const WCHAR *s)) { return (int)wcs_signed(s, NULL, 10, INT32_MIN, INT32_MAX); }
API(msvcrt, int32_t, _wtol, (const WCHAR *s)) { return (int32_t)wcs_signed(s, NULL, 10, INT32_MIN, INT32_MAX); }
API(msvcrt, long long, _wtoi64, (const WCHAR *s)) { return wcs_signed(s, NULL, 10, INT64_MIN, INT64_MAX); }

/* floating point: narrow the text (a non-ASCII character ends the number) and reuse strtod */
static double wcs_float(const WCHAR *s, WCHAR **end, int kind)
{
    if (end)
        *end = (WCHAR *)s;
    if (!s) {
        errno = EINVAL;
        return 0;
    }
    size_t n = aw_wcslen(s);
    char *t = malloc(n + 1);
    if (!t) {
        errno = ENOMEM;
        return 0;
    }
    for (size_t i = 0; i < n; i++)
        t[i] = s[i] < 128 ? (char)s[i] : '\x01';
    t[n] = 0;
    char *te;
    double r = kind ? (double)strtof_l(t, &te, c_locale()) : strtod_l(t, &te, c_locale());
    if (end)
        *end = (WCHAR *)s + (te - t);
    free(t);
    return r;
}
API(msvcrt, double, wcstod, (const WCHAR *s, WCHAR **e)) { return wcs_float(s, e, 0); }
API(msvcrt, double, wcstold, (const WCHAR *s, WCHAR **e)) { return wcs_float(s, e, 0); }
API(msvcrt, float, wcstof, (const WCHAR *s, WCHAR **e)) { return (float)wcs_float(s, e, 1); }
API(msvcrt, double, _wtof, (const WCHAR *s)) { return wcs_float(s, NULL, 0); }

API(msvcrt, int, rand_s, (unsigned *out))
{
    if (!out) {
        errno = EINVAL;
        return EINVAL;
    }
    *out = 0;
    unsigned v;
    if (getrandom(&v, sizeof v, 0) != (ssize_t)sizeof v) {
        errno = EIO;
        return EIO;
    }
    *out = v;
    return 0;
}

/* ---- ctype -------------------------------------------------------------------------------------------------- */

/* MSVC _ctype bits */
enum { C_UP = 1, C_LO = 2, C_DIG = 4, C_SP = 8, C_PU = 0x10, C_CT = 0x20, C_BL = 0x40, C_HX = 0x80, C_AL = 0x100 };

static unsigned short ascii_bits(unsigned c)
{
    unsigned b = 0;
    if (c >= 'A' && c <= 'Z') b |= C_UP | C_AL;
    if (c >= 'a' && c <= 'z') b |= C_LO | C_AL;
    if (c >= '0' && c <= '9') b |= C_DIG | C_HX;
    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) b |= C_HX;
    if (c == ' ' || (c >= 9 && c <= 13)) b |= C_SP;
    if (c == ' ' || c == '\t') b |= C_BL;
    if (c < 32 || c == 127) b |= C_CT;
    if (c > 32 && c < 127 && !(b & (C_AL | C_DIG))) b |= C_PU;
    return (unsigned short)b;
}

static unsigned short ctype_tab[257];            /* index -1 .. 255 */
static unsigned short wctype_tab[257];

static pthread_once_t wl_once = PTHREAD_ONCE_INIT;
static locale_t wl;
static void wl_init(void)
{
    wl = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    if (!wl)
        wl = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", (locale_t)0);
}

static unsigned wbits(unsigned c)
{
    if (c < 128)
        return ascii_bits(c);
    pthread_once(&wl_once, wl_init);
    unsigned b = 0;
    if (c >= 0xd800 && c < 0xe000)
        return 0;
    if (wl) {
        if (iswupper_l(c, wl)) b |= C_UP | C_AL;
        if (iswlower_l(c, wl)) b |= C_LO | C_AL;
        if (iswalpha_l(c, wl)) b |= C_AL;
        if (iswspace_l(c, wl) || wspace(c)) b |= C_SP;
        if (iswpunct_l(c, wl)) b |= C_PU;
        if (iswcntrl_l(c, wl)) b |= C_CT;
    }
    return b;
}

static pthread_once_t tab_once = PTHREAD_ONCE_INIT;
static void tab_init(void)
{
    for (unsigned c = 0; c < 256; c++) {
        ctype_tab[c + 1] = ascii_bits(c);
        wctype_tab[c + 1] = (unsigned short)wbits(c);
    }
}
API(msvcrt, const unsigned short *, __pctype_func, (void))
{
    pthread_once(&tab_once, tab_init);
    return ctype_tab + 1;
}
API(msvcrt, const unsigned short *, __pwctype_func, (void))
{
    pthread_once(&tab_once, tab_init);
    return wctype_tab + 1;
}

API(msvcrt, int, isdigit, (int c)) { return c >= '0' && c <= '9'; }
API(msvcrt, int, isblank, (int c)) { return c == ' ' || c == '\t'; }
API(msvcrt, int, isascii, (int c)) { return (unsigned)c < 128; }
API(msvcrt, int, __isascii, (int c)) { return (unsigned)c < 128; }
API(msvcrt, int, __toascii, (int c)) { return c & 0x7f; }
API(msvcrt, int, iswascii, (WCHAR c)) { return c < 128; }
API(msvcrt, int, isleadbyte, (int c)) { return 0; }
API(msvcrt, int, _toupper, (int c)) { return c - 'a' + 'A'; }
API(msvcrt, int, _tolower, (int c)) { return c - 'A' + 'a'; }

#define WCTYPE_FN(name, expr) API(msvcrt, int, name, (WCHAR c)) { unsigned b = wbits(c); (void)b; return (expr) != 0; }
WCTYPE_FN(iswalpha, b & C_AL)
WCTYPE_FN(iswupper, b & C_UP)
WCTYPE_FN(iswlower, b & C_LO)
WCTYPE_FN(iswalnum, b & (C_AL | C_DIG))
WCTYPE_FN(iswdigit, c >= '0' && c <= '9')
WCTYPE_FN(iswxdigit, (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
WCTYPE_FN(iswspace, b & C_SP)
WCTYPE_FN(iswblank, c == ' ' || c == '\t' || c == 0xa0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200a) || c == 0x1680 ||
                        c == 0x202f || c == 0x205f)
WCTYPE_FN(iswpunct, b & C_PU)
WCTYPE_FN(iswcntrl, b & C_CT)
WCTYPE_FN(iswprint, c < 128 ? (c >= 32 && c < 127) : (pthread_once(&wl_once, wl_init), wl && iswprint_l(c, wl)))
WCTYPE_FN(iswgraph, c < 128 ? (c > 32 && c < 127) : (pthread_once(&wl_once, wl_init), wl && iswgraph_l(c, wl)))

/* ---- multibyte (UTF-8 code page) ---------------------------------------------------------------------------------- */

typedef struct {
    uint32_t wch;
    uint16_t byte, state;
} mbst;
#define PENDING_LOW 0xffff
#define PENDING_HIGH 0xd800

static __thread mbst mb_static;

static size_t mbrtowc_impl(WCHAR *pwc, const char *s, size_t n, mbst *st)
{
    if (!st)
        st = &mb_static;
    if (!s) {
        memset(st, 0, sizeof *st);
        return 0;
    }
    if (st->state == PENDING_LOW) {
        if (pwc)
            *pwc = (WCHAR)st->wch;
        st->state = 0;
        return (size_t)-3;
    }
    if (!n)
        return (size_t)-2;
    size_t used = 0;
    if (!st->state) {
        unsigned c = (unsigned char)s[used++];
        if (c < 0x80) {
            if (pwc)
                *pwc = (WCHAR)c;
            return c ? 1 : 0;
        }
        unsigned len = c >= 0xf0 && c <= 0xf4 ? 4 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0;
        if (!len) {
            errno = WIN_EILSEQ;
            return (size_t)-1;
        }
        st->state = (uint16_t)len;
        st->byte = 1;
        st->wch = c & (0x7fu >> len);
    }
    while (st->byte < st->state) {
        if (used == n)
            return (size_t)-2;
        unsigned c = (unsigned char)s[used++];
        if ((c & 0xc0) != 0x80) {
            memset(st, 0, sizeof *st);
            errno = WIN_EILSEQ;
            return (size_t)-1;
        }
        st->wch = (st->wch << 6) | (c & 0x3f);
        st->byte++;
    }
    uint32_t cp = st->wch;
    unsigned len = st->state;
    st->state = 0;
    if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp < 0xe000)) {
        errno = WIN_EILSEQ;
        return (size_t)-1;
    }
    if (cp > 0xffff) {
        cp -= 0x10000;
        if (pwc)
            *pwc = (WCHAR)(0xd800 + (cp >> 10));
        st->state = PENDING_LOW;
        st->wch = 0xdc00 + (cp & 0x3ff);
    } else if (pwc) {
        *pwc = (WCHAR)cp;
    }
    return used;
}

static size_t wcrtomb_impl(char *s, WCHAR wc, mbst *st)
{
    if (!st)
        st = &mb_static;
    if (!s) {
        memset(st, 0, sizeof *st);
        return 1;
    }
    uint32_t cp = wc;
    if (st->state == PENDING_HIGH) {
        uint32_t hi = st->wch;
        memset(st, 0, sizeof *st);
        if (wc < 0xdc00 || wc >= 0xe000) {
            errno = WIN_EILSEQ;
            return (size_t)-1;
        }
        cp = 0x10000 + ((hi - 0xd800) << 10) + (wc - 0xdc00);
        s[0] = (char)(0xf0 | (cp >> 18));
        s[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        s[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
        s[3] = (char)(0x80 | (cp & 0x3f));
        return 4;
    }
    if (wc >= 0xd800 && wc < 0xdc00) {
        st->state = PENDING_HIGH;
        st->wch = wc;
        return 0;
    }
    if (wc >= 0xdc00 && wc < 0xe000) {
        errno = WIN_EILSEQ;
        return (size_t)-1;
    }
    if (cp < 0x80) {
        s[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        s[0] = (char)(0xc0 | (cp >> 6));
        s[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    s[0] = (char)(0xe0 | (cp >> 12));
    s[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
    s[2] = (char)(0x80 | (cp & 0x3f));
    return 3;
}

API(msvcrt, size_t, mbrtowc, (WCHAR *pwc, const char *s, size_t n, void *ps)) { return mbrtowc_impl(pwc, s, n, ps); }
API(msvcrt, size_t, wcrtomb, (char *s, WCHAR wc, void *ps)) { return wcrtomb_impl(s, wc, ps); }
API(msvcrt, size_t, mbrlen, (const char *s, size_t n, void *ps)) { return mbrtowc_impl(NULL, s, n, ps); }
API(msvcrt, int, mbsinit, (const void *ps))
{
    const mbst *st = ps;
    return !st || !st->state;
}
API(msvcrt, unsigned, btowc, (int c))
{
    if (c == -1)
        return 0xffff;
    WCHAR w;
    char ch = (char)c;
    mbst st = {0, 0, 0};
    return mbrtowc_impl(&w, &ch, 1, &st) == 1 ? w : 0xffff;
}
API(msvcrt, int, wctob, (unsigned wc))
{
    char b[4];
    mbst st = {0, 0, 0};
    return wc < 0xffff && wcrtomb_impl(b, (WCHAR)wc, &st) == 1 ? (unsigned char)b[0] : -1;
}
API(msvcrt, int, mbtowc, (WCHAR *pwc, const char *s, size_t n))
{
    if (!s)
        return 0;
    mbst st = {0, 0, 0};
    size_t r = mbrtowc_impl(pwc, s, n, &st);
    return (r == (size_t)-1 || r == (size_t)-2) ? -1 : (int)r;
}
API(msvcrt, int, mblen, (const char *s, size_t n))
{
    if (!s)
        return 0;
    mbst st = {0, 0, 0};
    size_t r = mbrtowc_impl(NULL, s, n, &st);
    return (r == (size_t)-1 || r == (size_t)-2) ? -1 : (int)r;
}
API(msvcrt, int, wctomb, (char *s, WCHAR wc))
{
    if (!s)
        return 0;
    mbst st = {0, 0, 0};
    size_t r = wcrtomb_impl(s, wc, &st);
    return r == (size_t)-1 || !r ? -1 : (int)r;
}

/* ---- secure string conversion (mbstowcs_s / wcstombs_s) ---------------------------------------- */
/* count is the maximum number of output elements (wide characters or bytes) without the
 * terminating null, or _TRUNCATE. *ret gets the converted size including the terminator.
 * Truncation returns STRUNCATE (80), like the UCRT; a count larger than the buffer is an invalid
 * parameter (EINVAL instead of the UCRT's fast-fail, so a caller can recover). */
#define SECURE_TRUNCATE ((size_t)-1)
#define STRUNCATE 80

API(msvcrt, int, mbstowcs_s, (size_t *ret, WCHAR *dst, size_t size_in_words, const char *src, size_t count))
{
    if (!src || (!dst && size_in_words) || (dst && !size_in_words)) {
        errno = EINVAL;
        return EINVAL;
    }
    int need = aw_u2w_buf(src, -1, NULL, 0);
    if (!dst) { /* size_in_words == 0: report the buffer size the caller needs */
        if (ret)
            *ret = (size_t)need + 1;
        return 0;
    }
    if (count != SECURE_TRUNCATE && count > size_in_words - 1) {
        errno = EINVAL;
        return EINVAL;
    }
    size_t take = (size_t)need;
    if (count == SECURE_TRUNCATE)
        take = size_in_words - 1;
    else if (take > count)
        take = count;
    int truncated = take < (size_t)need;
    if (take)
        aw_u2w_buf(src, -1, dst, (int)take);
    dst[take] = 0;
    if (ret)
        *ret = take + 1;
    return truncated ? STRUNCATE : 0;
}

API(msvcrt, int, wcstombs_s, (size_t *ret, char *dst, size_t size_in_bytes, const WCHAR *src, size_t count))
{
    if (!src || (!dst && size_in_bytes) || (dst && !size_in_bytes)) {
        errno = EINVAL;
        return EINVAL;
    }
    char *u = aw_w2u(src, -1);
    if (!u) {
        errno = ENOMEM;
        return ENOMEM;
    }
    size_t need = strlen(u);
    if (!dst) {
        free(u);
        if (ret)
            *ret = need + 1;
        return 0;
    }
    if (count != SECURE_TRUNCATE && count > size_in_bytes - 1) {
        free(u);
        errno = EINVAL;
        return EINVAL;
    }
    size_t take = need;
    if (count == SECURE_TRUNCATE)
        take = size_in_bytes - 1;
    else if (take > count)
        take = count;
    int truncated = take < need;
    while (take > 0 && take < need && ((unsigned char)u[take] & 0xc0) == 0x80)
        take--; /* do not split a UTF-8 sequence */
    memcpy(dst, u, take);
    dst[take] = 0;
    free(u);
    if (ret)
        *ret = take + 1;
    return truncated ? STRUNCATE : 0;
}

/* ---- locale data ---------------------------------------------------------------------------------------------------------- */

APIDATA(msvcrt, int, __mb_cur_max) = 1;

API(msvcrt, unsigned, ___lc_collate_cp_func, (void)) { return 65001; }
API(msvcrt, WCHAR **, ___lc_locale_name_func, (void))
{
    static WCHAR cname[2] = {'C', 0};
    static WCHAR *names[6] = {cname, cname, cname, cname, cname, cname};
    return names;
}

static const char *const day_names[7][2] = {{"Sun", "Sunday"},    {"Mon", "Monday"}, {"Tue", "Tuesday"},
                                            {"Wed", "Wednesday"}, {"Thu", "Thursday"}, {"Fri", "Friday"},
                                            {"Sat", "Saturday"}};
static const char *const month_names[12][2] = {{"Jan", "January"},  {"Feb", "February"}, {"Mar", "March"},
                                               {"Apr", "April"},    {"May", "May"},      {"Jun", "June"},
                                               {"Jul", "July"},     {"Aug", "August"},   {"Sep", "September"},
                                               {"Oct", "October"},  {"Nov", "November"}, {"Dec", "December"}};

/* ":Sun:Sunday:Mon:Monday:..." as malloc'd narrow text */
static char *name_list(const char *const (*t)[2], int n)
{
    size_t cap = 1;
    for (int i = 0; i < n; i++)
        cap += 2 + strlen(t[i][0]) + strlen(t[i][1]);
    char *r = malloc(cap), *p = r;
    if (!r)
        return NULL;
    for (int i = 0; i < n; i++)
        p += sprintf(p, ":%s:%s", t[i][0], t[i][1]);
    *p = 0;
    return r;
}
static WCHAR *name_listw(const char *const (*t)[2], int n)
{
    char *a = name_list(t, n);
    if (!a)
        return NULL;
    WCHAR *w = malloc((strlen(a) + 1) * sizeof(WCHAR));
    if (w) {
        size_t i = 0;
        for (; a[i]; i++)
            w[i] = (WCHAR)(unsigned char)a[i];
        w[i] = 0;
    }
    free(a);
    return w;
}
API(msvcrt, char *, _Getdays, (void)) { return name_list(day_names, 7); }
API(msvcrt, char *, _Getmonths, (void)) { return name_list(month_names, 12); }
API(msvcrt, WCHAR *, _W_Getdays, (void)) { return name_listw(day_names, 7); }
API(msvcrt, WCHAR *, _W_Getmonths, (void)) { return name_listw(month_names, 12); }
/* opaque time-names handle: only ever handed back to _Strftime/_Wcsftime (C locale) and free()d */
API(msvcrt, void *, _Gettnames, (void)) { return calloc(1, 64); }
API(msvcrt, void *, _W_Gettnames, (void)) { return calloc(1, 64); }

API(msvcrt, size_t, _Strftime, (char *buf, size_t max, const char *fmt, const struct win_tm *tm, void *names))
{
    if (!buf || !max || !fmt || !tm)
        return 0;
    return __aw_msvcrt_strftime(buf, max, fmt, tm);
}
API(msvcrt, size_t, _Wcsftime, (WCHAR *buf, size_t max, const WCHAR *fmt, const struct win_tm *tm, void *names))
{
    if (!buf || !max || !fmt || !tm)
        return 0;
    return __aw_msvcrt_wcsftime(buf, max, fmt, tm);
}

/* mbsrtowcs: converts until the terminator (then *src = NULL) or until n wide characters were
 * stored (*src points past the last one converted); without dst nothing is stored and *src is kept */
API(msvcrt, size_t, mbsrtowcs, (WCHAR *dst, const char **src, size_t n, void *ps))
{
    if (!src || !*src) {
        errno = EINVAL;
        return (size_t)-1;
    }
    mbst *st = ps ? (mbst *)ps : &mb_static;
    const char *s = *src;
    size_t out = 0;
    while (!dst || out < n) {
        WCHAR w;
        size_t r = mbrtowc_impl(&w, s, 4, st);
        if (r == (size_t)-1) {
            if (dst)
                *src = s;
            errno = EILSEQ;
            return (size_t)-1;
        }
        if (r == (size_t)-2) /* cannot happen with a terminated string */
            break;
        if (dst)
            dst[out] = w;
        if (!w) {
            if (dst)
                *src = NULL;
            return out;
        }
        s += r == (size_t)-3 ? 0 : r;
        out++;
    }
    if (dst)
        *src = s;
    return out;
}

/* wctype: the mask iswctype() takes for a character class name, 0 for an unknown name */
API(msvcrt, unsigned short, wctype, (const char *name))
{
    static const struct { const char *n; unsigned short m; } cls[] = {
        {"alnum", 0x107 /* _ALPHA | _DIGIT */}, {"alpha", 0x103 /* _ALPHA */}, {"cntrl", 0x20},
        {"digit", 0x4}, {"graph", 0x117}, {"lower", 0x2}, {"print", 0x157}, {"punct", 0x10},
        {"space", 0x8}, {"upper", 0x1}, {"xdigit", 0x80}, {"blank", 0x40}};
    for (size_t i = 0; name && i < sizeof cls / sizeof cls[0]; i++)
        if (!strcmp(name, cls[i].n))
            return cls[i].m;
    return 0;
}
