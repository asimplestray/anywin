/* UCRT locale objects, locale-aware number parsing, and the multibyte string functions
 * (namespace msvcrt).
 *
 * _create_locale returns a real _locale_t: a localeinfo_struct { locinfo, mbcinfo } whose locinfo
 * has the UCRT __crt_locale_data layout (refcount, code pages, lconv, ctype table, locale names).
 * The locale is described by its name: "C", "" (the user's locale, from the environment),
 * "xx-YY" / "xx_YY[.cp]" and the language-name form ("German_Germany.1252"). The decimal point
 * and grouping come from the language; _strtod_l honours the decimal point.
 *
 * The multibyte functions follow the runtime's multibyte code page: a byte is a lead byte when
 * _ismbblead says so (today the ANSI code page is UTF-8, which MSVC also treats as a single-byte
 * multibyte code page, so every byte is a character). They go through the same predicate, so a
 * double-byte code page, if the runtime ever gets one, is honoured without changes here. */
#include "aw.h"
#include <errno.h>
#include <locale.h>
#include <pthread.h>
#include <strings.h>

extern int AWCDECL __aw_msvcrt__ismbblead(unsigned c);
extern int AWCDECL __aw_msvcrt____mb_cur_max_func(void);
extern const unsigned short *AWCDECL __aw_msvcrt___pctype_func(void);
extern struct win_lconv *AWCDECL __aw_msvcrt_localeconv(void);

#define WIN_EILSEQ 42
/* Windows category numbers (glibc numbers them differently) */
#define WIN_LC_ALL 0
#define WIN_LC_NUMERIC 4
#define NLSCMPERROR 0x7fffffff

/* ---- locale objects --------------------------------------------------------------------- */

struct lconv_w { /* struct lconv as msvcrt declares it */
    char *decimal_point, *thousands_sep, *grouping, *int_curr_symbol, *currency_symbol;
    char *mon_decimal_point, *mon_thousands_sep, *mon_grouping, *positive_sign, *negative_sign;
    char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space, n_cs_precedes, n_sep_by_space,
        p_sign_posn, n_sign_posn;
    WCHAR *_W_decimal_point, *_W_thousands_sep, *_W_int_curr_symbol, *_W_currency_symbol,
        *_W_mon_decimal_point, *_W_mon_thousands_sep, *_W_positive_sign, *_W_negative_sign;
};

/* UCRT __crt_locale_data */
typedef struct {
    volatile int refcount;
    unsigned lc_codepage, lc_collate_cp, lc_time_cp;
    int lc_clike;
    int mb_cur_max;
    int *lconv_intl_refcount, *lconv_num_refcount, *lconv_mon_refcount;
    struct lconv_w *lconv;
    int *ctype1_refcount;
    unsigned short *ctype1;
    const unsigned short *pctype;
    const unsigned char *pclmap, *pcumap;
    void *lc_time_curr;
    WCHAR *locale_name[6];
} aw_locinfo;

/* UCRT __crt_multibyte_data */
typedef struct {
    volatile int refcount;
    int mbcodepage;
    int ismbcodepage;
    WCHAR mblocalename[85];
    unsigned short mbulinfo[6];
    unsigned char mbctype[257];
    unsigned char mbcasemap[256];
} aw_mbcinfo;

typedef struct {
    aw_locinfo *locinfo;
    aw_mbcinfo *mbcinfo;
} aw_localeinfo; /* _locale_t points to this */

/* everything one _create_locale call allocates, in one block */
typedef struct {
    aw_localeinfo pub;
    aw_locinfo li;
    aw_mbcinfo mb;
    struct lconv_w lc;
    int refs[4];
    unsigned char lmap[256], umap[256];
    char dec[4], thou[4];
    WCHAR wdec[2], wthou[2], wempty[1];
    char name[96];
    WCHAR wname[96];
} aw_locale_block;

/* decimal point / thousands separator by language (ISO 639 code, optional region override) */
static const struct {
    const char *lang;
    char dec;
    const char *thou;
} lang_tab[] = {
    {"en", '.', ","},  {"ja", '.', ","},  {"zh", '.', ","},  {"ko", '.', ","},  {"he", '.', ","},
    {"th", '.', ","},  {"hi", '.', ","},  {"de", ',', "."},  {"es", ',', "."},  {"it", ',', "."},
    {"pt", ',', "."},  {"nl", ',', "."},  {"tr", ',', "."},  {"id", ',', "."},  {"da", ',', "."},
    {"el", ',', "."},  {"ro", ',', "."},  {"hr", ',', "."},  {"sl", ',', "."},  {"fr", ',', " "},
    {"ru", ',', " "},  {"pl", ',', " "},  {"cs", ',', " "},  {"sv", ',', " "},  {"fi", ',', " "},
    {"nb", ',', " "},  {"no", ',', " "},  {"uk", ',', " "},  {"hu", ',', " "},  {"bg", ',', " "},
    {"sk", ',', " "},  {"ar", '.', ","},  {NULL, 0, NULL}};

static const struct {
    const char *region;
    char dec;
    const char *thou;
} region_tab[] = {{"de-CH", '.', "'"}, {"de-LI", '.', "'"}, {"es-MX", '.', ","}, {"es-US", '.', ","},
                  {"fr-CH", ',', " "}, {"nl-BE", ',', "."}, {NULL, 0, NULL}};

/* Windows language names -> ISO 639 code */
static const struct {
    const char *name, *code;
} langname_tab[] = {{"english", "en"},    {"german", "de"},   {"french", "fr"},     {"spanish", "es"},
                    {"italian", "it"},    {"portuguese", "pt"}, {"dutch", "nl"},    {"russian", "ru"},
                    {"polish", "pl"},     {"czech", "cs"},    {"swedish", "sv"},    {"finnish", "fi"},
                    {"norwegian", "nb"},  {"danish", "da"},   {"turkish", "tr"},    {"greek", "el"},
                    {"hungarian", "hu"},  {"japanese", "ja"}, {"korean", "ko"},     {"chinese", "zh"},
                    {"hebrew", "he"},     {"thai", "th"},     {"ukrainian", "uk"},  {NULL, NULL}};

static const char *user_locale_name(void)
{
    const char *v = getenv("LC_ALL");
    if (!v || !*v)
        v = getenv("LC_NUMERIC");
    if (!v || !*v)
        v = getenv("LANG");
    return v && *v ? v : "C";
}

/* Splits "lang[-_]REGION[.cp]" or "Language_Country[.cp]" into code + region + code page.
 * Returns 0 when the name is not a locale name. cp stays 0 when none is given. */
static int parse_locale_name(const char *name, char lang[8], char region[8], unsigned *cp, int *is_c)
{
    lang[0] = region[0] = 0;
    *cp = 0;
    *is_c = 0;
    if (!*name || !strcmp(name, "C") || !strcmp(name, "POSIX")) {
        *is_c = 1;
        return 1;
    }
    char buf[96];
    if (strlen(name) >= sizeof buf)
        return 0;
    strcpy(buf, name);
    char *dot = strchr(buf, '.');
    if (dot) {
        *dot++ = 0;
        if (!strcasecmp(dot, "UTF-8") || !strcasecmp(dot, "UTF8") || !strcmp(dot, "65001")) {
            *cp = 65001;
        } else {
            char *e;
            unsigned long v = strtoul(dot, &e, 10);
            if (*dot && !*e && v > 0 && v < 100000)
                *cp = (unsigned)v;
            else if (!strcasecmp(dot, "ACP") || !strcasecmp(dot, "OCP"))
                *cp = 65001;
            else
                return 0;
        }
        if (!buf[0]) { /* ".1252": that code page, C rules otherwise */
            *is_c = 1;
            return 1;
        }
        if (!strcmp(buf, "C")) {
            *is_c = 1;
            return 1;
        }
    }
    char *sep = strpbrk(buf, "-_");
    size_t ln = sep ? (size_t)(sep - buf) : strlen(buf);
    if (ln >= 2 && ln <= 3) {
        for (size_t i = 0; i < ln; i++)
            if (!isalpha((unsigned char)buf[i]))
                return 0;
        for (size_t i = 0; i < ln; i++)
            lang[i] = (char)tolower((unsigned char)buf[i]);
        lang[ln] = 0;
        if (sep) {
            size_t rn = strlen(sep + 1);
            if (rn < 2 || rn > 8)
                return 0;
            for (size_t i = 0; i < rn && i < 7; i++)
                region[i] = (char)toupper((unsigned char)sep[1 + i]);
            region[rn < 7 ? rn : 7] = 0;
        }
        return 1;
    }
    /* language name form: "German_Germany", "English_United States" */
    char word[32];
    snprintf(word, sizeof word, "%.*s", (int)(ln < 31 ? ln : 31), buf);
    for (char *p = word; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    for (int i = 0; langname_tab[i].name; i++)
        if (!strcmp(word, langname_tab[i].name)) {
            strcpy(lang, langname_tab[i].code);
            if (sep)
                snprintf(region, 8, "%.7s", sep + 1);
            return 1;
        }
    return 0;
}

static void locale_decimal(const char *lang, const char *region, char *dec, const char **thou)
{
    *dec = '.';
    *thou = ",";
    char key[16];
    snprintf(key, sizeof key, "%s-%s", lang, region);
    for (int i = 0; region_tab[i].region; i++)
        if (!strcmp(key, region_tab[i].region)) {
            *dec = region_tab[i].dec;
            *thou = region_tab[i].thou;
            return;
        }
    for (int i = 0; lang_tab[i].lang; i++)
        if (!strcmp(lang, lang_tab[i].lang)) {
            *dec = lang_tab[i].dec;
            *thou = lang_tab[i].thou;
            return;
        }
}

/* the one locale returned for the "C" name when asked by internal callers */
static aw_locale_block *new_locale_block(void)
{
    return calloc(1, sizeof(aw_locale_block));
}

static const char *const cat_names[6] = {"all", "collate", "ctype", "monetary", "numeric", "time"};

/* _locale_t _create_locale(int category, const char *locale) */
API(msvcrt, void *, _create_locale, (int category, const char *locale))
{
    if (category < 0 || category > 5 || !locale) {
        errno = EINVAL;
        return NULL;
    }
    const char *eff = locale;
    if (!*locale)
        eff = user_locale_name();
    char lang[8], region[8];
    unsigned cp;
    int is_c;
    if (!parse_locale_name(eff, lang, region, &cp, &is_c)) {
        /* an environment name such as "en_US.UTF-8@euro" for "" is still a valid request */
        if (*locale || !parse_locale_name("C", lang, region, &cp, &is_c)) {
            errno = EINVAL;
            return NULL;
        }
    }
    aw_locale_block *b = new_locale_block();
    if (!b) {
        errno = ENOMEM;
        return NULL;
    }
    char dec = '.';
    const char *thou = ",";
    if (is_c) {
        thou = "";
        strcpy(b->name, "C");
    } else {
        locale_decimal(lang, region, &dec, &thou);
        snprintf(b->name, sizeof b->name, "%s", *locale ? locale : eff);
    }
    int affects_num = category == WIN_LC_ALL || category == WIN_LC_NUMERIC;
    if (!affects_num) {
        dec = '.';
        thou = "";
    }
    b->dec[0] = dec;
    b->thou[0] = thou[0];
    b->thou[1] = thou[1];
    b->wdec[0] = (WCHAR)(unsigned char)dec;
    b->wthou[0] = (WCHAR)(unsigned char)thou[0];
    for (int i = 0; b->name[i] && i < 95; i++)
        b->wname[i] = (WCHAR)(unsigned char)b->name[i];
    for (int i = 0; i < 256; i++) {
        b->lmap[i] = (unsigned char)((i >= 'A' && i <= 'Z') ? i + 32 : i);
        b->umap[i] = (unsigned char)((i >= 'a' && i <= 'z') ? i - 32 : i);
    }

    struct lconv_w *src = (struct lconv_w *)__aw_msvcrt_localeconv();
    b->lc = *src;
    b->lc.decimal_point = b->dec;
    b->lc.thousands_sep = b->thou;
    b->lc._W_decimal_point = b->wdec;
    b->lc._W_thousands_sep = b->wthou;
    if (!b->thou[0])
        b->lc.grouping = "";
    else
        b->lc.grouping = "\3";

    aw_locinfo *li = &b->li;
    li->refcount = 1;
    unsigned acp = is_c && !cp ? 0 : (cp ? cp : 65001);
    li->lc_codepage = li->lc_collate_cp = li->lc_time_cp = acp;
    li->lc_clike = is_c;
    li->mb_cur_max = __aw_msvcrt____mb_cur_max_func();
    li->lconv_intl_refcount = li->lconv_num_refcount = li->lconv_mon_refcount = &b->refs[0];
    li->lconv = &b->lc;
    li->ctype1_refcount = &b->refs[1];
    li->ctype1 = (unsigned short *)(__aw_msvcrt___pctype_func() - 1);
    li->pctype = __aw_msvcrt___pctype_func();
    li->pclmap = b->lmap;
    li->pcumap = b->umap;
    for (int i = 0; i < 6; i++)
        li->locale_name[i] = b->wname;
    if (category != WIN_LC_ALL) {
        static WCHAR cname[2] = {'C', 0};
        for (int i = 0; i < 6; i++)
            if (i != category)
                li->locale_name[i] = cname;
    }
    (void)cat_names;

    aw_mbcinfo *mb = &b->mb;
    mb->refcount = 1;
    mb->mbcodepage = (int)acp;
    mb->ismbcodepage = 0; /* single-byte: matches _ismbblead */
    memcpy(mb->mbcasemap, b->umap, 256);
    memcpy(mb->mblocalename, b->wname, sizeof mb->mblocalename);
    mb->mblocalename[84] = 0;

    b->pub.locinfo = li;
    b->pub.mbcinfo = mb;
    return &b->pub;
}

API(msvcrt, void, _free_locale, (void *loc))
{
    if (!loc)
        return;
    aw_locale_block *b = (aw_locale_block *)loc; /* pub is the first member */
    if (b->pub.locinfo != &b->li)                /* not one of ours: leave it alone */
        return;
    free(b);
}

/* decimal point character a _locale_t selects; '.' for NULL and the C locale */
char aw_locale_decimal_point(const void *loc)
{
    const aw_locale_block *b = loc;
    if (!b || b->pub.locinfo != &b->li)
        return '.';
    return b->dec[0] ? b->dec[0] : '.';
}

/* ---- _strtod_l ---------------------------------------------------------------------------- */

static locale_t c_locale_obj;
static pthread_once_t c_loc_once = PTHREAD_ONCE_INIT;
static void c_loc_init(void)
{
    c_locale_obj = newlocale(LC_ALL_MASK, "C", (locale_t)0);
}
static locale_t c_loc(void)
{
    pthread_once(&c_loc_once, c_loc_init);
    return c_locale_obj;
}

API(msvcrt, double, _strtod_l, (const char *s, char **end, void *loc))
{
    if (!s) {
        if (end)
            *end = NULL;
        errno = EINVAL;
        return 0.0;
    }
    char dec = aw_locale_decimal_point(loc);
    if (dec == '.')
        return strtod_l(s, end, c_loc());
    /* translate the locale's decimal point in the numeric token, parse as "C", map the end back */
    const char *p = s;
    while (*p == ' ' || (*p >= 9 && *p <= 13))
        p++;
    size_t lead = (size_t)(p - s), n = 0;
    while (p[n] && p[n] != ' ' && !(p[n] >= 9 && p[n] <= 13))
        n++;
    char *tmp = malloc(n + 1);
    if (!tmp) {
        errno = ENOMEM;
        if (end)
            *end = (char *)s;
        return 0.0;
    }
    int seen_dot = 0;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == dec && !seen_dot)
            c = '.', seen_dot = 1;
        else if (c == '.') /* a literal '.' is not a decimal point here */
            c = '?';
        tmp[i] = c;
    }
    tmp[n] = 0;
    char *te;
    double v = strtod_l(tmp, &te, c_loc());
    if (end)
        *end = (char *)s + lead + (size_t)(te - tmp);
    free(tmp);
    return v;
}

/* ---- multibyte strings ------------------------------------------------------------------- */

/* bytes in the multibyte character at s (1 for an ordinary byte, 2 for lead + trail) */
static int mbc_len(const unsigned char *s)
{
    if (*s && __aw_msvcrt__ismbblead(*s) && s[1])
        return 2;
    return 1;
}

static int mbc_eq(const unsigned char *a, const unsigned char *b, int n)
{
    return memcmp(a, b, (size_t)n) == 0;
}

static inline int lower_c(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

API(msvcrt, int, _mbscmp, (const unsigned char *a, const unsigned char *b))
{
    if (!a || !b) {
        errno = EINVAL;
        return NLSCMPERROR;
    }
    for (;; a++, b++) {
        if (*a != *b)
            return *a < *b ? -1 : 1;
        if (!*a)
            return 0;
    }
}

/* comparison key of one multibyte character: double-byte characters exactly, single bytes folded */
static unsigned mbc_key(const unsigned char *s, int len)
{
    return len == 2 ? ((unsigned)s[0] << 8 | s[1]) | 0x10000u : (unsigned)lower_c(*s);
}

API(msvcrt, int, _mbsicmp, (const unsigned char *a, const unsigned char *b))
{
    if (!a || !b) {
        errno = EINVAL;
        return NLSCMPERROR;
    }
    while (*a || *b) {
        int la = mbc_len(a), lb = mbc_len(b);
        unsigned ka = mbc_key(a, la), kb = mbc_key(b, lb);
        if (ka != kb)
            return ka < kb ? -1 : 1;
        a += la;
        b += lb;
    }
    return 0;
}

API(msvcrt, unsigned char *, _mbsstr, (const unsigned char *s, const unsigned char *sub))
{
    if (!s || !sub) {
        errno = EINVAL;
        return NULL;
    }
    if (!*sub)
        return (unsigned char *)s;
    size_t sl = strlen((const char *)sub);
    for (; *s; s += mbc_len(s)) {
        size_t i = 0;
        while (sub[i] && s[i] == sub[i])
            i++;
        if (i == sl)
            return (unsigned char *)s;
        if (!s[i]) /* the rest is shorter than sub */
            break;
    }
    return NULL;
}

API(msvcrt, size_t, _mbscspn, (const unsigned char *s, const unsigned char *set))
{
    if (!s || !set) {
        errno = EINVAL;
        return 0;
    }
    const unsigned char *p = s;
    while (*p) {
        int l = mbc_len(p);
        for (const unsigned char *q = set; *q;) {
            int ql = mbc_len(q);
            if (ql == l && mbc_eq(p, q, l))
                return (size_t)(p - s);
            q += ql;
        }
        p += l;
    }
    return (size_t)(p - s);
}

/* copies at most n bytes; a double-byte character that does not fit is replaced by a NUL */
API(msvcrt, unsigned char *, _mbsnbcpy, (unsigned char *d, const unsigned char *s, size_t n))
{
    if (!n)
        return d;
    if (!d || !s) {
        errno = EINVAL;
        return NULL;
    }
    size_t i = 0;
    while (i < n && *s) {
        if (mbc_len(s) == 2) {
            if (i + 2 > n) {
                d[i++] = 0;
                break;
            }
            d[i++] = *s++;
        }
        d[i++] = *s++;
    }
    while (i < n)
        d[i++] = 0;
    return d;
}

API(msvcrt, size_t, _mbstrlen, (const char *s))
{
    if (!s) {
        errno = EINVAL;
        return (size_t)-1;
    }
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; n++) {
        if (__aw_msvcrt__ismbblead(*p) && !p[1]) {
            errno = WIN_EILSEQ;
            return (size_t)-1;
        }
        p += mbc_len(p);
    }
    return n;
}

/* ---- _memicmp ----------------------------------------------------------------------------- */

API(msvcrt, int, _memicmp, (const void *a, const void *b, size_t n))
{
    if (!n)
        return 0;
    if (!a || !b) {
        errno = EINVAL;
        return NLSCMPERROR;
    }
    const unsigned char *p = a, *q = b;
    for (; n; n--, p++, q++) {
        int x = lower_c(*p), y = lower_c(*q);
        if (x != y)
            return x - y;
    }
    return 0;
}
