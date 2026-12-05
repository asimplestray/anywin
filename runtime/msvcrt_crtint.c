/* anywin runtime - MSVCR110 C runtime internals: the __crt* helpers of the VS2012 CRT (locale
 * compare and map, FLS, locale info, critical sections, symbolic links, the STARTUPINFO show mode,
 * the packaged-app test) and the allocation, secure and file helpers of the same CRT (_malloc_crt,
 * _calloc_crt, _realloc_crt, _dupenv_s, _wcslwr_s, _itoa_s, _aligned_msize, tmpnam, _finitef,
 * _HUGE, _utime64, _chdir). Namespace msvcrt: the same symbols serve msvcrt and the other CRT DLLs.
 *
 * The __crtCompareString / __crtLCMapString wrappers take a locale name first. The runtime has
 * one locale (en-US) and CompareStringEx / LCMapStringEx ignore the name, so it is passed on
 * unchanged. The second argument of the A variants is the wrapper's locale identifier input; it is
 * accepted and not used for the same reason. The A variants convert their ANSI strings with the
 * code page given last (0 is the ANSI code page) and compare or map in UTF-16.
 * Errors follow the neighbouring files: errno and the invalid-parameter handler for the secure
 * functions, GetLastError for the locale functions, errno ENOENT for _chdir. */
#include "aw.h"
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern char *AWCDECL __aw_msvcrt_getenv(const char *name);
extern WCHAR *AWCDECL __aw_msvcrt__wcslwr(WCHAR *s);

extern DWORD WINAPI __aw_kernel32_GetCurrentProcessId(void);
extern DWORD WINAPI __aw_kernel32_GetFileAttributesA(const char *name);
extern BOOL WINAPI __aw_kernel32_SetCurrentDirectoryA(const char *dir);
extern INT WINAPI __aw_kernel32_MultiByteToWideChar(UINT cp, DWORD flags, const char *src, INT srclen, WCHAR *dst,
                                                    INT dstlen);
extern INT WINAPI __aw_kernel32_WideCharToMultiByte(UINT cp, DWORD flags, const WCHAR *src, INT srclen, char *dst,
                                                    INT dstlen, const char *defchar, BOOL *used);
extern int WINAPI __aw_kernel32_CompareStringEx(const WCHAR *locale, DWORD flags, const WCHAR *s1, int n1,
                                                const WCHAR *s2, int n2, void *ver, void *res, LPARAM lparam);
extern int WINAPI __aw_kernel32_LCMapStringEx(const WCHAR *locale, DWORD flags, const WCHAR *src, int srclen,
                                              WCHAR *dst, int dstlen, void *ver, void *res, LPARAM lparam);
extern int WINAPI __aw_kernel32_GetLocaleInfoEx(const WCHAR *locale, DWORD type, WCHAR *buf, int cch);
extern BOOL WINAPI __aw_kernel32_InitializeCriticalSectionEx(void *cs, DWORD spin, DWORD flags);
extern BYTE WINAPI __aw_kernel32_CreateSymbolicLinkW(const WCHAR *link, const WCHAR *target, DWORD flags);
extern DWORD WINAPI __aw_kernel32_FlsAlloc(void (WINAPI *cb)(void *));
extern BOOL WINAPI __aw_kernel32_FlsFree(DWORD index);
extern void *WINAPI __aw_kernel32_FlsGetValue(DWORD index);
extern BOOL WINAPI __aw_kernel32_FlsSetValue(DWORD index, void *value);

#define CRT_STARTF_USESHOWWINDOW 0x1
#define CRT_SW_SHOWDEFAULT 10
#define CRT_L_TMPNAM 260
#define CRT_TMP_MAX 0x7fff
#define CRT_ERROR_INSUFFICIENT_BUFFER 122
#define CRT_ERROR_NO_UNICODE_TRANSLATION 1113
#define CRT_INVALID_FILE_ATTRIBUTES 0xffffffffu

/* STARTUPINFOA / W: the x64 layout has 8-byte pointers after the 4-byte cb (104 bytes), the x86 one
 * packs them after it (68 bytes). */
typedef struct {
    DWORD cb;
    AW_PAD64(pad_)
    void *lpReserved, *lpDesktop, *lpTitle;
    DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    WORD wShowWindow, cbReserved2;
    void *lpReserved2, *hStdInput, *hStdOutput, *hStdError;
} crt_startupinfo;
_Static_assert(sizeof(crt_startupinfo) == (AW_X86 ? 68 : 104), "STARTUPINFO size");
extern void WINAPI __aw_kernel32_GetStartupInfoA(crt_startupinfo *si);

/* struct __utimbuf64 { __time64_t actime, modtime; } */
struct crt_utimbuf64 {
    int64_t actime, modtime;
};

/* ---- allocation ------------------------------------------------------------------------------- */

/* The same heap as malloc, free and realloc (memory is released with free). */
API(msvcrt, void *, _malloc_crt, (size_t size))
{
    return malloc(size);
}

API(msvcrt, void *, _calloc_crt, (size_t count, size_t size))
{
    if (count && size > SIZE_MAX / count) {
        errno = ENOMEM;
        return NULL;
    }
    return calloc(count, size);
}

API(msvcrt, void *, _realloc_crt, (void *p, size_t size))
{
    return realloc(p, size);
}

/* _aligned_msize: the usable size of a block from _aligned_malloc (a posix_memalign block, so
 * malloc_usable_size gives its size, as _msize does). The aligned address is p + offset. */
API(msvcrt, size_t, _aligned_msize, (void *p, size_t align, size_t offset))
{
    if (!p || align == 0 || (align & (align - 1))) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return (size_t)-1;
    }
    if (align < sizeof(void *))
        align = sizeof(void *);
    if (((uintptr_t)p + offset) & (align - 1)) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return (size_t)-1;
    }
    return malloc_usable_size(p);
}

/* ---- environment and strings ------------------------------------------------------------------ */

/* _dupenv_s(&buf, &len, name): a malloc'd copy of the variable, len = its length with the
 * terminator. A variable that is not set gives buf = NULL and len = 0 with a success result. */
API(msvcrt, int, _dupenv_s, (char **buf, size_t *len, const char *name))
{
    if (len)
        *len = 0;
    if (!buf || !name) {
        if (buf)
            *buf = NULL;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    *buf = NULL;
    const char *v = __aw_msvcrt_getenv(name);
    if (!v)
        return 0;
    size_t n = strlen(v) + 1;
    char *copy = malloc(n);
    if (!copy) {
        errno = ENOMEM;
        return ENOMEM;
    }
    memcpy(copy, v, n);
    *buf = copy;
    if (len)
        *len = n;
    return 0;
}

/* _wcslwr_s(str, size): size counts characters, the terminator included. An unterminated string
 * is emptied and rejected. */
API(msvcrt, int, _wcslwr_s, (WCHAR *str, size_t size))
{
    if (!str || size == 0) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    size_t i = 0;
    while (i < size && str[i])
        i++;
    if (i == size) {
        str[0] = 0;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    __aw_msvcrt__wcslwr(str);
    return 0;
}

/* _itoa_s(value, buf, size, radix): the sign is written only for radix 10 (other radices show the
 * 32-bit pattern). buf is emptied on error. */
API(msvcrt, int, _itoa_s, (int value, char *buf, size_t size, int radix))
{
    if (!buf || size == 0) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    if (radix < 2 || radix > 36) {
        buf[0] = 0;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    int neg = radix == 10 && value < 0;
    uint32_t u = neg ? 0u - (uint32_t)value : (uint32_t)value;
    char tmp[34];
    size_t n = 0;
    do {
        unsigned d = u % (unsigned)radix;
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        u /= (unsigned)radix;
    } while (u);
    if (neg)
        tmp[n++] = '-';
    if (n >= size) {
        buf[0] = 0;
        errno = ERANGE;
        aw_invalid_parameter_soft();
        return ERANGE;
    }
    for (size_t i = 0; i < n; i++)
        buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
    return 0;
}

/* ---- tmpnam ----------------------------------------------------------------------------------- */

/* Names are "\s<process id in base 32>.<n>", n from 1 to TMP_MAX, the first one that names no
 * existing file. The process id is written in base 32 (digits 0-9, a-v). */
static char tmpnam_static[CRT_L_TMPNAM];
static uint32_t tmpnam_seq;

API(msvcrt, char *, tmpnam, (char *s))
{
    static const char digits[] = "0123456789abcdefghijklmnopqrstuv";
    char *out = s ? s : tmpnam_static;
    DWORD pid = __aw_kernel32_GetCurrentProcessId();
    char pidstr[8];
    size_t np = 0;
    char rev[8];
    do {
        rev[np++] = digits[pid & 31];
        pid >>= 5;
    } while (pid && np < sizeof rev);
    for (size_t i = 0; i < np; i++)
        pidstr[i] = rev[np - 1 - i];
    pidstr[np] = 0;
    for (unsigned i = 0; i < CRT_TMP_MAX; i++) {
        uint32_t n = __atomic_add_fetch(&tmpnam_seq, 1, __ATOMIC_RELAXED) % CRT_TMP_MAX + 1;
        snprintf(out, CRT_L_TMPNAM, "\\s%s.%u", pidstr, (unsigned)n);
        if (__aw_kernel32_GetFileAttributesA(out) == CRT_INVALID_FILE_ATTRIBUTES)
            return out;
    }
    if (s)
        s[0] = 0;
    return NULL;
}

/* ---- math and data ---------------------------------------------------------------------------- */

API(msvcrt, int, _finitef, (float x))
{
    return isfinite(x) != 0;
}

APIDATA(msvcrt, double, _HUGE) = HUGE_VAL;

/* ---- files and directories -------------------------------------------------------------------- */

/* _utime64(path, times): t NULL sets the current time. Times go through the host's utimensat. */
API(msvcrt, int, _utime64, (const char *path, struct crt_utimbuf64 *t))
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    char *u = aw_unix_path(path);
    if (!u) {
        errno = ENOENT;
        return -1;
    }
    struct timespec ts[2];
    if (t) {
        ts[0].tv_sec = (time_t)t->actime;
        ts[0].tv_nsec = 0;
        ts[1].tv_sec = (time_t)t->modtime;
        ts[1].tv_nsec = 0;
    } else {
        ts[0].tv_sec = ts[1].tv_sec = 0;
        ts[0].tv_nsec = ts[1].tv_nsec = UTIME_NOW;
    }
    int r = utimensat(AT_FDCWD, u, ts, 0);
    int e = errno;
    free(u);
    if (r) {
        errno = e;
        return -1;
    }
    return 0;
}

/* _chdir: one chdir, through kernel32 so the runtime's current directory stays in step (as
 * _wchdir). A missing or non-directory path is ENOENT. */
API(msvcrt, int, _chdir, (const char *dir))
{
    if (!dir) {
        errno = EINVAL;
        return -1;
    }
    char *u = aw_unix_path(dir);
    struct stat st;
    int ok = u && stat(u, &st) == 0 && S_ISDIR(st.st_mode);
    free(u);
    if (!ok || !__aw_kernel32_SetCurrentDirectoryA(dir)) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

/* ---- __crt* helpers --------------------------------------------------------------------------- */

/* The window show state of the process: STARTUPINFO.wShowWindow when the flag says it is set,
 * SW_SHOWDEFAULT otherwise. */
API(msvcrt, int, __crtGetShowWindowMode, (void))
{
    crt_startupinfo si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    __aw_kernel32_GetStartupInfoA(&si);
    return (si.dwFlags & CRT_STARTF_USESHOWWINDOW) ? si.wShowWindow : CRT_SW_SHOWDEFAULT;
}

/* No process runs as a packaged (Store) application under anywin. */
API(msvcrt, BOOL, __crtIsPackagedApp, (void))
{
    return FALSE;
}

/* Wide comparison and mapping: the locale name, flags and strings go to the kernel32 functions. */
API(msvcrt, int, __crtCompareStringW,
    (const WCHAR *locale, DWORD flags, const WCHAR *s1, int n1, const WCHAR *s2, int n2))
{
    return __aw_kernel32_CompareStringEx(locale, flags, s1, n1, s2, n2, NULL, NULL, 0);
}

API(msvcrt, int, __crtLCMapStringW,
    (const WCHAR *locale, DWORD flags, const WCHAR *src, int srclen, WCHAR *dst, int dstlen))
{
    return __aw_kernel32_LCMapStringEx(locale, flags, src, srclen, dst, dstlen, NULL, NULL, 0);
}

/* UTF-16 copy of an ANSI string of n bytes (-1: up to its terminator, which is included). *wn is
 * the count to pass on: -1 for a terminated string, else the number of UTF-16 units. The buffer
 * always has a terminator. NULL on a conversion or allocation failure. */
static WCHAR *ansi_to_wide(const char *s, int n, UINT cp, int *wn)
{
    int need = 0;
    if (n != 0) {
        need = __aw_kernel32_MultiByteToWideChar(cp, 0, s, n, NULL, 0);
        if (need <= 0)
            return NULL;
    }
    WCHAR *w = malloc(((size_t)need + 1) * sizeof *w);
    if (!w) {
        errno = ENOMEM;
        return NULL;
    }
    if (need && __aw_kernel32_MultiByteToWideChar(cp, 0, s, n, w, need) <= 0) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    *wn = need;
    return w;
}

/* __crtCompareStringA(locale, locale id, flags, s1, n1, s2, n2, code page): CSTR_* or 0. */
API(msvcrt, int, __crtCompareStringA,
    (const WCHAR *locale, ULONG_PTR locale_id, DWORD flags, const char *s1, int n1, const char *s2, int n2,
     int code_page))
{
    (void)locale_id;
    if (!s1 || !s2 || n1 < -1 || n2 < -1) {
        errno = EINVAL;
        return 0;
    }
    int w1 = 0, w2 = 0, r = 0;
    WCHAR *a = ansi_to_wide(s1, n1, (UINT)code_page, &w1);
    WCHAR *b = a ? ansi_to_wide(s2, n2, (UINT)code_page, &w2) : NULL;
    if (a && b)
        r = __aw_kernel32_CompareStringEx(locale, flags, a, n1 == -1 ? -1 : w1, b, n2 == -1 ? -1 : w2, NULL,
                                          NULL, 0);
    free(a);
    free(b);
    return r;
}

/* __crtLCMapStringA(locale, locale id, flags, src, srclen, dst, dstlen, code page, bError): maps
 * in UTF-16 and converts back. dstlen 0 asks for the size in bytes. bError makes a character the
 * code page cannot hold a failure (otherwise the default character is used). */
API(msvcrt, int, __crtLCMapStringA,
    (const WCHAR *locale, ULONG_PTR locale_id, DWORD flags, const char *src, int srclen, char *dst, int dstlen,
     int code_page, BOOL error))
{
    (void)locale_id;
    if (!src || srclen == 0 || srclen < -1 || dstlen < 0 || (dst && !dstlen)) {
        errno = EINVAL;
        aw_set_last_error(87); /* ERROR_INVALID_PARAMETER */
        return 0;
    }
    int wn = 0;
    WCHAR *ws = ansi_to_wide(src, srclen, (UINT)code_page, &wn);
    if (!ws)
        return 0;
    int pass = srclen == -1 ? -1 : wn;
    int need = __aw_kernel32_LCMapStringEx(locale, flags, ws, pass, NULL, 0, NULL, NULL, 0);
    WCHAR *wd = need > 0 ? malloc((size_t)need * sizeof *wd) : NULL;
    int got = wd ? __aw_kernel32_LCMapStringEx(locale, flags, ws, pass, wd, need, NULL, NULL, 0) : 0;
    free(ws);
    if (got <= 0) {
        free(wd);
        return 0;
    }
    BOOL used = FALSE;
    int bytes = __aw_kernel32_WideCharToMultiByte((UINT)code_page, 0, wd, got, NULL, 0, NULL, &used);
    if (bytes <= 0 || (error && used)) {
        free(wd);
        if (bytes > 0)
            aw_set_last_error(CRT_ERROR_NO_UNICODE_TRANSLATION);
        return 0;
    }
    if (!dstlen) {
        free(wd);
        return bytes;
    }
    int r = __aw_kernel32_WideCharToMultiByte((UINT)code_page, 0, wd, got, dst, dstlen, NULL, &used);
    free(wd);
    if (r <= 0) {
        aw_set_last_error(CRT_ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    if (error && used) {
        aw_set_last_error(CRT_ERROR_NO_UNICODE_TRANSLATION);
        return 0;
    }
    return r;
}

API(msvcrt, int, __crtGetLocaleInfoEx, (const WCHAR *locale, DWORD type, WCHAR *buf, int cch))
{
    return __aw_kernel32_GetLocaleInfoEx(locale, type, buf, cch);
}

API(msvcrt, BOOL, __crtInitializeCriticalSectionEx, (void *cs, DWORD spin, DWORD flags))
{
    return __aw_kernel32_InitializeCriticalSectionEx(cs, spin, flags);
}

API(msvcrt, BYTE, __crtCreateSymbolicLinkW, (const WCHAR *link, const WCHAR *target, DWORD flags))
{
    return __aw_kernel32_CreateSymbolicLinkW(link, target, flags);
}

/* Fiber-local storage: the kernel32 slots. */
API(msvcrt, DWORD, __crtFlsAlloc, (void (WINAPI *cb)(void *)))
{
    return __aw_kernel32_FlsAlloc(cb);
}

API(msvcrt, BOOL, __crtFlsFree, (DWORD index))
{
    return __aw_kernel32_FlsFree(index);
}

API(msvcrt, void *, __crtFlsGetValue, (DWORD index))
{
    return __aw_kernel32_FlsGetValue(index);
}

API(msvcrt, BOOL, __crtFlsSetValue, (DWORD index, void *value))
{
    return __aw_kernel32_FlsSetValue(index, value);
}
