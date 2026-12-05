/* msvcrt, second part (SuperTuxKart bring-up): locks, threads, file/stat/find functions with 64-bit
 * times, stdio stream functions, ctype, string/wide-string helpers, math, time, scanf, ...
 *
 * Conventions shared with msvcrt.c / printf.c:
 *  - FILE is the 48-byte msvcrt layout; the glibc FILE* lives in _tmpfname, the fd in _file.
 *  - file descriptors are Linux fds; streams are binary (no CRLF translation).
 *  - Windows paths go through aw_unix_path()/aw_unix_pathW(); wchar_t is 16 bit (WCHAR).
 *  - errno is glibc's errno (see _errno in msvcrt.c).
 *  - `long` is 32 bit on the Windows side, so long-typed arguments/results use int32_t/uint32_t.
 * setjmp/longjmp are in msvcrt_jmp.c. */
#include "aw.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

typedef struct aw_file {
    char *_ptr;
    int _cnt;
    char *_base;
    int _flag;
    int _file;
    int _charbuf;
    int _bufsiz;
    char *_tmpfname; /* glibc FILE* */
} aw_file;
_Static_assert(sizeof(aw_file) == (AW_X86 ? 32 : 48), "msvcrt FILE layout");

struct win_tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};

extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
extern void WINAPI __aw_kernel32_ExitThread(DWORD code);
extern BOOL WINAPI __aw_kernel32_SetEnvironmentVariableA(const char *name, const char *value);
extern BOOL WINAPI __aw_kernel32_SetCurrentDirectoryW(const WCHAR *dir);
extern DWORD WINAPI __aw_kernel32_GetFullPathNameW(const WCHAR *name, DWORD len, WCHAR *buf, WCHAR **filepart);
extern aw_file *AWCDECL __aw_msvcrt_fopen(const char *path, const char *mode);
extern int AWCDECL __aw_msvcrt_atexit(VOIDPROC fn);
extern void AWCDECL __aw_msvcrt_abort(void);
extern char *AWCDECL __aw_msvcrt_getenv(const char *name);
extern size_t AWCDECL __aw_msvcrt_strftime(char *s, size_t max, const char *fmt, const struct win_tm *w);

#define AW_IOREAD 0x1
#define AW_IOWRT 0x2
#define AW_IORW 0x80

extern void aw_crt_note_open(int fd, int oflag); /* ucrt_io.c */
extern int aw_crt_close(int fd);
extern int aw_conio_pop(void);

/* ---- data exports ------------------------------------------------------- */

APIDATA(msvcrt, int, __argc) = 0;
APIDATA(msvcrt, char **, __argv) = NULL;
APIDATA(msvcrt, int, _sys_nerr) = 43;

/* the classic msvcrt messages for errno 0..42 */
char *__aw_msvcrt__sys_errlist[43] = {
    "No error", "Operation not permitted", "No such file or directory", "No such process",
    "Interrupted function call", "Input/output error", "No such device or address", "Arg list too long",
    "Exec format error", "Bad file descriptor", "No child processes", "Resource temporarily unavailable",
    "Not enough space", "Permission denied", "Bad address", "Unknown error", "Resource device",
    "File exists", "Improper link", "No such device", "Not a directory", "Is a directory",
    "Invalid argument", "Too many open files in system", "Too many open files",
    "Inappropriate I/O control operation", "Unknown error", "File too large", "No space left on device",
    "Invalid seek", "Read-only file system", "Too many links", "Broken pipe", "Domain error",
    "Result too large", "Unknown error", "Resource deadlock avoided", "Unknown error",
    "Filename too long", "No locks available", "Function not implemented", "Directory not empty",
    "Illegal byte sequence"};
AW_EXPORT_ENTRY(msvcrt, "_sys_errlist", __aw_msvcrt__sys_errlist)

/* ---- helpers ------------------------------------------------------------ */

static __thread int doserrno_v;

static void set_doserr(void)
{
    doserrno_v = (int)aw_errno_to_win(errno);
}

static int ascii_lc(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int ascii_uc(int c)
{
    return (c >= 'a' && c <= 'z') ? c - 32 : c;
}

static FILE *gfile(aw_file *f)
{
    return f ? (FILE *)f->_tmpfname : NULL;
}

extern aw_file *aw_file_new(void); /* msvcrt.c: FILE + CRITICAL_SECTION (_FILEX) */

static aw_file *wrap_file(FILE *g, int flag)
{
    aw_file *f = aw_file_new();
    if (!f) {
        fclose(g);
        errno = ENOMEM;
        return NULL;
    }
    f->_file = fileno(g);
    f->_flag = flag;
    f->_bufsiz = 4096;
    f->_tmpfname = (char *)g;
    return f;
}

/* ---- errno / locks / threads ------------------------------------------- */

API(msvcrt, int *, __doserrno, (void))
{
    return &doserrno_v;
}

#define NLOCKS 64
static pthread_mutex_t crt_locks[NLOCKS] = {[0 ... NLOCKS - 1] = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP};

API(msvcrt, void, _lock, (int n))
{
    pthread_mutex_lock(&crt_locks[(unsigned)n % NLOCKS]);
}

API(msvcrt, void, _unlock, (int n))
{
    pthread_mutex_unlock(&crt_locks[(unsigned)n % NLOCKS]);
}

typedef int(AWCDECL *ONEXITPROC)(void);

API(msvcrt, ONEXITPROC, _onexit, (ONEXITPROC fn))
{
    return fn && __aw_msvcrt_atexit((VOIDPROC)fn) == 0 ? fn : NULL;
}

API(msvcrt, int, __lconv_init, (void))
{
    return 0;
}

API(msvcrt, uintptr_t, _beginthreadex,
    (void *sec, unsigned stack, unsigned(AWCALL *start)(void *), void *arg, unsigned flags, unsigned *tid))
{
    DWORD t = 0;
    (void)sec;
    HANDLE h = aw_create_thread((THREADPROC)start, arg, stack, flags, &t);
    if (!h) {
        errno = EAGAIN;
        doserrno_v = 8;
        return 0;
    }
    if (tid)
        *tid = t;
    return (uintptr_t)h;
}

API(msvcrt, void, _endthreadex, (unsigned code))
{
    __aw_kernel32_ExitThread(code);
    __builtin_unreachable();
}

/* _beginthread: like _beginthreadex, but the thread function returns nothing and the thread closes
 * its own handle when it ends (normally or through _endthread). The handle the caller got back is
 * therefore only good until then. */
struct bt_start {
    void(AWCDECL *fn)(void *); /* _beginthread: a cdecl start routine */
    void *arg;
    HANDLE self;
};
static __thread HANDLE bt_self;
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

static DWORD AWCALL bt_thread(void *p)
{
    struct bt_start st = *(struct bt_start *)p;
    free(p);
    bt_self = st.self;
    st.fn(st.arg);
    HANDLE h = bt_self;
    bt_self = NULL;
    if (h)
        __aw_kernel32_CloseHandle(h);
    return 0;
}

API(msvcrt, uintptr_t, _beginthread, (void(AWCDECL * fn)(void *), unsigned stack, void *arg))
{
    if (!fn) {
        errno = EINVAL;
        return (uintptr_t)-1;
    }
    struct bt_start *st = malloc(sizeof *st);
    if (!st) {
        errno = EAGAIN;
        return (uintptr_t)-1;
    }
    st->fn = fn;
    st->arg = arg;
    st->self = NULL;
    HANDLE h = aw_create_thread(bt_thread, st, stack, 4 /* CREATE_SUSPENDED */, NULL);
    if (!h) {
        free(st);
        errno = EAGAIN;
        doserrno_v = 8;
        return (uintptr_t)-1;
    }
    st->self = h; /* the thread is still suspended: it reads this after ResumeThread */
    extern DWORD WINAPI __aw_kernel32_ResumeThread(HANDLE h);
    __aw_kernel32_ResumeThread(h);
    return (uintptr_t)h;
}

API(msvcrt, void, _endthread, (void))
{
    HANDLE h = bt_self;
    bt_self = NULL;
    if (h)
        __aw_kernel32_CloseHandle(h);
    __aw_kernel32_ExitThread(0);
    __builtin_unreachable();
}

API(msvcrt, int, _getpid, (void))
{
    return (int)getpid();
}

API(msvcrt, void, _assert, (const char *msg, const char *file, unsigned line))
{
    fflush(stdout);
    fprintf(stderr, "Assertion failed: %s, file %s, line %u\n", msg ? msg : "?", file ? file : "?", line);
    fflush(stderr);
    __aw_msvcrt_abort();
}

/* ---- memory ------------------------------------------------------------- */

API(msvcrt, void *, _aligned_malloc, (size_t size, size_t align))
{
    void *p = NULL;
    if (align == 0 || (align & (align - 1))) {
        errno = EINVAL;
        return NULL;
    }
    if (align < sizeof(void *))
        align = sizeof(void *);
    if (posix_memalign(&p, align, size ? size : 1))
        return NULL;
    return p;
}

API(msvcrt, void, _aligned_free, (void *p))
{
    free(p);
}

typedef int(AWCDECL *CMPPROC)(const void *, const void *);

static int cmp_tramp(const void *a, const void *b, void *ctx)
{
    return ((CMPPROC)ctx)(a, b);
}

API(msvcrt, void, qsort, (void *base, size_t n, size_t size, CMPPROC cmp))
{
    if (n > 1 && size)
        qsort_r(base, n, size, cmp_tramp, (void *)cmp);
}

API(msvcrt, void *, bsearch, (const void *key, const void *base, size_t n, size_t size, CMPPROC cmp))
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const char *e = (const char *)base + mid * size;
        int c = cmp(key, e);
        if (c == 0)
            return (void *)e;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

API(msvcrt, void *, memchr, (const void *p, int c, size_t n))
{
    return (void *)memchr(p, c, n);
}

/* ---- rand --------------------------------------------------------------- */

static __thread uint32_t rand_seed = 1;

API(msvcrt, void, srand, (unsigned seed))
{
    rand_seed = seed;
}

API(msvcrt, int, rand, (void))
{
    rand_seed = rand_seed * 214013u + 2531011u;
    return (int)((rand_seed >> 16) & 0x7fff);
}

/* ---- math --------------------------------------------------------------- */

API(msvcrt, double, acos, (double x)) { return acos(x); }
API(msvcrt, double, asin, (double x)) { return asin(x); }
API(msvcrt, double, atan, (double x)) { return atan(x); }
API(msvcrt, double, tan, (double x)) { return tan(x); }
API(msvcrt, double, cosh, (double x)) { return cosh(x); }
API(msvcrt, double, sinh, (double x)) { return sinh(x); }
API(msvcrt, double, tanh, (double x)) { return tanh(x); }
API(msvcrt, double, log10, (double x)) { return log10(x); }
API(msvcrt, double, _hypot, (double x, double y)) { return hypot(x, y); }
API(msvcrt, double, frexp, (double x, int *e)) { return frexp(x, e); }
API(msvcrt, double, atof, (const char *s)) { return s ? strtod(s, NULL) : 0.0; }

/* ---- numeric conversion (Windows long is 32 bit) ------------------------- */

API(msvcrt, int32_t, strtol, (const char *s, char **end, int base))
{
    long long v = strtoll(s, end, base);
    if (v > INT32_MAX) {
        errno = ERANGE;
        return INT32_MAX;
    }
    if (v < INT32_MIN) {
        errno = ERANGE;
        return INT32_MIN;
    }
    return (int32_t)v;
}

API(msvcrt, uint32_t, strtoul, (const char *s, char **end, int base))
{
    const char *p = s;
    int neg = 0;
    while (*p == ' ' || (*p >= 9 && *p <= 13))
        p++;
    if (*p == '-' || *p == '+') {
        neg = *p == '-';
        p++;
    }
    char *e;
    int saved = errno;
    errno = 0;
    unsigned long long v = strtoull(p, &e, base);
    int erange = errno == ERANGE;
    if (errno == 0)
        errno = saved;
    if (e == p) {
        if (end)
            *end = (char *)s;
        return 0;
    }
    if (end)
        *end = e;
    if (erange || v > 0xffffffffull) {
        errno = ERANGE;
        return 0xffffffffu;
    }
    return neg ? (uint32_t)(0u - (uint32_t)v) : (uint32_t)v;
}

API(msvcrt, int, atoi, (const char *s))
{
    return (int)__aw_msvcrt_strtol(s, NULL, 10);
}

API(msvcrt, int32_t, atol, (const char *s))
{
    return __aw_msvcrt_strtol(s, NULL, 10);
}

static char *u64_to_str(uint64_t v, char *buf, int radix, int neg)
{
    char tmp[72];
    int n = 0;
    if (radix < 2 || radix > 36)
        radix = 10;
    do {
        int d = (int)(v % (unsigned)radix);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= (unsigned)radix;
    } while (v);
    char *o = buf;
    if (neg)
        *o++ = '-';
    while (n)
        *o++ = tmp[--n];
    *o = 0;
    return buf;
}

API(msvcrt, char *, _itoa, (int v, char *buf, int radix))
{
    if (radix == 10 && v < 0)
        return u64_to_str(0u - (uint64_t)(int64_t)v, buf, 10, 1);
    return u64_to_str((uint32_t)v, buf, radix, 0);
}

API(msvcrt, char *, _ltoa, (int32_t v, char *buf, int radix))
{
    if (radix == 10 && v < 0)
        return u64_to_str((uint64_t)(-(int64_t)v), buf, 10, 1);
    return u64_to_str((uint32_t)v, buf, radix, 0);
}

API(msvcrt, char *, _ultoa, (uint32_t v, char *buf, int radix))
{
    return u64_to_str(v, buf, radix, 0);
}

API(msvcrt, char *, _i64toa, (int64_t v, char *buf, int radix))
{
    if (radix == 10 && v < 0)
        return u64_to_str(0 - (uint64_t)v, buf, 10, 1);
    return u64_to_str((uint64_t)v, buf, radix, 0);
}

API(msvcrt, char *, _ui64toa, (uint64_t v, char *buf, int radix))
{
    return u64_to_str(v, buf, radix, 0);
}

/* ---- narrow string functions -------------------------------------------- */

API(msvcrt, char *, _strdup, (const char *s))
{
    return s ? strdup(s) : NULL;
}

API(msvcrt, int, _strnicmp, (const char *a, const char *b, size_t n))
{
    for (; n; n--, a++, b++) {
        int x = ascii_lc((unsigned char)*a), y = ascii_lc((unsigned char)*b);
        if (x != y)
            return x - y;
        if (!x)
            return 0;
    }
    return 0;
}

API(msvcrt, char *, _strupr, (char *s))
{
    for (char *p = s; *p; p++)
        *p = (char)ascii_uc((unsigned char)*p);
    return s;
}

API(msvcrt, char *, _strrev, (char *s))
{
    size_t n = strlen(s);
    for (size_t i = 0; i < n / 2; i++) {
        char t = s[i];
        s[i] = s[n - 1 - i];
        s[n - 1 - i] = t;
    }
    return s;
}

API(msvcrt, size_t, strcspn, (const char *s, const char *rej)) { return strcspn(s, rej); }
API(msvcrt, size_t, strspn, (const char *s, const char *acc)) { return strspn(s, acc); }
API(msvcrt, char *, strpbrk, (const char *s, const char *acc)) { return (char *)strpbrk(s, acc); }
API(msvcrt, int, strcoll, (const char *a, const char *b)) { return strcmp(a, b); }

API(msvcrt, size_t, strxfrm, (char *d, const char *s, size_t n))
{
    size_t l = strlen(s);
    if (d && n) {
        strncpy(d, s, n);
        if (l >= n)
            d[n - 1] = 0;
    }
    return l;
}

/* ---- wide string functions (16-bit wchar_t) ----------------------------- */

static pthread_once_t wloc_once = PTHREAD_ONCE_INIT;
static locale_t wloc;

static void wloc_init(void)
{
    wloc = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    if (!wloc)
        wloc = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", (locale_t)0);
}

static unsigned wlower(unsigned c)
{
    if (c < 128)
        return (unsigned)ascii_lc((int)c);
    if (c >= 0xd800 && c < 0xe000)
        return c;
    pthread_once(&wloc_once, wloc_init);
    return wloc ? (unsigned)towlower_l((wint_t)c, wloc) : c;
}

static unsigned wupper(unsigned c)
{
    if (c < 128)
        return (unsigned)ascii_uc((int)c);
    if (c >= 0xd800 && c < 0xe000)
        return c;
    pthread_once(&wloc_once, wloc_init);
    return wloc ? (unsigned)towupper_l((wint_t)c, wloc) : c;
}

API(msvcrt, unsigned, towlower, (unsigned c))
{
    return c > 0xffff ? c : wlower(c);
}

API(msvcrt, unsigned, towupper, (unsigned c))
{
    return c > 0xffff ? c : wupper(c);
}

API(msvcrt, WCHAR *, wcscpy, (WCHAR *d, const WCHAR *s))
{
    WCHAR *r = d;
    while ((*d++ = *s++))
        ;
    return r;
}

API(msvcrt, int, wcsncmp, (const WCHAR *a, const WCHAR *b, size_t n))
{
    for (; n; n--, a++, b++) {
        if (*a != *b)
            return (int)*a - (int)*b;
        if (!*a)
            return 0;
    }
    return 0;
}

API(msvcrt, WCHAR *, wcsstr, (const WCHAR *h, const WCHAR *n))
{
    if (!*n)
        return (WCHAR *)h;
    size_t nl = aw_wcslen(n);
    for (; *h; h++)
        if (*h == *n && !__aw_msvcrt_wcsncmp(h, n, nl))
            return (WCHAR *)h;
    return NULL;
}

API(msvcrt, int, _wcsicmp, (const WCHAR *a, const WCHAR *b))
{
    for (;; a++, b++) {
        unsigned x = wlower(*a), y = wlower(*b);
        if (x != y)
            return (int)x - (int)y;
        if (!x)
            return 0;
    }
}

API(msvcrt, int, _wcsnicmp, (const WCHAR *a, const WCHAR *b, size_t n))
{
    for (; n; n--, a++, b++) {
        unsigned x = wlower(*a), y = wlower(*b);
        if (x != y)
            return (int)x - (int)y;
        if (!x)
            return 0;
    }
    return 0;
}

API(msvcrt, int, wcscoll, (const WCHAR *a, const WCHAR *b))
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)*a - (int)*b;
}

API(msvcrt, size_t, wcsxfrm, (WCHAR *d, const WCHAR *s, size_t n))
{
    size_t l = aw_wcslen(s);
    if (d && n) {
        size_t c = l < n ? l : n - 1;
        memcpy(d, s, c * sizeof(WCHAR));
        d[c] = 0;
    }
    return l;
}

/* narrow strings are UTF-8 in this runtime (ANSI code page 65001) */
API(msvcrt, size_t, mbstowcs, (WCHAR *dst, const char *src, size_t n))
{
    if (!dst)
        return (size_t)aw_u2w_buf(src, -1, NULL, 0);
    int need = aw_u2w_buf(src, -1, dst, (int)n);
    size_t w = (size_t)need < n ? (size_t)need : n;
    if (w < n)
        dst[w] = 0;
    return w;
}

API(msvcrt, size_t, wcstombs, (char *dst, const WCHAR *src, size_t n))
{
    if (!dst)
        return (size_t)aw_w2u_buf(src, -1, NULL, 0);
    char *u = aw_w2u(src, -1);
    if (!u)
        return (size_t)-1;
    size_t l = strlen(u), m = l < n ? l : n;
    while (m > 0 && m < l && ((unsigned char)u[m] & 0xc0) == 0x80)
        m--;
    memcpy(dst, u, m);
    if (m < n)
        dst[m] = 0;
    free(u);
    return m;
}

/* ---- ctype (C locale) ---------------------------------------------------- */

#define CT_UPPER 0x1
#define CT_LOWER 0x2
#define CT_DIGIT 0x4
#define CT_SPACE 0x8
#define CT_PUNCT 0x10
#define CT_CNTRL 0x20
#define CT_BLANK 0x40
#define CT_HEX 0x80
#define CT_ALPHA 0x100

static int ctype_bits(unsigned c)
{
    int b = 0;
    if (c >= 128)
        return 0;
    if (c >= 'A' && c <= 'Z')
        b |= CT_UPPER | CT_ALPHA;
    if (c >= 'a' && c <= 'z')
        b |= CT_LOWER | CT_ALPHA;
    if (c >= '0' && c <= '9')
        b |= CT_DIGIT | CT_HEX;
    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))
        b |= CT_HEX;
    if (c == ' ' || (c >= 9 && c <= 13))
        b |= CT_SPACE;
    if (c == ' ' || c == '\t')
        b |= CT_BLANK;
    if (c < 32 || c == 127)
        b |= CT_CNTRL;
    if (c > 32 && c < 127 && !(b & (CT_ALPHA | CT_DIGIT)))
        b |= CT_PUNCT;
    return b;
}

#define CTYPE_FN(name, mask)                                                                               \
    API(msvcrt, int, name, (int c)) { return (c >= 0 && c < 128) ? ((ctype_bits((unsigned)c) & (mask)) != 0) : 0; }

CTYPE_FN(isalnum, CT_ALPHA | CT_DIGIT)
CTYPE_FN(isalpha, CT_ALPHA)
CTYPE_FN(iscntrl, CT_CNTRL)
CTYPE_FN(isgraph, CT_ALPHA | CT_DIGIT | CT_PUNCT)
CTYPE_FN(islower, CT_LOWER)
CTYPE_FN(isprint, CT_ALPHA | CT_DIGIT | CT_PUNCT | CT_BLANK)
CTYPE_FN(ispunct, CT_PUNCT)
CTYPE_FN(isspace, CT_SPACE)
CTYPE_FN(isupper, CT_UPPER)
CTYPE_FN(isxdigit, CT_HEX)

API(msvcrt, int, _isctype, (int c, int mask))
{
    return (c >= 0 && c < 128) ? (ctype_bits((unsigned)c) & mask) != 0 : 0;
}

API(msvcrt, int, iswctype, (unsigned c, unsigned mask))
{
    int b;
    if (c < 128) {
        b = ctype_bits(c);
    } else if (c >= 0xd800 && c < 0xe000) {
        b = 0;
    } else {
        pthread_once(&wloc_once, wloc_init);
        b = 0;
        if (wloc) {
            if (iswupper_l(c, wloc))
                b |= CT_UPPER | CT_ALPHA;
            if (iswlower_l(c, wloc))
                b |= CT_LOWER | CT_ALPHA;
            if (iswalpha_l(c, wloc))
                b |= CT_ALPHA;
            if (iswspace_l(c, wloc))
                b |= CT_SPACE;
            if (iswpunct_l(c, wloc))
                b |= CT_PUNCT;
            if (iswcntrl_l(c, wloc))
                b |= CT_CNTRL;
        }
    }
    return (b & mask) != 0;
}

/* ---- locale ------------------------------------------------------------- */

API(msvcrt, char *, setlocale, (int category, const char *locale))
{
    static char c_name[] = "C";
    if (category < 0 || category > 5)
        return NULL;
    if (!locale || !*locale || !strcmp(locale, "C") || !strcmp(locale, "POSIX"))
        return c_name;
    return NULL;
}

/* ---- stdio streams ------------------------------------------------------- */

API(msvcrt, char *, fgets, (char *buf, int n, aw_file *f))
{
    FILE *g = gfile(f);
    return g && n > 0 ? fgets(buf, n, g) : NULL;
}

API(msvcrt, int, fseek, (aw_file *f, int32_t off, int whence))
{
    FILE *g = gfile(f);
    if (!g) {
        errno = EINVAL;
        return -1;
    }
    return fseeko(g, (off_t)off, whence);
}

API(msvcrt, int, _fseeki64, (aw_file *f, int64_t off, int whence))
{
    FILE *g = gfile(f);
    if (!g) {
        errno = EINVAL;
        return -1;
    }
    return fseeko(g, (off_t)off, whence);
}

API(msvcrt, int32_t, ftell, (aw_file *f))
{
    FILE *g = gfile(f);
    if (!g) {
        errno = EINVAL;
        return -1;
    }
    off_t p = ftello(g);
    if (p > INT32_MAX) {
        errno = EINVAL;
        return -1;
    }
    return (int32_t)p;
}

API(msvcrt, int64_t, _ftelli64, (aw_file *f))
{
    FILE *g = gfile(f);
    if (!g) {
        errno = EINVAL;
        return -1;
    }
    return (int64_t)ftello(g);
}

API(msvcrt, int, fgetpos, (aw_file *f, int64_t *pos))
{
    FILE *g = gfile(f);
    if (!g || !pos) {
        errno = EINVAL;
        return -1;
    }
    off_t p = ftello(g);
    if (p < 0)
        return -1;
    *pos = (int64_t)p;
    return 0;
}

API(msvcrt, int, fsetpos, (aw_file *f, const int64_t *pos))
{
    FILE *g = gfile(f);
    if (!g || !pos) {
        errno = EINVAL;
        return -1;
    }
    return fseeko(g, (off_t)*pos, SEEK_SET);
}

API(msvcrt, int, feof, (aw_file *f))
{
    FILE *g = gfile(f);
    return g ? feof(g) != 0 : 0;
}

API(msvcrt, int, ferror, (aw_file *f))
{
    FILE *g = gfile(f);
    return g ? ferror(g) != 0 : 0;
}

API(msvcrt, void, clearerr, (aw_file *f))
{
    FILE *g = gfile(f);
    if (g)
        clearerr(g);
}

API(msvcrt, void, rewind, (aw_file *f))
{
    FILE *g = gfile(f);
    if (g) {
        fseeko(g, 0, SEEK_SET);
        clearerr(g);
    }
}

API(msvcrt, int, getc, (aw_file *f))
{
    FILE *g = gfile(f);
    return g ? getc(g) : -1;
}

API(msvcrt, int, fgetc, (aw_file *f))
{
    FILE *g = gfile(f);
    return g ? fgetc(g) : -1;
}

API(msvcrt, int, putc, (int c, aw_file *f))
{
    FILE *g = gfile(f);
    return g ? putc(c, g) : -1;
}

API(msvcrt, int, ungetc, (int c, aw_file *f))
{
    FILE *g = gfile(f);
    return g ? ungetc(c, g) : -1;
}

API(msvcrt, void, setbuf, (aw_file *f, char *buf))
{
    FILE *g = gfile(f);
    if (g)
        setvbuf(g, buf, buf ? _IOFBF : _IONBF, 4096);
}

/* Wide stream I/O: streams are byte streams holding UTF-8 text. */
/* one UTF-8 character from the stream: its code point, 0xffff at end of file; a byte that does not
 * start a valid sequence is returned as itself */
static unsigned utf8_getc(FILE *g)
{
    int c = getc(g);
    if (c == EOF)
        return 0xffff;
    if (c < 0x80)
        return (unsigned)c;
    int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 ? 1 : 0;
    unsigned cp = (unsigned)c & (0x3fu >> extra);
    if (!extra)
        return (unsigned)c;
    for (int i = 0; i < extra; i++) {
        int d = getc(g);
        if (d == EOF || (d & 0xc0) != 0x80) {
            if (d != EOF)
                ungetc(d, g);
            return (unsigned)c;
        }
        cp = (cp << 6) | ((unsigned)d & 0x3f);
    }
    return cp;
}

API(msvcrt, unsigned, getwc, (aw_file *f))
{
    FILE *g = gfile(f);
    if (!g)
        return 0xffff;
    unsigned cp = utf8_getc(g);
    return cp > 0xffff ? 0xfffd : cp; /* one wint_t: no surrogate pair */
}

API(msvcrt, unsigned, putwc, (unsigned wc, aw_file *f))
{
    FILE *g = gfile(f);
    if (!g)
        return 0xffff;
    WCHAR w = (WCHAR)wc;
    char u[8];
    int n = aw_w2u_buf(&w, 1, u, sizeof u);
    if (n <= 0 || n > 4 || fwrite(u, 1, (size_t)n, g) != (size_t)n)
        return 0xffff;
    return wc & 0xffff;
}

API(msvcrt, unsigned, ungetwc, (unsigned wc, aw_file *f))
{
    FILE *g = gfile(f);
    if (!g || (wc & 0xffff) == 0xffff)
        return 0xffff;
    WCHAR w = (WCHAR)wc;
    char u[8];
    int n = aw_w2u_buf(&w, 1, u, sizeof u);
    if (n <= 0 || n > 4)
        return 0xffff;
    for (int i = n - 1; i >= 0; i--)
        if (ungetc((unsigned char)u[i], g) == EOF)
            return 0xffff;
    return wc & 0xffff;
}

ALIAS(msvcrt, fgetwc, __aw_msvcrt_getwc);
ALIAS(msvcrt, fputwc, __aw_msvcrt_putwc);

/* fputws / fgetws: the stream holds UTF-8 like putwc/getwc; the whole string is converted at once so
 * that surrogate pairs become one UTF-8 sequence */
API(msvcrt, int, fputws, (const WCHAR *s, aw_file *f))
{
    FILE *g = gfile(f);
    if (!g || !s) {
        errno = EINVAL;
        return -1;
    }
    char *u = aw_w2u(s, -1);
    if (!u)
        return -1;
    size_t n = strlen(u);
    int r = fwrite(u, 1, n, g) == n ? 0 : -1;
    free(u);
    return r;
}

API(msvcrt, WCHAR *, fgetws, (WCHAR *buf, int n, aw_file *f))
{
    if (!buf || n <= 0 || !gfile(f)) {
        errno = EINVAL;
        return NULL;
    }
    FILE *g = gfile(f);
    int i = 0;
    while (i < n - 1) {
        unsigned c = utf8_getc(g);
        if (c == 0xffff)
            break;
        if (c > 0xffff) { /* a supplementary character: two code units, if both fit */
            if (i + 2 > n - 1) { /* put its UTF-8 bytes back for the next read */
                char u[4] = {(char)(0xf0 | (c >> 18)), (char)(0x80 | ((c >> 12) & 0x3f)),
                             (char)(0x80 | ((c >> 6) & 0x3f)), (char)(0x80 | (c & 0x3f))};
                for (int k = 3; k >= 0; k--)
                    ungetc((unsigned char)u[k], g);
                break;
            }
            buf[i++] = (WCHAR)(0xD800 | ((c - 0x10000) >> 10));
            buf[i++] = (WCHAR)(0xDC00 | ((c - 0x10000) & 0x3ff));
            continue;
        }
        buf[i++] = (WCHAR)c;
        if (c == '\n')
            break;
    }
    if (i == 0)
        return NULL;
    buf[i] = 0;
    return buf;
}

API(msvcrt, int, _fileno, (aw_file *f))
{
    if (!f) {
        errno = EINVAL;
        return -1;
    }
    return f->_file;
}

API(msvcrt, aw_file *, _fdopen, (int fd, const char *mode))
{
    if (!mode || fd < 0) {
        errno = EINVAL;
        return NULL;
    }
    char base = mode[0];
    if (base != 'r' && base != 'w' && base != 'a') {
        errno = EINVAL;
        return NULL;
    }
    int plus = strchr(mode, '+') != NULL;
    char gmode[3] = {base, plus ? '+' : 0, 0};
    FILE *g = fdopen(fd, gmode);
    if (!g)
        return NULL;
    return wrap_file(g, plus ? AW_IORW : (base == 'r' ? AW_IOREAD : AW_IOWRT));
}

API(msvcrt, aw_file *, _wfopen, (const WCHAR *path, const WCHAR *mode))
{
    if (!path || !mode) {
        errno = EINVAL;
        return NULL;
    }
    char *p = aw_w2u(path, -1), *m = aw_w2u(mode, -1);
    aw_file *f = NULL;
    if (p && m)
        f = __aw_msvcrt_fopen(p, m);
    free(p);
    free(m);
    return f;
}

/* ---- low-level file descriptors ------------------------------------------ */

static int open_flags(int oflag)
{
    int fl = oflag & 3;
    if (oflag & 0x8)
        fl |= O_APPEND;
    if (oflag & 0x100)
        fl |= O_CREAT;
    if (oflag & 0x200)
        fl |= O_TRUNC;
    if (oflag & 0x400)
        fl |= O_EXCL;
    if (oflag & 0x80)
        fl |= O_CLOEXEC;
    return fl;
}

static int do_open(const char *winpath, int oflag, int pmode)
{
    char *u = aw_unix_path(winpath);
    if (!u) {
        errno = EINVAL;
        return -1;
    }
    int fd = open(u, open_flags(oflag), (pmode & 0x80) ? 0666 : 0444);
    if (fd >= 0 && (oflag & 0x40)) /* _O_TEMPORARY: deleted when closed (unlinked right away here) */
        unlink(u);
    free(u);
    if (fd < 0)
        set_doserr();
    else
        aw_crt_note_open(fd, oflag); /* ucrt_io.c: text/binary request, fd <-> HANDLE table */
    return fd;
}

API(msvcrt, int, _open, (const char *path, int oflag, int pmode))
{
    return do_open(path, oflag, pmode);
}

API(msvcrt, int, _wopen, (const WCHAR *path, int oflag, int pmode))
{
    char *p = aw_w2u(path, -1);
    int r = p ? do_open(p, oflag, pmode) : (errno = EINVAL, -1);
    free(p);
    return r;
}

API(msvcrt, int, _close, (int fd))
{
    int hr = aw_crt_close(fd); /* ucrt_io.c: releases the HANDLE attached to fd, if any */
    if (hr != -2)
        return hr;
    int r = close(fd);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _read, (int fd, void *buf, unsigned n))
{
    ssize_t r = read(fd, buf, n);
    if (r < 0)
        set_doserr();
    return (int)r;
}

API(msvcrt, int, _write, (int fd, const void *buf, unsigned n))
{
    ssize_t r = write(fd, buf, n);
    if (r < 0)
        set_doserr();
    return (int)r;
}

API(msvcrt, int64_t, _lseeki64, (int fd, int64_t off, int whence))
{
    off_t r = lseek(fd, (off_t)off, whence);
    if (r < 0)
        set_doserr();
    return (int64_t)r;
}

API(msvcrt, int64_t, _filelengthi64, (int fd))
{
    struct stat st;
    if (fstat(fd, &st)) {
        set_doserr();
        return -1;
    }
    return (int64_t)st.st_size;
}

/* ---- stat ------------------------------------------------------------------ */

/* struct _stat64 (x64 msvcrt) */
struct win_stat64 {
    uint32_t st_dev;
    uint16_t st_ino;
    uint16_t st_mode;
    int16_t st_nlink, st_uid, st_gid;
    int16_t pad;
    uint32_t st_rdev;
    uint32_t pad2;
    int64_t st_size, w_atime, w_mtime, w_ctime;
};
_Static_assert(sizeof(struct win_stat64) == 56, "struct _stat64");

static void fill_stat64(struct win_stat64 *o, const struct stat *st)
{
    memset(o, 0, sizeof *o);
    uint16_t m = 0;
    if (S_ISDIR(st->st_mode))
        m = 0x4000 | 0x100 | 0x40; /* _S_IFDIR, read, execute */
    else if (S_ISCHR(st->st_mode))
        m = 0x2000;
    else if (S_ISFIFO(st->st_mode))
        m = 0x1000;
    else
        m = 0x8000;
    if (!S_ISCHR(st->st_mode) && !S_ISFIFO(st->st_mode)) {
        m |= 0x100;
        if (st->st_mode & S_IWUSR)
            m |= 0x80;
        if (S_ISREG(st->st_mode) && (st->st_mode & S_IXUSR))
            m |= 0x40;
    } else {
        m |= 0x180;
    }
    m |= (uint16_t)((m & 0x1c0) >> 3) | (uint16_t)((m & 0x1c0) >> 6); /* group and other mirror the owner */
    o->st_mode = m;
    o->st_dev = o->st_rdev = 2;
    o->st_ino = (uint16_t)st->st_ino;
    o->st_nlink = (int16_t)(st->st_nlink > 0x7fff ? 0x7fff : st->st_nlink);
    o->st_size = (int64_t)st->st_size;
    o->w_atime = (int64_t)st->st_atime;
    o->w_mtime = (int64_t)st->st_mtime;
    o->w_ctime = (int64_t)st->st_ctime;
}

static int do_stat(const char *winpath, struct win_stat64 *out)
{
    char *u = aw_unix_path(winpath);
    struct stat st;
    int r = -1;
    if (u && out && !stat(u, &st)) {
        fill_stat64(out, &st);
        r = 0;
    } else if (!u || !out) {
        errno = EINVAL;
    }
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _stat64, (const char *path, struct win_stat64 *out))
{
    return do_stat(path, out);
}

API(msvcrt, int, _wstat64, (const WCHAR *path, struct win_stat64 *out))
{
    char *p = aw_w2u(path, -1);
    int r = p ? do_stat(p, out) : (errno = EINVAL, -1);
    free(p);
    return r;
}

API(msvcrt, int, _fstat64, (int fd, struct win_stat64 *out))
{
    struct stat st;
    if (!out || fstat(fd, &st)) {
        if (out)
            set_doserr();
        else
            errno = EINVAL;
        return -1;
    }
    fill_stat64(out, &st);
    return 0;
}

/* ---- path / directory / file operations --------------------------------------- */

static int do_unlink(const char *winpath)
{
    char *u = aw_unix_path(winpath);
    if (!u) {
        errno = EINVAL;
        return -1;
    }
    int r = unlink(u);
    if (r && errno == EISDIR)
        errno = EACCES;
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _unlink, (const char *path))
{
    return do_unlink(path);
}

API(msvcrt, int, remove, (const char *path))
{
    return do_unlink(path);
}

API(msvcrt, int, _wremove, (const WCHAR *path))
{
    char *p = aw_w2u(path, -1);
    int r = p ? do_unlink(p) : (errno = EINVAL, -1);
    free(p);
    return r;
}

API(msvcrt, int, _wrename, (const WCHAR *from, const WCHAR *to))
{
    char *a = aw_unix_pathW(from), *b = aw_unix_pathW(to);
    int r = -1;
    if (!a || !b) {
        errno = EINVAL;
    } else {
        struct stat st;
        if (!lstat(b, &st))
            errno = EEXIST; /* Windows rename never replaces an existing file */
        else
            r = rename(a, b);
    }
    free(a);
    free(b);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, rename, (const char *from, const char *to))
{
    char *a = aw_unix_path(from), *b = aw_unix_path(to);
    int r = -1;
    if (!a || !b) {
        errno = EINVAL;
    } else {
        struct stat st;
        if (!lstat(b, &st))
            errno = EEXIST; /* Windows rename never replaces an existing file */
        else
            r = rename(a, b);
    }
    free(a);
    free(b);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _wmkdir, (const WCHAR *path))
{
    char *u = aw_unix_pathW(path);
    int r = u ? mkdir(u, 0777) : (errno = EINVAL, -1);
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _wchdir, (const WCHAR *path))
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    /* one chdir only, through kernel32 so the runtime's current-directory string stays in
     * sync (changing directory twice moved a relative "..", as Irrlicht uses, two levels up) */
    char *u = aw_unix_pathW(path);
    struct stat st;
    int ok = u && stat(u, &st) == 0 && S_ISDIR(st.st_mode);
    if (!ok && u && !errno)
        errno = ENOTDIR;
    free(u);
    if (!ok) {
        set_doserr();
        return -1;
    }
    if (!__aw_kernel32_SetCurrentDirectoryW(path)) {
        errno = ENOENT;
        set_doserr();
        return -1;
    }
    return 0;
}

API(msvcrt, int, _waccess, (const WCHAR *path, int mode))
{
    char *u = aw_unix_pathW(path);
    int r = -1;
    if (u) {
        int m = F_OK;
        if (mode & 2)
            m |= W_OK;
        if (mode & 4)
            m |= R_OK;
        r = access(u, m);
    } else {
        errno = EINVAL;
    }
    free(u);
    if (r)
        set_doserr();
    return r;
}

static WCHAR *cwd_wide(void)
{
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd))
        return NULL;
    char *w = aw_win_path(cwd);
    if (!w)
        return NULL;
    WCHAR *r = aw_u2w(w, -1);
    free(w);
    return r;
}

API(msvcrt, WCHAR *, _wgetcwd, (WCHAR *buf, int size))
{
    WCHAR *w = cwd_wide();
    if (!w) {
        errno = ENOMEM;
        return NULL;
    }
    size_t n = aw_wcslen(w);
    if (buf) {
        if (size <= 0 || (size_t)size < n + 1) {
            free(w);
            errno = ERANGE;
            return NULL;
        }
        memcpy(buf, w, (n + 1) * sizeof(WCHAR));
        free(w);
        return buf;
    }
    if ((size_t)size > n + 1) {
        WCHAR *r = realloc(w, (size_t)size * sizeof(WCHAR));
        if (r)
            w = r;
    }
    return w;
}

API(msvcrt, char *, _getcwd, (char *buf, int size))
{
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) {
        set_doserr();
        return NULL;
    }
    char *w = aw_win_path(cwd);
    if (!w) {
        errno = ENOMEM;
        return NULL;
    }
    size_t n = strlen(w);
    if (buf) {
        if (size <= 0 || (size_t)size < n + 1) {
            free(w);
            errno = ERANGE;
            return NULL;
        }
        memcpy(buf, w, n + 1);
        free(w);
        return buf;
    }
    if ((size_t)size > n + 1) {
        char *r = realloc(w, (size_t)size);
        if (r)
            w = r;
    }
    return w;
}

API(msvcrt, WCHAR *, _wfullpath, (WCHAR *buf, const WCHAR *path, size_t max))
{
    static const WCHAR dot[2] = {'.', 0};
    WCHAR tmp[4096];
    DWORD n = __aw_kernel32_GetFullPathNameW(path && *path ? path : dot, 4096, tmp, NULL);
    if (n == 0 || n >= 4096) {
        errno = ERANGE;
        return NULL;
    }
    if (!buf) {
        buf = malloc((n + 1 > max ? n + 1 : max) * sizeof(WCHAR));
        if (!buf) {
            errno = ENOMEM;
            return NULL;
        }
    } else if (n + 1 > max) {
        errno = ERANGE;
        return NULL;
    }
    memcpy(buf, tmp, (n + 1) * sizeof(WCHAR));
    return buf;
}

/* ---- _wfindfirst64 / _wfindnext64 / _findclose ----------------------------- */

struct win_wfinddata64 {
    uint32_t attrib;
    LONGLONG time_create, time_access, time_write, size;
    WCHAR name[260];
};
_Static_assert(sizeof(struct win_wfinddata64) == 560, "struct _wfinddata64_t");

struct find_state {
    char *dir;   /* unix directory */
    char *pat;   /* fnmatch pattern */
    char **names; /* listing in NTFS order: ".", "..", then case-insensitive */
    size_t n, pos;
};

/* NTFS order: "." and ".." first, then names compared case-insensitively (ordinal upper-case) */
static int ntfs_cmp(const void *a, const void *b)
{
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    int rx = !strcmp(x, ".") ? 0 : !strcmp(x, "..") ? 1 : 2;
    int ry = !strcmp(y, ".") ? 0 : !strcmp(y, "..") ? 1 : 2;
    if (rx != ry)
        return rx - ry;
    int c = strcasecmp(x, y);
    return c ? c : strcmp(x, y);
}

/* Directory listing in the order Windows find APIs return it (shared with kernel32's
 * FindFirstFile). Returns a malloc'd array of malloc'd names, NULL on error (errno set). */
char **aw_dir_list(const char *dir, size_t *count)
{
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    size_t n = 0, cap = 32;
    char **v = malloc(cap * sizeof *v);
    struct dirent *de;
    while (v && (de = readdir(d))) {
        if (n == cap)
            v = realloc(v, (cap *= 2) * sizeof *v);
        if (v)
            v[n++] = strdup(de->d_name);
    }
    closedir(d);
    if (!v) {
        errno = ENOMEM;
        return NULL;
    }
    qsort(v, n, sizeof *v, ntfs_cmp);
    *count = n;
    return v;
}

/* Find handles are small positive integers like real msvcrt's: MinGW code (Irrlicht) keeps
 * the handle in a 32-bit long. */
#define MAX_FINDS 4096
static struct find_state *finds[MAX_FINDS];
static pthread_mutex_t finds_lock = PTHREAD_MUTEX_INITIALIZER;

static intptr_t find_put(struct find_state *fs)
{
    pthread_mutex_lock(&finds_lock);
    for (int i = 0; i < MAX_FINDS; i++)
        if (!finds[i]) {
            finds[i] = fs;
            pthread_mutex_unlock(&finds_lock);
            return 0x100 + i * 4;
        }
    pthread_mutex_unlock(&finds_lock);
    return -1;
}

static struct find_state *find_get(intptr_t h, int take)
{
    intptr_t i = (h - 0x100) / 4;
    if (h < 0x100 || (h & 3) || i >= MAX_FINDS)
        return NULL;
    pthread_mutex_lock(&finds_lock);
    struct find_state *fs = finds[i];
    if (take)
        finds[i] = NULL;
    pthread_mutex_unlock(&finds_lock);
    return fs;
}

static void find_free(struct find_state *fs)
{
    for (size_t i = 0; i < fs->n; i++)
        free(fs->names[i]);
    free(fs->names);
    free(fs->dir);
    free(fs->pat);
    free(fs);
}

static int find_fill(struct find_state *fs, struct win_wfinddata64 *fd)
{
    while (fs->pos < fs->n) {
        const char *name = fs->names[fs->pos++];
        if (fnmatch(fs->pat, name, FNM_CASEFOLD))
            continue;
        char *full = malloc(strlen(fs->dir) + strlen(name) + 2);
        if (!full)
            return -1;
        sprintf(full, "%s/%s", fs->dir, name);
        struct stat st;
        int bad = stat(full, &st) && lstat(full, &st);
        free(full);
        if (bad)
            continue;
        memset(fd, 0, sizeof *fd);
        uint32_t a = 0;
        if (S_ISDIR(st.st_mode))
            a |= 0x10;
        if (!(st.st_mode & S_IWUSR))
            a |= 0x1;
        if (name[0] == '.' && strcmp(name, ".") && strcmp(name, ".."))
            a |= 0x2;
        if (!a)
            a = 0x20; /* _A_ARCH, as NTFS reports plain files */
        fd->attrib = a;
        fd->time_create = (int64_t)st.st_ctime;
        fd->time_access = (int64_t)st.st_atime;
        fd->time_write = (int64_t)st.st_mtime;
        fd->size = S_ISDIR(st.st_mode) ? 0 : (int64_t)st.st_size;
        int n = aw_u2w_buf(name, -1, fd->name, 259);
        fd->name[n > 259 ? 259 : n] = 0;
        return 0;
    }
    return -1;
}

API(msvcrt, intptr_t, _wfindfirst64, (const WCHAR *spec, struct win_wfinddata64 *fd))
{
    if (!spec || !fd) {
        errno = EINVAL;
        return -1;
    }
    char *u = aw_w2u(spec, -1);
    if (!u || !*u) {
        free(u);
        errno = ENOENT;
        return -1;
    }
    char *sep = NULL;
    for (char *p = u; *p; p++)
        if (*p == '\\' || *p == '/' || (*p == ':' && p == u + 1))
            sep = p;
    char *dirwin, *pat;
    if (sep) {
        pat = strdup(sep + 1);
        size_t dl = (size_t)(sep - u) + 1;
        dirwin = malloc(dl + 1);
        if (dirwin) {
            memcpy(dirwin, u, dl);
            dirwin[dl] = 0;
        }
    } else {
        pat = strdup(u);
        dirwin = strdup(".");
    }
    free(u);
    if (!pat || !dirwin) {
        free(pat);
        free(dirwin);
        errno = ENOMEM;
        return -1;
    }
    char *dirunix = aw_unix_path(dirwin);
    free(dirwin);
    /* Windows wildcard -> fnmatch pattern: "*.*" matches everything, '[' and '\' are literal */
    char *fp = malloc(strlen(pat) * 3 + 1);
    size_t o = 0;
    if (fp && (!strcmp(pat, "*.*") || !*pat)) {
        fp[o++] = '*';
    } else if (fp) {
        for (char *p = pat; *p; p++) {
            if (*p == '[')
                o += (size_t)sprintf(fp + o, "[[]");
            else
                fp[o++] = *p;
        }
    }
    if (fp)
        fp[o] = 0;
    free(pat);
    struct find_state *fs = calloc(1, sizeof *fs);
    if (!fs || !dirunix || !fp) {
        free(fs);
        free(dirunix);
        free(fp);
        errno = ENOMEM;
        return -1;
    }
    fs->dir = dirunix;
    fs->pat = fp;
    fs->names = aw_dir_list(dirunix, &fs->n);
    if (!fs->names) {
        set_doserr();
        find_free(fs);
        return -1;
    }
    if (find_fill(fs, fd)) {
        find_free(fs);
        errno = ENOENT;
        doserrno_v = 18;
        return -1;
    }
    intptr_t h = find_put(fs);
    if (h < 0) {
        find_free(fs);
        errno = EMFILE;
        return -1;
    }
    return h;
}

API(msvcrt, int, _wfindnext64, (intptr_t h, struct win_wfinddata64 *fd))
{
    struct find_state *fs = find_get(h, 0);
    if (!fs || !fd) {
        errno = EINVAL;
        return -1;
    }
    if (find_fill(fs, fd)) {
        errno = ENOENT;
        doserrno_v = 18;
        return -1;
    }
    return 0;
}

API(msvcrt, int, _findclose, (intptr_t h))
{
    struct find_state *fs = find_get(h, 1);
    if (!fs) {
        errno = EINVAL;
        return -1;
    }
    find_free(fs);
    return 0;
}

/* ---- environment ------------------------------------------------------------ */

API(msvcrt, int, _putenv, (const char *s))
{
    if (!s) {
        errno = EINVAL;
        return -1;
    }
    const char *eq = strchr(s, '=');
    if (!eq || eq == s) {
        errno = EINVAL;
        return -1;
    }
    char *name = strndup(s, (size_t)(eq - s));
    if (!name) {
        errno = ENOMEM;
        return -1;
    }
    BOOL ok = __aw_kernel32_SetEnvironmentVariableA(name, eq[1] ? eq + 1 : NULL);
    free(name);
    if (!ok) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

/* _wgetenv hands out pointers that stay valid: values are cached, one entry per distinct value */
struct wenv_ent {
    char *utf8;
    WCHAR *wide;
    struct wenv_ent *next;
};
static struct wenv_ent *wenv_list;
static pthread_mutex_t wenv_lock = PTHREAD_MUTEX_INITIALIZER;

API(msvcrt, WCHAR *, _wgetenv, (const WCHAR *name))
{
    if (!name)
        return NULL;
    char *n = aw_w2u(name, -1);
    if (!n)
        return NULL;
    char *v = __aw_msvcrt_getenv(n);
    free(n);
    if (!v)
        return NULL;
    pthread_mutex_lock(&wenv_lock);
    struct wenv_ent *e;
    for (e = wenv_list; e; e = e->next)
        if (!strcmp(e->utf8, v))
            break;
    if (!e) {
        e = malloc(sizeof *e);
        if (e) {
            e->utf8 = strdup(v);
            e->wide = aw_u2w(v, -1);
            if (!e->utf8 || !e->wide) {
                free(e->utf8);
                free(e->wide);
                free(e);
                e = NULL;
            } else {
                e->next = wenv_list;
                wenv_list = e;
            }
        }
    }
    pthread_mutex_unlock(&wenv_lock);
    return e ? e->wide : NULL;
}

/* ---- time (64-bit time_t, Windows struct tm) ---------------------------------- */

#define MAX_TIME64 32535215999LL

static __thread struct win_tm gm_buf;
static __thread char ctime_buf[32];

static void tm_to_win(struct win_tm *w, const struct tm *g)
{
    w->tm_sec = g->tm_sec;
    w->tm_min = g->tm_min;
    w->tm_hour = g->tm_hour;
    w->tm_mday = g->tm_mday;
    w->tm_mon = g->tm_mon;
    w->tm_year = g->tm_year;
    w->tm_wday = g->tm_wday;
    w->tm_yday = g->tm_yday;
    w->tm_isdst = g->tm_isdst;
}

API(msvcrt, struct win_tm *, _gmtime64, (const int64_t *t))
{
    if (!t || *t < 0 || *t > MAX_TIME64) {
        errno = EINVAL;
        return NULL;
    }
    time_t tt = (time_t)*t;
    struct tm g;
    if (!gmtime_r(&tt, &g))
        return NULL;
    tm_to_win(&gm_buf, &g);
    return &gm_buf;
}

API(msvcrt, int, _gmtime64_s, (struct win_tm *out, const int64_t *t))
{
    if (!out || !t) {
        return EINVAL;
    }
    struct win_tm *r = __aw_msvcrt__gmtime64(t);
    if (!r)
        return EINVAL;
    *out = *r;
    return 0;
}

API(msvcrt, int, _localtime64_s, (struct win_tm *out, const int64_t *t))
{
    extern struct win_tm *AWCDECL __aw_msvcrt__localtime64(const int64_t *);
    if (!out || !t)
        return EINVAL;
    struct win_tm *r = __aw_msvcrt__localtime64(t);
    if (!r)
        return EINVAL;
    *out = *r;
    return 0;
}

API(msvcrt, char *, _ctime64, (const int64_t *t))
{
    if (!t || *t < 0 || *t > MAX_TIME64) {
        errno = EINVAL;
        return NULL;
    }
    time_t tt = (time_t)*t;
    struct tm g;
    if (!localtime_r(&tt, &g))
        return NULL;
    asctime_r(&g, ctime_buf);
    return ctime_buf;
}

API(msvcrt, int64_t, _mktime64, (struct win_tm *w))
{
    if (!w) {
        errno = EINVAL;
        return -1;
    }
    struct tm g;
    memset(&g, 0, sizeof g);
    g.tm_sec = w->tm_sec;
    g.tm_min = w->tm_min;
    g.tm_hour = w->tm_hour;
    g.tm_mday = w->tm_mday;
    g.tm_mon = w->tm_mon;
    g.tm_year = w->tm_year;
    g.tm_isdst = w->tm_isdst;
    time_t r = mktime(&g);
    if (r == (time_t)-1 || r < 0 || r > MAX_TIME64) {
        errno = EINVAL;
        return -1;
    }
    tm_to_win(w, &g);
    return (int64_t)r;
}

API(msvcrt, double, _difftime64, (int64_t a, int64_t b))
{
    return (double)(a - b);
}

#if !AW_X86 /* x86: the 32-bit difftime, msvcrt_time_abi.c */
API(msvcrt, double, difftime, (int64_t a, int64_t b))
{
    return (double)(a - b);
}
#endif

API(msvcrt, size_t, wcsftime, (WCHAR *buf, size_t max, const WCHAR *fmt, const struct win_tm *tm))
{
    if (!buf || !max || !fmt || !tm)
        return 0;
    char *f = aw_w2u(fmt, -1);
    if (!f)
        return 0;
    char out[2048];
    size_t n = __aw_msvcrt_strftime(out, sizeof out, f, tm);
    free(f);
    if (!n)
        return 0;
    int w = aw_u2w_buf(out, (int)n, NULL, 0);
    if ((size_t)w >= max)
        return 0;
    aw_u2w_buf(out, (int)n, buf, (int)max);
    buf[w] = 0;
    return (size_t)w;
}

/* ---- wide printf --------------------------------------------------------------- */

extern char *aw_format_alloc(const char *f, char *ap, int legacy_exp, size_t *out_len);

/* In the wide printf family %s/%c take wide arguments and %S/%C narrow ones (the opposite of
 * the narrow family, which is what the shared formatter implements): swap them. */
static char *swap_wide_fmt(char *f)
{
    for (char *p = f; *p; p++) {
        if (*p != '%')
            continue;
        p++;
        if (*p == '%')
            continue;
        int modified = 0;
        for (; *p; p++) {
            char c = *p;
            if (c == 'h' || c == 'l' || c == 'w' || c == 'I' || c == 'L' || c == 'z' || c == 'j' || c == 't') {
                modified = 1;
                continue;
            }
            if (c && strchr("-+ #.*0123456789", c))
                continue;
            if (!modified) {
                if (c == 's')
                    *p = 'S';
                else if (c == 'S')
                    *p = 's';
                else if (c == 'c')
                    *p = 'C';
                else if (c == 'C')
                    *p = 'c';
            }
            break;
        }
        if (!*p)
            break;
    }
    return f;
}

API(msvcrt, int, _vsnwprintf, (WCHAR *buf, size_t cap, const WCHAR *fmt, char *ap))
{
    char *f = fmt ? aw_w2u(fmt, -1) : NULL;
    if (!f || (!buf && cap)) {
        free(f);
        errno = EINVAL;
        return -1;
    }
    size_t n;
    char *s = aw_format_alloc(swap_wide_fmt(f), ap, 1, &n);
    free(f);
    if (!s)
        return -1;
    int w = aw_u2w_buf(s, (int)n, NULL, 0);
    int r = w;
    if (cap) {
        WCHAR *tmp = malloc(((size_t)w + 2) * sizeof(WCHAR));
        if (tmp) {
            aw_u2w_buf(s, (int)n, tmp, w + 1);
            if ((size_t)w < cap) {
                memcpy(buf, tmp, (size_t)w * sizeof(WCHAR));
                buf[w] = 0;
            } else {
                memcpy(buf, tmp, cap * sizeof(WCHAR));
                r = (size_t)w == cap ? w : -1;
            }
            free(tmp);
        } else {
            r = -1;
        }
    }
    free(s);
    return r;
}

/* ---- sscanf -------------------------------------------------------------------- */

static void *scan_arg(char **ap)
{
    void *p = *(void **)*ap;
    *ap += sizeof(void *); /* one slot: 8 bytes on x64, 4 on x86 */
    return p;
}

static int scan_digit(int c, int base)
{
    int d;
    if (c >= '0' && c <= '9')
        d = c - '0';
    else if (c >= 'a' && c <= 'f')
        d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
        d = c - 'A' + 10;
    else
        return -1;
    return d < base ? d : -1;
}

static int scan_isspace(int c)
{
    return c == ' ' || (c >= 9 && c <= 13);
}

static int do_sscanf_ex(const char *in, const char *fmt, char *ap, int *eof_out, const char **end_out)
{
    const char *s = in;
    int assigned = 0, converted_any = 0, eof_fail = 0;
    if (!in || !fmt)
        return -1;
    for (const char *f = fmt; *f;) {
        if (scan_isspace((unsigned char)*f)) {
            while (scan_isspace((unsigned char)*s))
                s++;
            f++;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) {
                if (!*s)
                    eof_fail = 1;
                goto done;
            }
            s++;
            f++;
            continue;
        }
        f++;
        if (*f == '%') {
            while (scan_isspace((unsigned char)*s))
                s++;
            if (*s != '%')
                goto done;
            s++;
            f++;
            continue;
        }
        int suppress = 0, width = 0, lmod = 0; /* lmod: 1 h, 2 hh, 3 l, 4 ll/I64/j/z/I, 5 L, 6 w */
        if (*f == '*') {
            suppress = 1;
            f++;
        }
        while (*f >= '0' && *f <= '9')
            width = width * 10 + (*f++ - '0');
        for (;;) {
            if (*f == 'h') {
                lmod = (f[1] == 'h') ? 2 : 1;
                f += lmod;
            } else if (*f == 'l') {
                if (f[1] == 'l') {
                    lmod = 4;
                    f += 2;
                } else {
                    lmod = 3;
                    f++;
                }
            } else if (*f == 'L') {
                lmod = 5;
                f++;
            } else if (*f == 'w') {
                lmod = 6;
                f++;
            } else if (*f == 'j' || *f == 'z' || *f == 't') {
                lmod = 4;
                f++;
            } else if (*f == 'I') {
                if (!strncmp(f, "I64", 3)) {
                    lmod = 4;
                    f += 3;
                } else if (!strncmp(f, "I32", 3)) {
                    lmod = 0;
                    f += 3;
                } else {
                    lmod = 4;
                    f++;
                }
            } else
                break;
        }
        char conv = *f ? *f++ : 0;
        if (!conv)
            goto done;
        if (conv == 'n') {
            if (!suppress) {
                int *p = scan_arg(&ap);
                *p = (int)(s - in);
            }
            continue;
        }
        if (conv != 'c' && conv != '[') {
            while (scan_isspace((unsigned char)*s))
                s++;
        }
        if (!*s) {
            eof_fail = 1;
            goto done;
        }
        int w = width > 0 ? width : 0x7fffffff;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
            int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : conv == 'i' ? 0 : 10;
            const char *st = s;
            int neg = 0, used = 0;
            if (w > 0 && (*s == '-' || *s == '+')) {
                neg = *s == '-';
                s++;
                w--;
            }
            if ((base == 0 || base == 16) && w >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') &&
                scan_digit((unsigned char)s[2], 16) >= 0 && w >= 3) {
                base = 16;
                s += 2;
                w -= 2;
            } else if (base == 0) {
                base = (s[0] == '0') ? 8 : 10;
            }
            uint64_t v = 0;
            while (w > 0 && scan_digit((unsigned char)*s, base) >= 0) {
                v = v * (unsigned)base + (unsigned)scan_digit((unsigned char)*s, base);
                s++;
                w--;
                used++;
            }
            if (!used) {
                s = st;
                goto done;
            }
            if (neg)
                v = 0 - v;
            if (!suppress) {
                void *p = scan_arg(&ap);
                if (conv == 'p')
                    *(uint64_t *)p = v;
                else if (lmod == 1)
                    *(int16_t *)p = (int16_t)v;
                else if (lmod == 2)
                    *(int8_t *)p = (int8_t)v;
                else if (lmod == 4 || lmod == 5)
                    *(int64_t *)p = (int64_t)v;
                else
                    *(int32_t *)p = (int32_t)v;
                assigned++;
            }
            converted_any = 1;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            char tmp[512];
            int n = 0;
            const char *st = s;
            if (w > 0 && (*s == '-' || *s == '+')) {
                tmp[n++] = *s++;
                w--;
            }
            if (!strncasecmp(s, "inf", 3) || !strncasecmp(s, "nan", 3)) {
                int k = 3;
                if (!strncasecmp(s, "infinity", 8))
                    k = 8;
                if (k > w)
                    k = w;
                memcpy(tmp + n, s, (size_t)k);
                n += k;
                s += k;
            } else {
                int digits = 0, dot = 0;
                while (w > 0 && n < 480) {
                    if (isdigit((unsigned char)*s))
                        digits++;
                    else if (*s == '.' && !dot)
                        dot = 1;
                    else
                        break;
                    tmp[n++] = *s++;
                    w--;
                }
                if (!digits) {
                    s = st;
                    goto done;
                }
                if (w > 1 && (*s == 'e' || *s == 'E')) {
                    int e = 1;
                    if (e < w && (s[e] == '-' || s[e] == '+'))
                        e++;
                    if (e < w && isdigit((unsigned char)s[e])) {
                        while (e < w && isdigit((unsigned char)s[e]))
                            e++;
                        if (n + e < 510) {
                            memcpy(tmp + n, s, (size_t)e);
                            n += e;
                            s += e;
                            w -= e;
                        }
                    }
                }
            }
            tmp[n] = 0;
            double d = strtod(tmp, NULL);
            if (!suppress) {
                void *p = scan_arg(&ap);
                if (lmod == 3 || lmod == 5)
                    *(double *)p = d;
                else
                    *(float *)p = (float)d;
                assigned++;
            }
            converted_any = 1;
            break;
        }
        case 's': {
            char *p = NULL;
            if (!suppress)
                p = scan_arg(&ap);
            int n = 0;
            const char *st = s;
            while (w > 0 && *s && !scan_isspace((unsigned char)*s)) {
                s++;
                w--;
                n++;
            }
            if (!n) {
                s = st;
                goto done;
            }
            if (p) {
                if (lmod == 3 || lmod == 6) {
                    int wn = aw_u2w_buf(st, n, (WCHAR *)p, 1 << 20);
                    ((WCHAR *)p)[wn] = 0;
                } else {
                    memcpy(p, st, (size_t)n);
                    p[n] = 0;
                }
                assigned++;
            }
            converted_any = 1;
            break;
        }
        case 'c': {
            int cnt = width > 0 ? width : 1;
            for (int i = 0; i < cnt; i++)
                if (!s[i])
                    goto done;
            if (!suppress) {
                char *p = scan_arg(&ap);
                if (lmod == 3 || lmod == 6) {
                    int wn = aw_u2w_buf(s, cnt, (WCHAR *)p, 1 << 20);
                    (void)wn;
                } else {
                    memcpy(p, s, (size_t)cnt);
                }
                assigned++;
            }
            s += cnt;
            converted_any = 1;
            break;
        }
        case '[': {
            unsigned char set[256];
            int neg = 0;
            memset(set, 0, sizeof set);
            if (*f == '^') {
                neg = 1;
                f++;
            }
            if (*f == ']') {
                set[(unsigned char)']'] = 1;
                f++;
            }
            while (*f && *f != ']') {
                if (f[1] == '-' && f[2] && f[2] != ']') {
                    for (int c = (unsigned char)f[0]; c <= (unsigned char)f[2]; c++)
                        set[c] = 1;
                    f += 3;
                } else {
                    set[(unsigned char)*f++] = 1;
                }
            }
            if (*f == ']')
                f++;
            char *p = NULL;
            if (!suppress)
                p = scan_arg(&ap);
            int n = 0;
            const char *st = s;
            while (w > 0 && *s && (set[(unsigned char)*s] != 0) != neg) {
                s++;
                w--;
                n++;
            }
            if (!n) {
                s = st;
                goto done;
            }
            if (p) {
                memcpy(p, st, (size_t)n);
                p[n] = 0;
                assigned++;
            }
            converted_any = 1;
            break;
        }
        default:
            goto done;
        }
    }
done:
    if (eof_out)
        *eof_out = eof_fail || !*s;
    if (end_out)
        *end_out = s;
    if (eof_fail && !converted_any)
        return -1;
    return assigned;
}

static int do_sscanf(const char *in, const char *fmt, char *ap)
{
    return do_sscanf_ex(in, fmt, ap, NULL, NULL);
}

APIV(msvcrt, int, sscanf, (const char *s, const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = do_sscanf(s, fmt, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

/* scanf: reads stdin line by line; a line is rescanned together with the next one while the
 * format still wants input at the end of the data, and the unused tail is pushed back. */
APIV(msvcrt, int, scanf, (const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    char *buf = NULL, *line = NULL;
    size_t len = 0, cap = 0, lcap = 0;
    int r = -1;
    for (;;) {
        ssize_t n = getline(&line, &lcap, stdin);
        if (n <= 0) { /* end of input: scan what was collected */
            int eof;
            const char *end;
            r = do_sscanf_ex(buf ? buf : "", fmt, (char *)ap, &eof, &end);
            break;
        }
        if (len + (size_t)n + 1 > cap) {
            cap = (len + (size_t)n + 1) * 2;
            buf = realloc(buf, cap);
        }
        memcpy(buf + len, line, (size_t)n);
        len += (size_t)n;
        buf[len] = 0;
        int eof = 0;
        const char *end = buf;
        r = do_sscanf_ex(buf, fmt, (char *)ap, &eof, &end);
        if (eof && !*end) {
            /* the format may want more input: keep reading unless it has nothing left to read */
            if (r >= 0 && !strchr(fmt, '%'))
                break;
            continue;
        }
        for (const char *q = buf + len; q > end;)
            ungetc((unsigned char)*--q, stdin);
        break;
    }
    __builtin_ms_va_end(ap);
    free(buf);
    free(line);
    return r;
}

/* ---- misc console / atexit tables -------------------------------------------- */

#include <termios.h>

API(msvcrt, int, _getch, (void))
{
    int pc = aw_conio_pop(); /* ucrt_io.c: a character given back by _ungetch */
    if (pc >= 0)
        return pc & 0xff;
    struct termios old, raw;
    int tty = isatty(0) && !tcgetattr(0, &old);
    if (tty) {
        raw = old;
        raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &raw);
    }
    unsigned char c;
    ssize_t n;
    do
        n = read(0, &c, 1);
    while (n < 0 && errno == EINTR);
    if (tty)
        tcsetattr(0, TCSANOW, &old);
    return n == 1 ? (int)c : -1;
}

static pthread_mutex_t dllonexit_lock = PTHREAD_MUTEX_INITIALIZER;

/* __dllonexit(func, &begin, &end): appends func to the caller's atexit table */
API(msvcrt, ONEXITPROC, __dllonexit, (ONEXITPROC fn, ONEXITPROC **pbegin, ONEXITPROC **pend))
{
    if (!fn || !pbegin || !pend)
        return NULL;
    pthread_mutex_lock(&dllonexit_lock);
    size_t n = *pbegin ? (size_t)(*pend - *pbegin) : 0;
    ONEXITPROC *nb = realloc(*pbegin, (n + 1) * sizeof *nb);
    if (!nb) {
        pthread_mutex_unlock(&dllonexit_lock);
        return NULL;
    }
    nb[n] = fn;
    *pbegin = nb;
    *pend = nb + n + 1;
    pthread_mutex_unlock(&dllonexit_lock);
    return fn;
}
