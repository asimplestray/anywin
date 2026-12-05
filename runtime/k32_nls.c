/* kernel32: locale-name (NLS "Ex") entry points over the LCID versions in k32_locale.c.
 * The runtime has one locale, en-US; every locale name maps to it. */
#include "aw.h"
#include "k32.h"

#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_SUPPORTED 50
#define LCID_EN_US 0x0409
#define NORM_IGNORECASE 1u
#define LCMAP_LOWERCASE 0x100u
#define LCMAP_UPPERCASE 0x200u
#define LCMAP_SORTKEY 0x400u

int WINAPI __aw_kernel32_CompareStringW(DWORD lcid, DWORD flags, const WCHAR *s1, int n1, const WCHAR *s2, int n2);
int WINAPI __aw_kernel32_LCMapStringW(DWORD lcid, DWORD flags, const WCHAR *src, int srclen, WCHAR *dst, int dstlen);
int WINAPI __aw_kernel32_GetLocaleInfoW(DWORD lcid, DWORD type, WCHAR *buf, int cch);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

API(kernel32, int, CompareStringEx,
    (const WCHAR *locale, DWORD flags, const WCHAR *s1, int n1, const WCHAR *s2, int n2, void *ver, void *res,
     LPARAM lparam))
{
    (void)locale;
    (void)ver;
    (void)res;
    (void)lparam;
    return __aw_kernel32_CompareStringW(LCID_EN_US, flags, s1, n1, s2, n2);
}

API(kernel32, int, CompareStringOrdinal, (const WCHAR *s1, int n1, const WCHAR *s2, int n2, BOOL ignore_case))
{
    if (!s1 || !s2 || n1 < -1 || n2 < -1)
        return fail(ERR_INVALID_PARAMETER);
    return __aw_kernel32_CompareStringW(LCID_EN_US, ignore_case ? NORM_IGNORECASE : 0, s1, n1, s2, n2);
}

API(kernel32, int, LCMapStringEx,
    (const WCHAR *locale, DWORD flags, const WCHAR *src, int srclen, WCHAR *dst, int dstlen, void *ver, void *res,
     LPARAM lparam))
{
    (void)locale;
    (void)ver;
    (void)res;
    (void)lparam;
    if (flags & LCMAP_SORTKEY)
        return fail(ERR_NOT_SUPPORTED);
    if (!src || srclen == 0 || (dst && !dstlen) || (dstlen < 0))
        return fail(ERR_INVALID_PARAMETER);
    if (flags & (LCMAP_LOWERCASE | LCMAP_UPPERCASE))
        return __aw_kernel32_LCMapStringW(LCID_EN_US, flags, src, srclen, dst, dstlen);
    /* no case mapping requested (comparison options only): the string is copied unchanged */
    int n = srclen < 0 ? (int)aw_wcslen(src) + 1 : srclen;
    if (!dstlen)
        return n;
    if (!dst || dstlen < n)
        return fail(122); /* ERROR_INSUFFICIENT_BUFFER */
    memmove(dst, src, (size_t)n * sizeof(WCHAR));
    return n;
}

API(kernel32, int, GetLocaleInfoEx, (const WCHAR *locale, DWORD type, WCHAR *buf, int cch))
{
    DWORD lcid = aw_locale_from_name(locale);
    if (!lcid) { /* a name this runtime does not have: as Windows, not a fallback to the default */
        aw_set_last_error(87); /* ERROR_INVALID_PARAMETER */
        return 0;
    }
    return aw_locale_info(lcid, type, buf, cch);
}

/* ---- ANSI versions ---------------------------------------------------------------------
 * The ANSI code page is UTF-8 here (see MultiByteToWideChar), so the A functions convert to
 * UTF-16, call the W function and convert back. */
#define ERR_INSUFFICIENT_BUFFER 122
#define CT_CTYPE1 1u

BOOL WINAPI __aw_kernel32_GetStringTypeW(DWORD type, const WCHAR *src, int cch, WORD *out);

/* length of the UTF-8 sequence at s (at most avail bytes) as aw_u2w_buf decodes it: an invalid
 * or truncated sequence is a single byte */
static int utf8_seq_len(const unsigned char *s, int avail)
{
    unsigned c = s[0];
    int len = c >= 0xf0 && c < 0xf8 ? 4 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 1;
    if (len > avail)
        return 1;
    for (int i = 1; i < len; i++)
        if ((s[i] & 0xc0) != 0x80)
            return 1;
    return len;
}

/* One output WORD per source byte; a multi-byte character repeats its class for each of its bytes,
 * so the caller's array of cch entries is always exactly filled. */
API(kernel32, BOOL, GetStringTypeA, (DWORD lcid, DWORD type, const char *src, int cch, WORD *out))
{
    (void)lcid;
    if (!src || !out || cch == 0 || cch < -1 || type != CT_CTYPE1)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int n = cch < 0 ? (int)strlen(src) + 1 : cch; /* -1 includes the terminator */
    for (int i = 0; i < n;) {
        int len = utf8_seq_len((const unsigned char *)src + i, n - i);
        WCHAR w[2] = {0, 0};
        WORD t = 0;
        if (aw_u2w_buf(src + i, len, w, 2) > 0 && !__aw_kernel32_GetStringTypeW(type, w, 1, &t))
            return FALSE;
        for (int k = 0; k < len; k++)
            out[i + k] = t;
        i += len;
    }
    return TRUE;
}

API(kernel32, int, LCMapStringA, (DWORD lcid, DWORD flags, const char *src, int srclen, char *dst, int dstlen))
{
    if (flags & LCMAP_SORTKEY)
        return fail(ERR_NOT_SUPPORTED);
    if (!src || !srclen || dstlen < 0 || (dstlen && !dst))
        return fail(ERR_INVALID_PARAMETER);
    int n = srclen < 0 ? (int)strlen(src) + 1 : srclen; /* -1 includes the terminator */
    if (!(flags & (LCMAP_LOWERCASE | LCMAP_UPPERCASE))) { /* only comparison options: a byte-exact copy */
        if (!dstlen)
            return n;
        if (n > dstlen)
            return fail(ERR_INSUFFICIENT_BUFFER);
        memmove(dst, src, (size_t)n);
        return n;
    }
    int wn = aw_u2w_buf(src, n, NULL, 0);
    WCHAR *w = malloc(((size_t)wn + 1) * sizeof(WCHAR));
    if (!w)
        return fail(8);
    aw_u2w_buf(src, n, w, wn);
    int ret = 0;
    {
        WCHAR *m = malloc(((size_t)wn + 1) * sizeof(WCHAR));
        if (!m) {
            free(w);
            return fail(8);
        }
        if (__aw_kernel32_LCMapStringW(lcid, flags, w, wn, m, wn) == 0) {
            free(m);
            free(w);
            return 0; /* last error set by LCMapStringW */
        }
        free(w);
        w = m;
    }
    int need = aw_w2u_buf(w, wn, NULL, 0);
    if (!dstlen)
        ret = need;
    else if (need > dstlen)
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
    else {
        char *tmp = malloc((size_t)need + 1); /* aw_w2u_buf appends a NUL the caller's string may not have room for */
        if (!tmp) {
            free(w);
            return fail(8);
        }
        aw_w2u_buf(w, wn, tmp, need + 1);
        memcpy(dst, tmp, (size_t)need);
        free(tmp);
        ret = need;
    }
    free(w);
    return ret;
}
