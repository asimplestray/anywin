/* anywin GDI font enumeration: EnumFontFamiliesExA/W, EnumFontFamiliesA/W, EnumFontsA/W.
 *
 * The fonts are the installed faces font_list.c finds (the ones the registry's Fonts key lists
 * and font.c draws with).  Every face is a TrueType font (FontType TRUETYPE_FONTTYPE) described
 * at a 32 pixel em, the way Windows and Wine describe enumerated TrueType fonts.  Charsets come
 * from the OS/2 code page bits: DEFAULT_CHARSET enumerates a family once per charset it covers,
 * a specific charset only the families that cover it.  A Windows face name that font.c
 * substitutes (Arial, Courier New, Times New Roman, Tahoma...) is found under that name when the
 * substitute is installed.  The callback is a stdcall
 *   int CALLBACK proc(const LOGFONT *, const TEXTMETRIC *, DWORD FontType, LPARAM)
 * receiving ENUMLOGFONTEX / NEWTEXTMETRICEX (the Ex calls) or ENUMLOGFONT / NEWTEXTMETRIC. */
#include "gdi_int.h"

#define TRUETYPE_FONTTYPE_ 4
#define DEFAULT_CHARSET_ 1
#define EM 32

typedef struct {
    LONG lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
    BYTE lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
    char lfFaceName[32];
} aw_logfonta;

typedef struct {
    aw_logfontw elfLogFont;
    WCHAR elfFullName[64], elfStyle[32], elfScript[32];
} aw_enumlogfontexw;

typedef struct {
    aw_logfonta elfLogFont;
    char elfFullName[64], elfStyle[32], elfScript[32];
} aw_enumlogfontexa;

typedef struct {
    aw_textmetricW tm;
    DWORD ntmFlags;
    UINT ntmSizeEM, ntmCellHeight, ntmAvgWidth;
    DWORD fsUsb[4], fsCsb[2]; /* FONTSIGNATURE (NEWTEXTMETRICEX only) */
} aw_newtextmetricexw;

typedef struct {
    aw_textmetricA tm;
    DWORD ntmFlags;
    UINT ntmSizeEM, ntmCellHeight, ntmAvgWidth;
    DWORD fsUsb[4], fsCsb[2];
} aw_newtextmetricexa;

typedef int(WINAPI *fontenumproc)(const void *lf, const void *tm, DWORD type, LPARAM lp);

/* OS/2 code page bit -> charset and the script name Windows reports for it */
static const struct {
    int bit, charset;
    const char *script;
} charsets[] = {
    {0, 0, "Western"},          {1, 238, "Central European"}, {2, 204, "Cyrillic"},
    {3, 161, "Greek"},          {4, 162, "Turkish"},          {5, 177, "Hebrew"},
    {6, 178, "Arabic"},         {7, 186, "Baltic"},           {8, 163, "Vietnamese"},
    {16, 222, "Thai"},          {17, 128, "Japanese"},        {18, 134, "CHINESE_GB2312"},
    {19, 129, "Hangul"},        {20, 136, "CHINESE_BIG5"},    {21, 130, "Hangul(Johab)"},
    {31, 2, "Symbol"},
};

static void norm(const char *s, char *o, size_t cap)
{
    size_t k = 0;
    for (; s && *s && k + 1 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c + 32);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80)
            o[k++] = (char)c;
    }
    o[k] = 0;
}

static int round_div(long long a, long long b) { return (int)((2 * a + (a < 0 ? -b : b)) / (2 * b)); }

static int pitch_family(const aw_font_face *f)
{
    int family;
    if (f->fixed)
        family = 0x30; /* FF_MODERN */
    else if (f->panose_family == 3)
        family = 0x40; /* FF_SCRIPT */
    else if (f->panose_family == 4 || f->panose_family == 5)
        family = 0x50; /* FF_DECORATIVE */
    else if (f->panose_family == 2 && f->panose_serif >= 2 && f->panose_serif <= 10)
        family = 0x10; /* FF_ROMAN */
    else if (f->panose_family == 2)
        family = 0x20; /* FF_SWISS */
    else
        family = strcasestr(f->family, "serif") && !strcasestr(f->family, "sans") ? 0x10 : 0x20;
    return family;
}

static int is_regular(const aw_font_face *f) { return f->weight >= 350 && f->weight < 600 && !f->italic; }

/* the LOGFONTW / NEWTEXTMETRICEXW of a face at the enumeration size, for one charset */
static void describe(const aw_font_face *f, const char *face, int charset, const char *script,
                     aw_enumlogfontexw *elf, aw_newtextmetricexw *ntm)
{
    memset(elf, 0, sizeof *elf);
    memset(ntm, 0, sizeof *ntm);
    int asc = round_div((long long)f->ascent * EM, f->upem), desc = round_div((long long)f->descent * EM, f->upem);
    int height = asc + desc, ave = round_div((long long)f->avg_width * EM, f->upem);
    int pf = pitch_family(f);
    aw_logfontw *lf = &elf->elfLogFont;
    lf->lfHeight = height;
    lf->lfWidth = ave;
    lf->lfWeight = f->weight;
    lf->lfItalic = (BYTE)f->italic;
    lf->lfCharSet = (BYTE)charset;
    lf->lfOutPrecision = 3;  /* OUT_STROKE_PRECIS */
    lf->lfClipPrecision = 2; /* CLIP_STROKE_PRECIS */
    lf->lfQuality = 1;       /* DRAFT_QUALITY */
    lf->lfPitchAndFamily = (BYTE)(pf | (f->fixed ? 1 : 2));
    WCHAR *w = aw_u2w(face, -1);
    for (int i = 0; w && i < 31 && w[i]; i++)
        lf->lfFaceName[i] = elf->elfFullName[i] = w[i];
    free(w);
    if (!is_regular(f)) { /* the full name carries the style ("DejaVu Sans Bold") */
        char full[160];
        snprintf(full, sizeof full, "%s %s", face, f->style);
        w = aw_u2w(full, -1);
        for (int i = 0; w && i < 63 && w[i]; i++)
            elf->elfFullName[i] = w[i];
        free(w);
    }
    w = aw_u2w(f->style, -1);
    for (int i = 0; w && i < 31 && w[i]; i++)
        elf->elfStyle[i] = w[i];
    free(w);
    for (int i = 0; script[i] && i < 31; i++)
        elf->elfScript[i] = (WCHAR)(unsigned char)script[i];

    aw_textmetricW *tm = &ntm->tm;
    tm->tmHeight = height;
    tm->tmAscent = asc;
    tm->tmDescent = desc;
    tm->tmInternalLeading = height > EM ? height - EM : 0;
    tm->tmAveCharWidth = ave;
    tm->tmMaxCharWidth = round_div((long long)f->max_width * EM, f->upem);
    tm->tmWeight = f->weight;
    tm->tmDigitizedAspectX = tm->tmDigitizedAspectY = 96;
    tm->tmFirstChar = 0x20;
    tm->tmLastChar = 0xFFFC;
    tm->tmDefaultChar = 0x1F;
    tm->tmBreakChar = 0x20;
    tm->tmItalic = (BYTE)f->italic;
    /* TMPF_FIXED_PITCH (set for variable pitch) | TMPF_VECTOR | TMPF_TRUETYPE */
    tm->tmPitchAndFamily = (BYTE)(pf | (f->fixed ? 0 : 1) | 2 | 4);
    tm->tmCharSet = (BYTE)charset;
    ntm->ntmFlags = (f->italic ? 0x01 : 0) | (f->weight >= 600 ? 0x20 : 0) | (is_regular(f) ? 0x40 : 0);
    ntm->ntmSizeEM = (UINT)f->upem;
    ntm->ntmCellHeight = (UINT)(f->ascent + f->descent);
    ntm->ntmAvgWidth = (UINT)f->avg_width;
    ntm->fsCsb[0] = f->codepages ? f->codepages : 1;
}

static void to_ansi(const WCHAR *w, char *out, int cap)
{
    int n = aw_w2u_buf(w, -1, out, cap - 1);
    if (n < 0)
        n = 0;
    out[n < cap ? n : cap - 1] = 0;
    out[cap - 1] = 0;
}

typedef struct {
    fontenumproc proc;
    LPARAM lp;
    int ansi;   /* A entry point: ANSI structures */
    int ex;     /* Ex entry point: ENUMLOGFONTEX / NEWTEXTMETRICEX (else ENUMLOGFONT / NEWTEXTMETRIC) */
    int ret;
    int called;
} enum_ctx;

/* one callback; 0 when the callback asked to stop */
static int emit(enum_ctx *c, const aw_font_face *f, const char *face, int charset, const char *script)
{
    aw_enumlogfontexw elf;
    aw_newtextmetricexw ntm;
    describe(f, face, charset, script, &elf, &ntm);
    if (!c->ex)
        memset(elf.elfScript, 0, sizeof elf.elfScript); /* ENUMLOGFONT ends at elfStyle */
    c->called = 1;
    if (!c->ansi) {
        c->ret = c->proc(&elf, &ntm, TRUETYPE_FONTTYPE_, c->lp);
        return c->ret != 0;
    }
    aw_enumlogfontexa ea;
    aw_newtextmetricexa na;
    memset(&ea, 0, sizeof ea);
    memset(&na, 0, sizeof na);
    memcpy(&ea.elfLogFont, &elf.elfLogFont, offsetof(aw_logfonta, lfFaceName));
    to_ansi(elf.elfLogFont.lfFaceName, ea.elfLogFont.lfFaceName, 32);
    to_ansi(elf.elfFullName, ea.elfFullName, 64);
    to_ansi(elf.elfStyle, ea.elfStyle, 32);
    if (c->ex)
        to_ansi(elf.elfScript, ea.elfScript, 32);
    memcpy(&na.tm, &ntm.tm, offsetof(aw_textmetricA, tmFirstChar));
    na.tm.tmFirstChar = 0x20;
    na.tm.tmLastChar = 0xFF;
    na.tm.tmDefaultChar = 0x1F;
    na.tm.tmBreakChar = 0x20;
    na.tm.tmItalic = ntm.tm.tmItalic;
    na.tm.tmUnderlined = ntm.tm.tmUnderlined;
    na.tm.tmStruckOut = ntm.tm.tmStruckOut;
    na.tm.tmPitchAndFamily = ntm.tm.tmPitchAndFamily;
    na.tm.tmCharSet = ntm.tm.tmCharSet;
    na.ntmFlags = ntm.ntmFlags;
    na.ntmSizeEM = ntm.ntmSizeEM;
    na.ntmCellHeight = ntm.ntmCellHeight;
    na.ntmAvgWidth = ntm.ntmAvgWidth;
    memcpy(na.fsUsb, ntm.fsUsb, sizeof na.fsUsb);
    memcpy(na.fsCsb, ntm.fsCsb, sizeof na.fsCsb);
    c->ret = c->proc(&ea, &na, TRUETYPE_FONTTYPE_, c->lp);
    return c->ret != 0;
}

/* the face's charsets that match `want` (DEFAULT_CHARSET: all of them; first_only: one) */
static int emit_charsets(enum_ctx *c, const aw_font_face *f, const char *face, int want, int first_only)
{
    uint32_t cp = f->codepages ? f->codepages : 1;
    for (size_t i = 0; i < sizeof charsets / sizeof *charsets; i++) {
        if (!(cp & (1u << charsets[i].bit)))
            continue;
        if (want != DEFAULT_CHARSET_ && want != charsets[i].charset)
            continue;
        if (!emit(c, f, face, charsets[i].charset, charsets[i].script))
            return 0;
        if (first_only)
            break;
    }
    return 1;
}

/* the face to represent a family: its regular style, else its first */
static int family_rep(const aw_font_face *ff, int n, int first)
{
    for (int i = first; i < n; i++)
        if (!strcasecmp(ff[i].family, ff[first].family) && is_regular(&ff[i]))
            return i;
    return first;
}

/* face == NULL / "": every family once (per charset unless per_family_once);
 * else every style of that family (or of the family an alias stands for) */
static int enumerate(enum_ctx *c, const char *face, int charset, int per_family_once)
{
    const aw_font_face *ff;
    int n = aw_font_faces(&ff);
    c->ret = 1;
    if (!face || !*face) {
        for (int i = 0; i < n; i++) {
            int seen = 0;
            for (int k = 0; k < i && !seen; k++)
                seen = !strcasecmp(ff[k].family, ff[i].family);
            if (seen)
                continue;
            int r = family_rep(ff, n, i);
            if (!emit_charsets(c, &ff[r], ff[r].family, charset, per_family_once))
                return 0;
        }
        return c->ret;
    }
    char want[96], have[96];
    norm(face, want, sizeof want);
    const char *family = NULL;
    for (int i = 0; i < n && !family; i++) {
        norm(ff[i].family, have, sizeof have);
        if (!strcmp(have, want))
            family = ff[i].family;
    }
    if (!family) { /* a Windows name font.c substitutes: the first substitute installed */
        const char *chain[16];
        int nch = font_alias_chain(face, chain, 16);
        for (int k = 0; k < nch && !family; k++)
            for (int i = 0; i < n && !family; i++) {
                norm(ff[i].family, have, sizeof have);
                if (!strcmp(have, chain[k]))
                    family = ff[i].family;
            }
    }
    if (!family)
        return c->ret;
    for (int i = 0; i < n; i++)
        if (!strcasecmp(ff[i].family, family) && !emit_charsets(c, &ff[i], face, charset, per_family_once))
            return 0;
    return c->ret;
}

/* ---- public API -------------------------------------------------------------------------- */

API(gdi32, int, EnumFontFamiliesExW, (HDC hdc, const aw_logfontw *lf, void *proc, LPARAM lp, DWORD flags))
{
    (void)hdc;
    (void)flags;
    if (!proc)
        return 0;
    enum_ctx c = {(fontenumproc)proc, lp, 0, 1, 1, 0};
    char face[100] = "";
    int charset = DEFAULT_CHARSET_;
    if (lf) {
        to_ansi(lf->lfFaceName, face, sizeof face);
        charset = lf->lfCharSet;
    }
    return enumerate(&c, face, charset, 0);
}

API(gdi32, int, EnumFontFamiliesExA, (HDC hdc, const aw_logfonta *lf, void *proc, LPARAM lp, DWORD flags))
{
    (void)hdc;
    (void)flags;
    if (!proc)
        return 0;
    enum_ctx c = {(fontenumproc)proc, lp, 1, 1, 1, 0};
    char face[33] = "";
    int charset = DEFAULT_CHARSET_;
    if (lf) {
        memcpy(face, lf->lfFaceName, 32);
        charset = lf->lfCharSet;
    }
    return enumerate(&c, face, charset, 0);
}

API(gdi32, int, EnumFontFamiliesW, (HDC hdc, LPCWSTR family, void *proc, LPARAM lp))
{
    (void)hdc;
    if (!proc)
        return 0;
    enum_ctx c = {(fontenumproc)proc, lp, 0, 0, 1, 0};
    char face[100] = "";
    if (family)
        to_ansi(family, face, sizeof face);
    return enumerate(&c, face, DEFAULT_CHARSET_, 1);
}

API(gdi32, int, EnumFontFamiliesA, (HDC hdc, LPCSTR family, void *proc, LPARAM lp))
{
    (void)hdc;
    if (!proc)
        return 0;
    enum_ctx c = {(fontenumproc)proc, lp, 1, 0, 1, 0};
    return enumerate(&c, family ? family : "", DEFAULT_CHARSET_, 1);
}

API(gdi32, int, EnumFontsW, (HDC hdc, LPCWSTR face, void *proc, LPARAM lp))
{
    return __aw_gdi32_EnumFontFamiliesW(hdc, face, proc, lp);
}

API(gdi32, int, EnumFontsA, (HDC hdc, LPCSTR face, void *proc, LPARAM lp))
{
    return __aw_gdi32_EnumFontFamiliesA(hdc, face, proc, lp);
}
