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

/* ---- string search: FindNLSStringEx, FindNLSString, FindStringOrdinal ---------------------------------- */
#define NORM_IGNORENONSPACE 0x2u
#define NORM_IGNORESYMBOLS 0x4u
#define LINGUISTIC_IGNORECASE 0x10u
#define LINGUISTIC_IGNOREDIACRITIC 0x20u
#define FIND_STARTSWITH 0x00100000u
#define FIND_ENDSWITH 0x00200000u
#define FIND_FROMSTART 0x00400000u
#define FIND_FROMEND 0x00800000u
#define FIND_ANY (FIND_STARTSWITH | FIND_ENDSWITH | FIND_FROMSTART | FIND_FROMEND)

/* Characters a linguistic comparison passes over: combining marks under NORM_IGNORENONSPACE, punctuation
 * and symbols under NORM_IGNORESYMBOLS, and the zero-width format characters always. */
static int nls_ignorable(WCHAR c, DWORD flags)
{
    if (c == 0 || c == 0x200B || c == 0x200C || c == 0x200D || c == 0xFEFF || c == 0x00AD)
        return 1;
    if ((flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC)) && c >= 0x300 && c <= 0x36F)
        return 1;
    if (flags & NORM_IGNORESYMBOLS) {
        if (c < 0x80)
            return (c > 0x20 && c < 0x30) || (c >= 0x3A && c <= 0x40) || (c >= 0x5B && c <= 0x60) ||
                   (c >= 0x7B && c <= 0x7E) || c == ' ';
        if ((c >= 0xA1 && c <= 0xBF && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7)
            return 1;
        if (c >= 0x2000 && c <= 0x2BFF)
            return 1;
    }
    return 0;
}

/* Latin-1 letters with diacritics compare as their base letter under NORM_IGNORENONSPACE */
static WCHAR nls_base(WCHAR c)
{
    static const char latin1[] = "AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    if (c >= 0xC0 && c <= 0xFF && latin1[c - 0xC0] != '*' && latin1[c - 0xC0] != '/' && c != 0xC6 && c != 0xE6 &&
        c != 0xDE && c != 0xFE && c != 0xDF)
        return (WCHAR)latin1[c - 0xC0];
    return c;
}

static WCHAR nls_key(WCHAR c, DWORD flags)
{
    if (flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC))
        c = nls_base(c);
    if (flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE))
        c = aw_nls_upper(c);
    return c;
}

/* Matches val[0..nv) at src[i..]: the source length consumed, or -1. Ignorable characters are skipped on both
 * sides; ones that follow the last matched character belong to the match only when the value ends there. */
static int nls_match_at(const WCHAR *src, int ns, int i, const WCHAR *val, int nv, DWORD flags)
{
    int j = 0, k = i;
    for (;;) {
        while (j < nv && nls_ignorable(val[j], flags))
            j++;
        if (j == nv)
            break;
        while (k < ns && nls_ignorable(src[k], flags))
            k++;
        if (k == ns || nls_key(src[k], flags) != nls_key(val[j], flags))
            return -1;
        k++, j++;
        /* combining marks attached to the matched character go with it */
        while (k < ns && src[k] >= 0x300 && src[k] <= 0x36F && (flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC)))
            k++;
    }
    return k - i;
}

static int nls_find(DWORD flags, const WCHAR *src, int ns, const WCHAR *val, int nv, int *found)
{
    if (!src || !val || ns < -1 || nv < -1 || (ns == 0 && nv == 0))
        return aw_set_last_error(ERR_INVALID_PARAMETER), -1;
    DWORD where = flags & FIND_ANY;
    if (where & (where - 1)) /* more than one position flag */
        return aw_set_last_error(1004), -1; /* ERROR_INVALID_FLAGS */
    if (!where)
        where = FIND_FROMSTART;
    if (ns < 0)
        ns = (int)aw_wcslen(src);
    if (nv < 0)
        nv = (int)aw_wcslen(val);
    DWORD cmp = flags & ~FIND_ANY;
    int r = -1, len = 0, m;
    switch (where) {
    case FIND_STARTSWITH:
        if ((m = nls_match_at(src, ns, 0, val, nv, cmp)) >= 0)
            r = 0, len = m;
        break;
    case FIND_FROMSTART:
        for (int i = 0; i <= ns && r < 0; i++)
            if ((m = nls_match_at(src, ns, i, val, nv, cmp)) >= 0)
                r = i, len = m;
        break;
    case FIND_ENDSWITH:
    case FIND_FROMEND:
        for (int i = ns; i >= 0 && r < 0; i--) {
            m = nls_match_at(src, ns, i, val, nv, cmp);
            if (m < 0)
                continue;
            if (where == FIND_ENDSWITH) {
                int e = i + m;
                while (e < ns && nls_ignorable(src[e], cmp))
                    e++;
                if (e != ns)
                    continue;
            }
            r = i, len = m;
        }
        break;
    }
    if (r < 0) {
        aw_set_last_error(0);
        return -1;
    }
    if (found)
        *found = len;
    aw_set_last_error(0);
    return r;
}

API(kernel32, int, FindNLSStringEx,
    (const WCHAR *locale, DWORD flags, const WCHAR *src, int ns, const WCHAR *val, int nv, int *found, void *ver,
     void *res, LPARAM handle))
{
    (void)ver;
    (void)res;
    (void)handle;
    if (locale && !aw_locale_from_name(locale))
        return aw_set_last_error(ERR_INVALID_PARAMETER), -1;
    return nls_find(flags, src, ns, val, nv, found);
}

API(kernel32, int, FindNLSString, (DWORD lcid, DWORD flags, const WCHAR *src, int ns, const WCHAR *val, int nv, int *found))
{
    (void)lcid;
    return nls_find(flags, src, ns, val, nv, found);
}

/* FindStringOrdinal: ordinal (code unit) search, optionally with the simple uppercase folding */
API(kernel32, int, FindStringOrdinal, (DWORD flags, const WCHAR *src, int ns, const WCHAR *val, int nv, BOOL ignore_case))
{
    if (!src || !val || ns < -1 || nv < -1)
        return aw_set_last_error(ERR_INVALID_PARAMETER), -1;
    DWORD where = flags & FIND_ANY;
    if (!where || (where & (where - 1)))
        return aw_set_last_error(1004), -1;
    if (ns < 0)
        ns = (int)aw_wcslen(src);
    if (nv < 0)
        nv = (int)aw_wcslen(val);
    aw_set_last_error(0);
    if (nv > ns)
        return -1;
    int lo = 0, hi = ns - nv, step = 1, i;
    if (where == FIND_STARTSWITH)
        hi = 0;
    else if (where == FIND_ENDSWITH)
        lo = hi;
    if (where & (FIND_FROMEND | FIND_ENDSWITH))
        i = hi, step = -1;
    else
        i = lo;
    for (; i >= lo && i <= hi; i += step) {
        int j = 0;
        for (; j < nv; j++) {
            WCHAR a = src[i + j], b = val[j];
            if (ignore_case)
                a = aw_nls_upper(a), b = aw_nls_upper(b);
            if (a != b)
                break;
        }
        if (j == nv)
            return i;
    }
    return -1;
}

/* ---- version, names and normalization ----------------------------------------------------------------- */
typedef struct {
    DWORD size, nls_version, defined_version, effective_id;
    uint8_t custom_version[16];
} NLSVERSIONINFOEX;

API(kernel32, BOOL, IsNLSDefinedString, (DWORD fn, DWORD flags, void *ver, const WCHAR *s, int n))
{
    (void)fn, (void)flags, (void)ver;
    if (!s || n < -1)
        return aw_set_last_error(ERR_INVALID_PARAMETER), FALSE;
    size_t len = n < 0 ? aw_wcslen(s) : (size_t)n;
    for (size_t i = 0; i < len; i++) /* unpaired surrogates and noncharacters are not defined */
        if ((s[i] >= 0xD800 && s[i] <= 0xDBFF && (i + 1 >= len || s[i + 1] < 0xDC00 || s[i + 1] > 0xDFFF)) ||
            (s[i] >= 0xDC00 && s[i] <= 0xDFFF && (i == 0 || s[i - 1] < 0xD800 || s[i - 1] > 0xDBFF)) ||
            s[i] == 0xFFFE || s[i] == 0xFFFF)
            return FALSE;
    return TRUE;
}

API(kernel32, BOOL, GetNLSVersionEx, (DWORD fn, const WCHAR *locale, NLSVERSIONINFOEX *v))
{
    if (fn != 1 /* COMPARE_STRING */ || !v || v->size < sizeof(DWORD) * 2)
        return aw_set_last_error(ERR_INVALID_PARAMETER), FALSE;
    DWORD lcid = aw_locale_from_name(locale);
    if (!lcid)
        return aw_set_last_error(ERR_INVALID_PARAMETER), FALSE;
    v->nls_version = 0x00060305; /* the sorting version of Windows 10 */
    if (v->size >= sizeof *v) {
        v->defined_version = 0x00060305;
        v->effective_id = lcid;
        memset(v->custom_version, 0, sizeof v->custom_version);
    }
    return TRUE;
}

API(kernel32, int, ResolveLocaleName, (const WCHAR *name, WCHAR *buf, int cch))
{
    DWORD lcid = aw_locale_from_name(name);
    static const WCHAR enus[] = {'e', 'n', '-', 'U', 'S', 0}, en[] = {'e', 'n', 0};
    const WCHAR *r = lcid == 0x0009 ? en : lcid == 0x007F ? (const WCHAR *)L"" : enus;
    int n = (int)aw_wcslen(r) + 1;
    if (!buf)
        return n;
    if (cch < n)
        return fail(122);
    memcpy(buf, r, (size_t)n * sizeof(WCHAR));
    return n;
}

/* NormalizeString / IsNormalizedString: text without combining marks, Hangul, compatibility or other
 * decomposable characters is in every normalization form; that text is copied unchanged. Other text is
 * also returned as given (no decomposition tables). */

API(kernel32, int, NormalizeString, (int form, const WCHAR *src, int ns, WCHAR *dst, int nd))
{
    (void)form;
    if (!src || ns == 0 || ns < -1 || nd < 0)
        return fail(ERR_INVALID_PARAMETER);
    int n = ns < 0 ? (int)aw_wcslen(src) + 1 : ns;
    if (!nd)
        return n;
    if (!dst || nd < n)
        return fail(122);
    memmove(dst, src, (size_t)n * sizeof(WCHAR));
    aw_set_last_error(0);
    return n;
}

API(kernel32, BOOL, IsNormalizedString, (int form, const WCHAR *s, int n))
{
    (void)form;
    if (!s || n < -1)
        return fail(ERR_INVALID_PARAMETER);
    aw_set_last_error(0);
    return TRUE; /* see above: text is taken as normalized */
}

DWORD WINAPI __aw_kernel32_GetTempPathW(DWORD len, WCHAR *buf);
API(kernel32, DWORD, GetTempPath2W, (DWORD len, WCHAR *buf)) { return __aw_kernel32_GetTempPathW(len, buf); }
