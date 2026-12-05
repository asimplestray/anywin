/* UCRT stdio entry points that are not in msvcrt.c / printf.c / msvcrt2.c: the wide printf family,
 * the secure variants, console printf, fwprintf/_snwprintf (msvcrt.dll flavour), perror, the
 * _fsopen/_wfsopen/_wfreopen stream openers and the stream-lock / buffer-pointer helpers.
 *
 * Wide formatting reuses the narrow engine of printf.c: the UTF-16 format is converted to UTF-8, the
 * engine renders UTF-8, and the result is converted back to UTF-16. Width and precision therefore
 * count UTF-8 bytes for non-ASCII text. Options bits (corecrt_stdio_config.h): 1 legacy vsprintf
 * null termination, 2 standard snprintf behaviour, 4 legacy wide specifiers (in the wide functions
 * %s / %c take wide arguments and %S / %C narrow ones), 8 and 0x10 msvcrt compatibility / three
 * digit exponents. The FILE layout is the one of msvcrt.c: the glibc FILE* is in _tmpfname. */
#include "aw.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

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

extern char *aw_format_alloc(const char *f, char *ap, int legacy, size_t *out_len);
extern aw_file *AWCDECL __aw_msvcrt_fopen(const char *path, const char *mode);
extern aw_file *AWCDECL __aw_msvcrt__wfopen(const WCHAR *path, const WCHAR *mode);
extern char *AWCDECL __aw_msvcrt_strerror(int err);
extern int AWCDECL __aw_msvcrt__vsnwprintf(WCHAR *buf, size_t cap, const WCHAR *fmt, char *ap);
extern int __aw_msvcrt__fmode;
extern void *AWCDECL __aw_msvcrt__fdopen(int fd, const char *mode);
extern aw_file *AWCDECL __aw_msvcrt___acrt_iob_func(unsigned idx);

#define AW_IOREAD 0x1
#define AW_IOWRT 0x2
#define AW_IORW 0x80
#define STANDARD_SNPRINTF 2
#define LEGACY_NULL_TERM 1
#define LEGACY_WIDE 4
#define TRUNCATE_ ((size_t)-1)
#define STRUNCATE_ 80

static FILE *gfile(aw_file *f)
{
    return f ? (FILE *)f->_tmpfname : NULL;
}

/* In a wide format with legacy specifiers a plain %s / %c is a wide argument and %S / %C a narrow one;
 * the narrow engine has them the other way round, so the unmodified ones are swapped. */
static void swap_wide_spec(char *f)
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
            if (strchr("-+ #.*0123456789", c))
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
}

/* Renders a wide format into malloc'd UTF-8 (length in *n); NULL on failure. */
static char *wformat(const WCHAR *fmt, char *ap, uint64_t options, size_t *n)
{
    char *f = aw_w2u(fmt, -1);
    if (!f)
        return NULL;
    if (options & LEGACY_WIDE)
        swap_wide_spec(f);
    char *s = aw_format_alloc(f, ap, (options & 0x18) != 0, n);
    free(f);
    return s;
}

/* UTF-8 -> UTF-16 into a malloc'd block; *wn = number of units (without the nul). */
static WCHAR *to_wide(const char *s, size_t n, int *wn)
{
    int w = aw_u2w_buf(s, (int)n, NULL, 0);
    WCHAR *t = malloc(((size_t)w + 2) * sizeof(WCHAR));
    if (!t)
        return NULL;
    aw_u2w_buf(s, (int)n, t, w + 1);
    t[w] = 0;
    *wn = w;
    return t;
}

/* ---- sprintf family -------------------------------------------------------- */

/* __stdio_common_vswprintf(options, buffer, buffer_count, format, locale, arglist).
 * Standard snprintf behaviour (option 2): always terminated, returns the full length. Option 1
 * (_vsnwprintf): -1 and a full, unterminated buffer when the text does not fit, no terminator when
 * it fills the buffer exactly. Neither (swprintf): truncated and terminated, -1. A NULL buffer
 * with count 0 only measures. */
API(msvcrt, int, __stdio_common_vswprintf, (uint64_t options, WCHAR *buf, size_t count, const WCHAR *fmt,
                                            void *locale, char *ap))
{
    (void)locale;
    if (!fmt || (count && !buf)) {
        errno = EINVAL;
        return -1;
    }
    size_t un;
    char *s = wformat(fmt, ap, options, &un);
    if (!s)
        return -1;
    int w;
    WCHAR *t = to_wide(s, un, &w);
    free(s);
    if (!t)
        return -1;
    int r = w;
    if (count == TRUNCATE_ && !(options & STANDARD_SNPRINTF)) {
        memcpy(buf, t, ((size_t)w + 1) * sizeof(WCHAR)); /* no capacity known: swprintf without a count */
    } else if (!count) {
        /* measuring only: r = w */
    } else if (options & STANDARD_SNPRINTF) {
        size_t k = (size_t)w < count - 1 ? (size_t)w : count - 1;
        memcpy(buf, t, k * sizeof(WCHAR));
        buf[k] = 0;
    } else if ((size_t)w < count) {
        memcpy(buf, t, ((size_t)w + 1) * sizeof(WCHAR));
    } else if (options & LEGACY_NULL_TERM) { /* _vsnwprintf: no terminator when the text fills the buffer */
        memcpy(buf, t, count * sizeof(WCHAR));
        if ((size_t)w != count)
            r = -1;
    } else { /* swprintf (count includes the nul): truncated, terminated, -1 */
        memcpy(buf, t, (count - 1) * sizeof(WCHAR));
        buf[count - 1] = 0;
        r = -1;
    }
    free(t);
    return r;
}

/* __stdio_common_vswprintf_s: the result and its terminator must fit, otherwise buffer[0] = 0, ERANGE. */
API(msvcrt, int, __stdio_common_vswprintf_s, (uint64_t options, WCHAR *buf, size_t count, const WCHAR *fmt,
                                              void *locale, char *ap))
{
    (void)locale;
    if (!fmt || !buf || !count) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return -1;
    }
    size_t un;
    char *s = wformat(fmt, ap, options, &un);
    if (!s)
        return -1;
    int w, r;
    WCHAR *t = to_wide(s, un, &w);
    free(s);
    if (!t)
        return -1;
    if ((size_t)w >= count) {
        buf[0] = 0;
        errno = ERANGE;
        aw_invalid_parameter_soft();
        r = -1;
    } else {
        memcpy(buf, t, ((size_t)w + 1) * sizeof(WCHAR));
        r = w;
    }
    free(t);
    return r;
}

/* __stdio_common_vsnwprintf_s(options, buffer, size, max_count, format, locale, arglist).
 * max_count == _TRUNCATE: the text is cut to fit and terminated, -1 and errno STRUNCATE. Otherwise at
 * most max_count units are written (cut, -1 when max_count is smaller than the text); when that does
 * not fit in size either, buffer[0] = 0, ERANGE, the invalid-parameter handler and -1. */
API(msvcrt, int, __stdio_common_vsnwprintf_s, (uint64_t options, WCHAR *buf, size_t size, size_t max_count,
                                               const WCHAR *fmt, void *locale, char *ap))
{
    (void)locale;
    if (!fmt || !buf || !size) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return -1;
    }
    size_t un;
    char *s = wformat(fmt, ap, options, &un);
    if (!s)
        return -1;
    int w, r = -1;
    WCHAR *t = to_wide(s, un, &w);
    free(s);
    if (!t)
        return -1;
    size_t lim = max_count == TRUNCATE_ ? size - 1 : max_count;
    size_t k = (size_t)w < lim ? (size_t)w : lim;
    if (max_count != TRUNCATE_ && k >= size) {
        buf[0] = 0;
        errno = ERANGE;
        aw_invalid_parameter_soft();
    } else {
        memcpy(buf, t, k * sizeof(WCHAR));
        buf[k] = 0;
        if ((size_t)w <= lim || (options & STANDARD_SNPRINTF))
            r = w;
        else if (max_count == TRUNCATE_)
            errno = STRUNCATE_;
    }
    free(t);
    return r;
}

/* __stdio_common_vsprintf_s(options, buffer, size, format, locale, arglist) */
static int has_count_spec(const char *f);

API(msvcrt, int, __stdio_common_vsprintf_s, (uint64_t options, char *buf, size_t size, const char *fmt,
                                             void *locale, char *ap))
{
    (void)locale;
    if (!fmt || !buf || !size || has_count_spec(fmt)) {
        if (buf && size)
            buf[0] = 0;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return -1;
    }
    size_t n;
    char *s = aw_format_alloc(fmt, ap, (options & 0x18) != 0, &n);
    if (!s)
        return -1;
    int r;
    if (n >= size) {
        buf[0] = 0;
        errno = ERANGE;
        aw_invalid_parameter_soft();
        r = -1;
    } else {
        memcpy(buf, s, n + 1);
        r = (int)n;
    }
    free(s);
    return r;
}

/* msvcr110 vswprintf_s(buffer, count, format, arglist): the secure swprintf with msvcrt's legacy wide
 * specifiers (%s wide, %S narrow) and exponents; overflow and bad arguments as in
 * __stdio_common_vswprintf_s. */
API(msvcrt, int, vswprintf_s, (WCHAR *buf, size_t count, const WCHAR *fmt, char *ap))
{
    return __aw_msvcrt___stdio_common_vswprintf_s(LEGACY_WIDE | 8, buf, count, fmt, NULL, ap);
}

/* Renders a wide format with the given options into a malloc'd UTF-16 block (*wn = units, without
 * the nul). NULL on failure. */
static WCHAR *render_wide(const WCHAR *fmt, char *ap, uint64_t options, int *wn)
{
    size_t un;
    char *s = wformat(fmt, ap, options, &un);
    if (!s)
        return NULL;
    WCHAR *t = to_wide(s, un, wn);
    free(s);
    return t;
}

/* msvcr110 _vswprintf_c_l(buffer, count, format, locale, arglist): count includes the terminator.
 * count 0 only measures (the buffer may then be NULL). Otherwise at most count - 1 units are written
 * and the result is always terminated; a result that does not fit returns -1 with ERANGE (the
 * invalid-parameter handler is not called for that, only for NULL arguments). */
API(msvcrt, int, _vswprintf_c_l, (WCHAR *buf, size_t count, const WCHAR *fmt, void *locale, char *ap))
{
    (void)locale;
    if (!fmt || (!buf && count)) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return -1;
    }
    int w;
    WCHAR *t = render_wide(fmt, ap, LEGACY_WIDE | 8, &w);
    if (!t)
        return -1;
    int r = w;
    if (count) {
        size_t k = (size_t)w < count - 1 ? (size_t)w : count - 1;
        memcpy(buf, t, k * sizeof(WCHAR));
        buf[k] = 0;
        if ((size_t)w >= count) {
            errno = ERANGE;
            r = -1;
        }
    }
    free(t);
    return r;
}

/* ---- wide stream output --------------------------------------------------- */

/* The stream is a byte stream (UTF-8 text): the rendered text is written as it is. Returns the
 * number of wide characters, as fwprintf does. */
static int vfw(aw_file *f, const WCHAR *fmt, char *ap, uint64_t options)
{
    FILE *g = gfile(f);
    if (!g || !fmt) {
        errno = EINVAL;
        return -1;
    }
    size_t n;
    char *s = wformat(fmt, ap, options, &n);
    if (!s)
        return -1;
    int r = -1;
    if (fwrite(s, 1, n, g) == n)
        r = aw_u2w_buf(s, (int)n, NULL, 0);
    free(s);
    return r;
}

API(msvcrt, int, __stdio_common_vfwprintf, (uint64_t options, aw_file *f, const WCHAR *fmt, void *locale, char *ap))
{
    (void)locale;
    return vfw(f, fmt, ap, options);
}

/* msvcrt.dll flavour: legacy wide specifiers and exponents */
APIV(msvcrt, int, fwprintf, (aw_file *f, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = vfw(f, fmt, (char *)ap, LEGACY_WIDE | 8);
    __builtin_ms_va_end(ap);
    return r;
}

API(msvcrt, int, vfwprintf, (aw_file *f, const WCHAR *fmt, char *ap))
{
    return vfw(f, fmt, ap, LEGACY_WIDE | 8);
}

APIV(msvcrt, int, _snwprintf, (WCHAR *buf, size_t cap, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt__vsnwprintf(buf, cap, fmt, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

/* ---- secure printf variants ---------------------------------------------------- */

/* The secure variants reject %n (the CRT's default is that %n is not allowed). */
static int has_count_spec(const char *f)
{
    for (; *f; f++) {
        if (*f != '%')
            continue;
        f++;
        if (*f == '%')
            continue;
        while (*f && *f != 'n' && strchr("-+ #0123456789.*hlLqjzItw", *f))
            f++;
        if (*f == 'n')
            return 1;
        if (!*f)
            break;
    }
    return 0;
}

/* __stdio_common_vfprintf_s(options, stream, format, locale, arglist): a NULL stream or format, or
 * %n, goes through the invalid-parameter handler and fails with EINVAL. */
API(msvcrt, int, __stdio_common_vfprintf_s, (uint64_t options, aw_file *f, const char *fmt, void *locale,
                                             char *ap))
{
    (void)locale;
    FILE *g = gfile(f);
    if (!g || !fmt || has_count_spec(fmt)) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return -1;
    }
    size_t n;
    char *s = aw_format_alloc(fmt, ap, (options & 0x18) != 0, &n);
    if (!s)
        return -1;
    int r = fwrite(s, 1, n, g) == n ? (int)n : -1;
    free(s);
    return r;
}

/* msvcrt.dll flavour of the secure sprintf family: legacy exponents, legacy wide specifiers */
API(msvcrt, int, vsprintf_s, (char *buf, size_t size, const char *fmt, char *ap))
{
    return __aw_msvcrt___stdio_common_vsprintf_s(8, buf, size, fmt, NULL, ap);
}

APIV(msvcrt, int, sprintf_s, (char *buf, size_t size, const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vsprintf_s(8, buf, size, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

APIV(msvcrt, int, swprintf_s, (WCHAR *buf, size_t size, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vswprintf_s(LEGACY_WIDE | 8, buf, size, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

APIV(msvcrt, int, _snwprintf_s, (WCHAR *buf, size_t size, size_t count, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vsnwprintf_s(LEGACY_WIDE | 8, buf, size, count, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

/* ---- tmpfile --------------------------------------------------------------------- */

/* A temporary "w+b" stream. The file is unlinked at once, so it disappears when the stream is
 * closed (or the process ends) whatever way that happens. */
API(msvcrt, aw_file *, tmpfile, (void))
{
    const char *dir = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/anywin-tmp-XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0)
        return NULL;
    unlink(path);
    aw_file *f = (aw_file *)__aw_msvcrt__fdopen(fd, "w+b");
    if (!f)
        close(fd);
    return f;
}

/* ---- console printf (conio) ---------------------------------------------- */

static int console_out(const char *s, size_t n)
{
    fflush(stdout);
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(1, s + done, n - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)w;
    }
    return 0;
}

API(msvcrt, int, __conio_common_vcprintf, (uint64_t options, const char *fmt, void *locale, char *ap))
{
    (void)locale;
    if (!fmt) {
        errno = EINVAL;
        return -1;
    }
    size_t n;
    char *s = aw_format_alloc(fmt, ap, (options & 0x18) != 0, &n);
    if (!s)
        return -1;
    int r = console_out(s, n) ? -1 : (int)n;
    free(s);
    return r;
}

API(msvcrt, int, __conio_common_vcwprintf, (uint64_t options, const WCHAR *fmt, void *locale, char *ap))
{
    (void)locale;
    if (!fmt) {
        errno = EINVAL;
        return -1;
    }
    size_t n;
    char *s = wformat(fmt, ap, options, &n);
    if (!s)
        return -1;
    int r = console_out(s, n) ? -1 : aw_u2w_buf(s, (int)n, NULL, 0);
    free(s);
    return r;
}

/* ---- perror ---------------------------------------------------------------- */

API(msvcrt, void, perror, (const char *msg))
{
    int e = errno;
    const char *m = __aw_msvcrt_strerror(e);
    fflush(stdout);
    if (msg && *msg)
        fprintf(stderr, "%s: %s\n", msg, m);
    else
        fprintf(stderr, "%s\n", m);
}

/* ---- opening streams ------------------------------------------------------- */

API(msvcrt, aw_file *, _fsopen, (const char *path, const char *mode, int shflag))
{
    (void)shflag;
    return __aw_msvcrt_fopen(path, mode);
}

API(msvcrt, aw_file *, _wfsopen, (const WCHAR *path, const WCHAR *mode, int shflag))
{
    (void)shflag;
    return __aw_msvcrt__wfopen(path, mode);
}

/* fopen_s: the secure form. EINVAL for a null output pointer / name / mode; otherwise the errno of
 * the failed open, and *pf is left null. */
API(msvcrt, int, fopen_s, (aw_file * *pf, const char *path, const char *mode))
{
    if (!pf) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    *pf = NULL;
    if (!path || !mode) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    aw_file *f = __aw_msvcrt_fopen(path, mode);
    if (!f)
        return errno ? errno : EINVAL;
    *pf = f;
    return 0;
}

static aw_file *reopen(const char *winpath, const char *mode, aw_file *f)
{
    FILE *g = gfile(f);
    if (!g || !winpath || !mode) {
        errno = EINVAL;
        return NULL;
    }
    char base = mode[0];
    if (base != 'r' && base != 'w' && base != 'a') {
        errno = EINVAL;
        return NULL;
    }
    int plus = strchr(mode, '+') != NULL;
    char gm[3] = {base, plus ? '+' : 0, 0};
    char *u = aw_unix_path(winpath);
    if (!u)
        return NULL;
    FILE *ng = freopen(u, gm, g);
    free(u);
    if (!ng) { /* the old stream is closed by freopen */
        f->_tmpfname = NULL;
        f->_flag = 0;
        return NULL;
    }
    f->_tmpfname = (char *)ng;
    f->_file = fileno(ng);
    f->_flag = plus ? AW_IORW : (base == 'r' ? AW_IOREAD : AW_IOWRT);
    f->_cnt = 0;
    return f;
}

API(msvcrt, aw_file *, freopen, (const char *path, const char *mode, aw_file *f))
{
    return reopen(path, mode, f);
}

API(msvcrt, aw_file *, _wfreopen, (const WCHAR *path, const WCHAR *mode, aw_file *f))
{
    char *p = path ? aw_w2u(path, -1) : NULL, *m = mode ? aw_w2u(mode, -1) : NULL;
    aw_file *r = reopen(p, m, f);
    free(p);
    free(m);
    return r;
}

API(msvcrt, int, _get_stream_buffer_pointers, (aw_file *f, char ***base, char ***ptr, int **count))
{
    if (!f) {
        errno = EINVAL;
        return EINVAL;
    }
    if (base)
        *base = &f->_base;
    if (ptr)
        *ptr = &f->_ptr;
    if (count)
        *count = &f->_cnt;
    return 0;
}

API(msvcrt, void, _lock_file, (aw_file *f))
{
    FILE *g = gfile(f);
    if (g)
        flockfile(g);
}

API(msvcrt, void, _unlock_file, (aw_file *f))
{
    FILE *g = gfile(f);
    if (g)
        funlockfile(g);
}

API(msvcrt, int, _set_fmode, (int mode))
{
    if (mode != 0x4000 && mode != 0x8000 && mode != 0x10000 && mode != 0x20000 && mode != 0x40000) {
        errno = EINVAL;
        return EINVAL;
    }
    __aw_msvcrt__fmode = mode;
    return 0;
}

API(msvcrt, int, _get_fmode, (int *mode))
{
    if (!mode) {
        errno = EINVAL;
        return EINVAL;
    }
    *mode = __aw_msvcrt__fmode;
    return 0;
}

/* _wfopen_s: fopen_s with a wide name and mode */
API(msvcrt, int, _wfopen_s, (aw_file * *pf, const WCHAR *path, const WCHAR *mode))
{
    if (!pf || !path || !mode) {
        if (pf)
            *pf = NULL;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    *pf = NULL;
    char *p = aw_w2u(path, -1), *m = aw_w2u(mode, -1);
    aw_file *f = p && m ? __aw_msvcrt_fopen(p, m) : NULL;
    int e = f ? 0 : errno ? errno : EINVAL;
    free(p);
    free(m);
    *pf = f;
    return e;
}
