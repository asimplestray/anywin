/* gdi_objects_probe: what GDI objects report, and font enumeration.
 *   GetObjectA/W on DIB sections (BITMAP with bmBits, DIBSECTION with its header and masks; the
 *   structures hold pointers, so their sizes differ between x86 and x64), on DDBs, on fonts (the
 *   LOGFONT as created, A and W), pens; the default palette (GetStockObject, the DC's initial
 *   palette, SelectPalette / RealizePalette); EnumFontFamiliesExA/W, EnumFontFamiliesA/W and
 *   EnumFontsA (ENUMLOGFONTEX / NEWTEXTMETRICEX layouts, stopping, face and charset filters).
 * Prints "ok NAME" / "FAIL NAME ..." and "done fails=N". */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static int fails;
#define CHECK(c, name, ...)                                                                        \
    do {                                                                                           \
        if (c)                                                                                     \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            fails++;                                                                               \
            printf("FAIL %s: ", name);                                                             \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    int n, bad, stop_after;
    int ex;           /* Ex entry point: ENUMLOGFONTEX / NEWTEXTMETRICEX */
    char first_face[LF_FACESIZE];
    char want_face[LF_FACESIZE];
    int want_charset; /* -1: any */
    char why[160];    /* the first failed check */
} enum_state;

static void bad(enum_state *s, const char *face, const char *what)
{
    if (!s->bad++)
        snprintf(s->why, sizeof s->why, "'%s': %s", face, what);
}

static int CALLBACK enum_a(const LOGFONTA *lf, const TEXTMETRICA *tm, DWORD type, LPARAM lp)
{
    enum_state *s = (enum_state *)lp;
    const ENUMLOGFONTEXA *e = (const ENUMLOGFONTEXA *)lf;
    const NEWTEXTMETRICEXA *nt = (const NEWTEXTMETRICEXA *)tm;
    if (!s->n)
        strcpy(s->first_face, lf->lfFaceName);
    s->n++;
    if (type != TRUETYPE_FONTTYPE)
        return 1; /* raster and device fonts (none in anywin) report other metrics */
    if (!lf->lfFaceName[0] || !e->elfFullName[0] || !e->elfStyle[0])
        bad(s, lf->lfFaceName, "empty name");
    if (lf->lfHeight != tm->tmHeight || tm->tmHeight <= 0 || tm->tmAscent + tm->tmDescent != tm->tmHeight)
        bad(s, lf->lfFaceName, "height");
    if (lf->lfCharSet != tm->tmCharSet)
        bad(s, lf->lfFaceName, "charset differs");
    if (nt->ntmTm.ntmSizeEM == 0 || !(tm->tmPitchAndFamily & TMPF_TRUETYPE))
        bad(s, lf->lfFaceName, "not described as TrueType");
    if (s->want_face[0] && strcmp(lf->lfFaceName, s->want_face))
        bad(s, lf->lfFaceName, "other face");
    if (s->want_charset >= 0 && lf->lfCharSet != s->want_charset)
        bad(s, lf->lfFaceName, "other charset");
    if (s->ex && lf->lfCharSet == ANSI_CHARSET && !(nt->ntmFontSig.fsCsb[0] & 1))
        bad(s, lf->lfFaceName, "ANSI charset without the Latin 1 code page");
    if (s->ex && !e->elfScript[0])
        bad(s, lf->lfFaceName, "no script name");
    return s->stop_after && s->n >= s->stop_after ? 0 : 1;
}

static int CALLBACK enum_w(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM lp)
{
    enum_state *s = (enum_state *)lp;
    const ENUMLOGFONTEXW *e = (const ENUMLOGFONTEXW *)lf;
    char face[LF_FACESIZE];
    WideCharToMultiByte(CP_ACP, 0, lf->lfFaceName, -1, face, LF_FACESIZE, NULL, NULL);
    if (!s->n)
        strcpy(s->first_face, face);
    s->n++;
    if (type != TRUETYPE_FONTTYPE)
        return 1;
    if (!lf->lfFaceName[0] || !e->elfFullName[0])
        bad(s, face, "empty name");
    if (lf->lfHeight != tm->tmHeight || lf->lfCharSet != tm->tmCharSet)
        bad(s, face, "height or charset");
    if (s->want_face[0] && strcmp(face, s->want_face))
        bad(s, face, "other face");
    return s->stop_after && s->n >= s->stop_after ? 0 : 1;
}

int main(void)
{
    HDC scr = GetDC(NULL);
    HDC mem = CreateCompatibleDC(scr);

    /* ---- DIB sections ---- */
    for (int td = 0; td < 2; td++) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = 5;
        bi.bmiHeader.biHeight = td ? -3 : 3;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void *bits = NULL;
        HBITMAP hb = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        BITMAP bm;
        memset(&bm, 0, sizeof bm);
        int n = GetObjectA(hb, sizeof bm, &bm);
        char name[48];
        snprintf(name, sizeof name, "dibsection.bitmap.%s", td ? "topdown" : "bottomup");
        CHECK(n == (int)sizeof(BITMAP) && bm.bmType == 0 && bm.bmWidth == 5 && bm.bmHeight == 3 && bm.bmWidthBytes == 20 &&
                  bm.bmPlanes == 1 && bm.bmBitsPixel == 32 && bm.bmBits == bits && bits,
              name, "n=%d (sizeof %u) %ldx%ld bits %p vs %p", n, (unsigned)sizeof(BITMAP), bm.bmWidth, bm.bmHeight, bm.bmBits, bits);
        DIBSECTION ds;
        memset(&ds, 0x55, sizeof ds);
        n = GetObjectW(hb, sizeof ds, &ds);
        snprintf(name, sizeof name, "dibsection.dibsection.%s", td ? "topdown" : "bottomup");
        CHECK(n == (int)sizeof(DIBSECTION) && ds.dsBm.bmBits == bits && ds.dsBmih.biSize == sizeof(BITMAPINFOHEADER) &&
                  ds.dsBmih.biWidth == 5 && ds.dsBmih.biHeight == 3 && ds.dsBmih.biBitCount == 32 &&
                  ds.dsBmih.biCompression == BI_RGB && ds.dsBmih.biSizeImage == 60 && ds.dsBitfields[0] == 0 &&
                  ds.dshSection == NULL && ds.dsOffset == 0,
              name, "n=%d (sizeof %u) bits %d h=%ld comp=%lu size=%lu", n, (unsigned)sizeof(DIBSECTION),
              ds.dsBm.bmBits == bits, ds.dsBmih.biHeight, ds.dsBmih.biCompression, ds.dsBmih.biSizeImage);
        n = GetObjectA(hb, 0, NULL);
        snprintf(name, sizeof name, "dibsection.size_query.%s", td ? "topdown" : "bottomup");
        CHECK(n == (int)sizeof(BITMAP), name, "%d", n);
        DeleteObject(hb);
    }
    {
        struct { BITMAPINFOHEADER h; DWORD masks[3]; } bf;
        memset(&bf, 0, sizeof bf);
        bf.h.biSize = sizeof bf.h; bf.h.biWidth = 2; bf.h.biHeight = 2; bf.h.biPlanes = 1; bf.h.biBitCount = 32;
        bf.h.biCompression = BI_BITFIELDS;
        bf.masks[0] = 0xFF0000; bf.masks[1] = 0xFF00; bf.masks[2] = 0xFF;
        void *bits;
        HBITMAP hb = CreateDIBSection(mem, (BITMAPINFO *)&bf, DIB_RGB_COLORS, &bits, NULL, 0);
        DIBSECTION ds;
        memset(&ds, 0, sizeof ds);
        int n = GetObjectA(hb, sizeof ds, &ds);
        CHECK(n == (int)sizeof ds && ds.dsBmih.biCompression == BI_BITFIELDS && ds.dsBitfields[0] == 0xFF0000 &&
                  ds.dsBitfields[1] == 0xFF00 && ds.dsBitfields[2] == 0xFF,
              "dibsection.bitfields", "n=%d comp %lu masks %lx %lx %lx", n, ds.dsBmih.biCompression, ds.dsBitfields[0],
              ds.dsBitfields[1], ds.dsBitfields[2]);
        DeleteObject(hb);
    }
    HBITMAP ddb = CreateCompatibleBitmap(scr, 5, 3);
    {
        DIBSECTION ds;
        memset(&ds, 0x55, sizeof ds);
        int n = GetObjectA(ddb, sizeof ds, &ds);
        CHECK(n == (int)sizeof(BITMAP) && ds.dsBm.bmBits == NULL && ds.dsBm.bmWidth == 5, "ddb.bitmap", "n=%d bits %p", n,
              ds.dsBm.bmBits);
    }
    DeleteObject(ddb);

    /* ---- fonts: the LOGFONT as created ---- */
    LOGFONTA lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -20; lf.lfWidth = 3; lf.lfWeight = FW_BOLD; lf.lfItalic = 1; lf.lfCharSet = ANSI_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY; lf.lfPitchAndFamily = FF_SWISS | VARIABLE_PITCH;
    strcpy(lf.lfFaceName, "DejaVu Sans");
    HFONT f = CreateFontIndirectA(&lf);
    LOGFONTA a;
    memset(&a, 0x55, sizeof a);
    int n = GetObjectA(f, sizeof a, &a);
    CHECK(n == (int)sizeof(LOGFONTA) && !memcmp(&a, &lf, offsetof(LOGFONTA, lfFaceName)) && !strcmp(a.lfFaceName, lf.lfFaceName),
          "font.logfonta", "n=%d h=%ld w=%ld wt=%ld q=%d pf=%x face=%s", n,
          a.lfHeight, a.lfWidth, a.lfWeight, a.lfQuality, a.lfPitchAndFamily, a.lfFaceName);
    LOGFONTW w;
    n = GetObjectW(f, sizeof w, &w);
    CHECK(n == (int)sizeof(LOGFONTW) && w.lfHeight == -20 && w.lfWeight == FW_BOLD && w.lfItalic == 1 &&
              !lstrcmpW(w.lfFaceName, L"DejaVu Sans"),
          "font.logfontw", "n=%d h=%ld", n, w.lfHeight);
    CHECK(GetObjectA(f, 0, NULL) == (int)sizeof(LOGFONTA) && GetObjectW(f, 0, NULL) == (int)sizeof(LOGFONTW),
          "font.size_query", "%d %d", GetObjectA(f, 0, NULL), GetObjectW(f, 0, NULL));
    DeleteObject(f);
    f = CreateFontW(13, 0, 0, 0, FW_NORMAL, 0, 1, 0, DEFAULT_CHARSET, 0, 0, 0, 0, L"Courier New");
    n = GetObjectW(f, sizeof w, &w);
    CHECK(n == (int)sizeof w && w.lfHeight == 13 && w.lfUnderline == 1 && w.lfCharSet == DEFAULT_CHARSET &&
              !lstrcmpW(w.lfFaceName, L"Courier New"),
          "font.createfontw", "h=%ld u=%d cs=%d", w.lfHeight, w.lfUnderline, w.lfCharSet);
    DeleteObject(f);
    n = GetObjectW(GetStockObject(DEFAULT_GUI_FONT), sizeof w, &w);
    CHECK(n == (int)sizeof w && w.lfHeight < 0 && w.lfFaceName[0], "font.stock", "n=%d h=%ld", n, w.lfHeight);
    HPEN pen = CreatePen(PS_DASH, 3, RGB(1, 2, 3));
    LOGPEN lp;
    memset(&lp, 0, sizeof lp);
    CHECK(GetObjectA(pen, sizeof lp, &lp) == sizeof lp && lp.lopnStyle == PS_DASH && lp.lopnWidth.x == 3 &&
              lp.lopnColor == RGB(1, 2, 3),
          "pen.logpen", "style %u", lp.lopnStyle);
    DeleteObject(pen);

    /* ---- palettes ---- */
    HPALETTE def = (HPALETTE)GetStockObject(DEFAULT_PALETTE);
    CHECK(def != NULL, "palette.stock", "NULL");
    CHECK(GetCurrentObject(mem, OBJ_PAL) == def, "palette.dc_default", "%p vs %p", (void *)GetCurrentObject(mem, OBJ_PAL), (void *)def);
    PALETTEENTRY e[20];
    memset(e, 0, sizeof e);
    UINT ne = GetPaletteEntries(def, 0, 20, e);
    CHECK(ne == 20 && e[0].peRed == 0 && e[7].peRed == 192 && e[7].peGreen == 192 && e[19].peRed == 255 &&
              e[19].peGreen == 255 && e[19].peBlue == 255,
          "palette.default_entries", "n=%u e7=%d,%d,%d e19=%d,%d,%d", ne, e[7].peRed, e[7].peGreen, e[7].peBlue, e[19].peRed,
          e[19].peGreen, e[19].peBlue);
    struct { WORD ver, n; PALETTEENTRY e[3]; } lpal = {0x300, 3, {{255, 0, 0, 0}, {0, 255, 0, 0}, {0, 0, 255, 0}}};
    HPALETTE p = CreatePalette((LOGPALETTE *)&lpal);
    HPALETTE old = SelectPalette(mem, p, FALSE);
    CHECK(old == def, "palette.select_returns_default", "%p vs %p", (void *)old, (void *)def);
    UINT rp = RealizePalette(mem);
    CHECK(rp != GDI_ERROR, "palette.realize", "%u", rp);
    CHECK(SelectPalette(mem, NULL, FALSE) == NULL, "palette.select_null", "not NULL");
    CHECK(SelectPalette(mem, old, FALSE) == p && GetCurrentObject(mem, OBJ_PAL) == def, "palette.select_back", "%p",
          (void *)GetCurrentObject(mem, OBJ_PAL));
    DeleteObject(p);

    /* ---- font enumeration ---- */
    enum_state s;
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    LOGFONTA q;
    memset(&q, 0, sizeof q);
    q.lfCharSet = DEFAULT_CHARSET;
    int r = EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    CHECK(r == 1 && s.n > 0 && !s.bad, "enumex.all", "r=%d n=%d bad=%d %s", r, s.n, s.bad, s.why);
    char family[LF_FACESIZE];
    strcpy(family, s.first_face);
    int total = s.n;
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    s.stop_after = 2;
    s.ex = 1;
    r = EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    CHECK(r == 0 && s.n == (total >= 2 ? 2 : total), "enumex.stop", "r=%d n=%d", r, s.n);
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    strcpy(s.want_face, family);
    strcpy(q.lfFaceName, family);
    s.ex = 1;
    r = EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    CHECK(r == 1 && s.n > 0 && !s.bad, "enumex.face", "'%s' r=%d n=%d bad=%d %s", family, r, s.n, s.bad, s.why);
    memset(&s, 0, sizeof s);
    s.want_charset = ANSI_CHARSET;
    q.lfCharSet = ANSI_CHARSET;
    s.ex = 1;
    r = EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    CHECK(r == 1 && !s.bad, "enumex.charset", "r=%d n=%d bad=%d %s", r, s.n, s.bad, s.why);
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    strcpy(q.lfFaceName, "No Such Font Face 123");
    q.lfCharSet = DEFAULT_CHARSET;
    s.ex = 1;
    r = EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    CHECK(r == 1 && s.n == 0, "enumex.missing", "r=%d n=%d", r, s.n);
    memset(&s, 0, sizeof s);
    LOGFONTW qw;
    memset(&qw, 0, sizeof qw);
    qw.lfCharSet = DEFAULT_CHARSET;
    r = EnumFontFamiliesExW(scr, &qw, (FONTENUMPROCW)enum_w, (LPARAM)&s, 0);
    CHECK(r == 1 && s.n == total && !s.bad, "enumex.wide", "r=%d n=%d (A %d) bad=%d %s", r, s.n, total, s.bad, s.why);
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    r = EnumFontFamiliesA(scr, NULL, (FONTENUMPROCA)enum_a, (LPARAM)&s);
    CHECK(r == 1 && s.n > 0 && s.n <= total && !s.bad, "enumfamilies.all", "r=%d n=%d bad=%d %s", r, s.n, s.bad, s.why);
    int families = s.n;
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    strcpy(s.want_face, family);
    r = EnumFontFamiliesA(scr, family, (FONTENUMPROCA)enum_a, (LPARAM)&s);
    CHECK(r == 1 && s.n > 0 && !s.bad, "enumfamilies.face", "r=%d n=%d bad=%d %s", r, s.n, s.bad, s.why);
    memset(&s, 0, sizeof s);
    WCHAR wfam[LF_FACESIZE];
    MultiByteToWideChar(CP_ACP, 0, family, -1, wfam, LF_FACESIZE);
    r = EnumFontFamiliesW(scr, wfam, (FONTENUMPROCW)enum_w, (LPARAM)&s);
    CHECK(r == 1 && s.n > 0 && !s.bad, "enumfamilies.wide", "r=%d n=%d bad=%d %s", r, s.n, s.bad, s.why);
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    r = EnumFontsA(scr, NULL, (FONTENUMPROCA)enum_a, (LPARAM)&s);
    CHECK(r == 1 && s.n == families, "enumfonts.all", "r=%d n=%d families %d", r, s.n, families);
    /* an enumerated LOGFONT creates a font that reports it back */
    memset(&s, 0, sizeof s);
    s.want_charset = -1;
    s.stop_after = 1;
    LOGFONTA got;
    memset(&q, 0, sizeof q);
    strcpy(q.lfFaceName, family);
    q.lfCharSet = DEFAULT_CHARSET;
    s.ex = 1;
    EnumFontFamiliesExA(scr, &q, (FONTENUMPROCA)enum_a, (LPARAM)&s, 0);
    HFONT ef = CreateFontIndirectA(&q);
    memset(&got, 0, sizeof got);
    GetObjectA(ef, sizeof got, &got);
    CHECK(!strcmp(got.lfFaceName, family), "enum.createfont", "'%s' vs '%s'", got.lfFaceName, family);
    DeleteObject(ef);
    printf("info: %d fonts enumerated (%d families), first '%s'\n", total, families, family);

    DeleteDC(mem);
    ReleaseDC(NULL, scr);
    printf("done fails=%d\n", fails);
    return fails != 0;
}
