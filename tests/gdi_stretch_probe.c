/* gdi_stretch_probe: stretching blits and DIBs in, checked pixel by pixel.  The expected values
 * are what Wine produces for the same calls (they follow Windows' rules: bounding rectangles of
 * negative sizes, round(k * big / small) partitions, BLACKONWHITE = AND, WHITEONBLACK = OR,
 * COLORONCOLOR = last pixel, HALFTONE = linear interpolation).
 *   StretchBlt (all four stretch modes, enlarge / shrink / mirror, ROP, source clipping),
 *   SetStretchBltMode / GetStretchBltMode, StretchDIBits (8 bpp palette, 32 bpp, row origin),
 *   SetDIBitsToDevice (start scan, bottom-up / top-down), SetDIBits, CreateDIBitmap (CBM_INIT),
 *   DIB formats (1/4/8/16/24/32 bpp, BI_BITFIELDS, RLE8, core header), GetDIBits (query with
 *   biBitCount 0, 1/16/24/32 bpp), LoadBitmap / LoadImage(IMAGE_BITMAP) from a resource and a file.
 * Prints "ok NAME" / "FAIL NAME ..." and "done fails=N".  argv[1]: path of a .bmp file (2x2). */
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

static HDC scr, mem, sdc;

static void clear(HDC dc, COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    RECT rc = {0, 0, 64, 64};
    FillRect(dc, &rc, b);
    DeleteObject(b);
}

/* row y of mem, x0..x0+n-1, compared with the expected COLORREFs */
static int row_is(int x0, int y, int n, const COLORREF *want, char *got, size_t cap)
{
    int ok = 1;
    size_t k = 0;
    got[0] = 0;
    for (int i = 0; i < n; i++) {
        COLORREF c = GetPixel(mem, x0 + i, y);
        if (c != want[i])
            ok = 0;
        if (k + 8 < cap)
            k += (size_t)snprintf(got + k, cap - k, "%06lx ", (unsigned long)c);
    }
    return ok;
}

#define ROW(name, x0, y, ...)                                                                      \
    do {                                                                                           \
        static const COLORREF want_[] = {__VA_ARGS__};                                             \
        char got_[512];                                                                            \
        int n_ = (int)(sizeof want_ / sizeof want_[0]);                                            \
        CHECK(row_is(x0, y, n_, want_, got_, sizeof got_), name, "got %s", got_);                 \
    } while (0)

int main(int argc, char **argv)
{
    scr = GetDC(NULL);
    mem = CreateCompatibleDC(scr);
    sdc = CreateCompatibleDC(scr);
    HBITMAP mb = CreateCompatibleBitmap(scr, 64, 64), sb = CreateCompatibleBitmap(scr, 8, 1);
    SelectObject(mem, mb);
    SelectObject(sdc, sb);
    /* source row: x -> RGB(30x + 1, x odd ? 255 : 0, 7 - x) */
    for (int x = 0; x < 8; x++)
        SetPixel(sdc, x, 0, RGB(x * 30 + 1, (x & 1) ? 255 : 0, 7 - x));

    /* ---- stretch modes ---- */
    CHECK(GetStretchBltMode(mem) == BLACKONWHITE, "stretchmode.default", "%d", GetStretchBltMode(mem));
    CHECK(SetStretchBltMode(mem, COLORONCOLOR) == BLACKONWHITE && GetStretchBltMode(mem) == COLORONCOLOR,
          "stretchmode.set", "%d", GetStretchBltMode(mem));
    CHECK(SetStretchBltMode(mem, 0) == 0 && GetStretchBltMode(mem) == COLORONCOLOR, "stretchmode.invalid", "%d",
          GetStretchBltMode(mem));

    SetStretchBltMode(mem, BLACKONWHITE);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 3, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.blackonwhite.shrink3", 0, 0, 0x040001, 0x000059, 0x000091, 0);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 5, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.blackonwhite.shrink5", 0, 0, 0x060001, 0x05003d, 0x000059, 0x02ff97, 0x000091, 0);
    SetStretchBltMode(mem, WHITEONBLACK);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 3, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.whiteonblack.shrink3", 0, 0, 0x07ff3f, 0x07ff7b, 0x03fff7, 0);
    SetStretchBltMode(mem, COLORONCOLOR);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 3, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.coloroncolor.shrink3", 0, 0, 0x05003d, 0x030079, 0x00ffd3, 0);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 4, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.coloroncolor.shrink4", 0, 0, 0x06ff1f, 0x04ff5b, 0x02ff97, 0x00ffd3, 0);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 13, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.coloroncolor.enlarge13", 0, 0, 0x070001, 0x070001, 0x06ff1f, 0x05003d, 0x05003d, 0x04ff5b,
        0x04ff5b, 0x030079, 0x02ff97, 0x02ff97, 0x0100b5, 0x00ffd3, 0x00ffd3, 0);
    clear(mem, 0);
    StretchBlt(mem, 8, 0, -8, 1, sdc, 0, 0, 8, 1, SRCCOPY); /* covers x 1..8, mirrored */
    ROW("stretch.mirror.dest", 0, 0, 0, 0x00ffd3, 0x0100b5, 0x02ff97, 0x030079, 0x04ff5b, 0x05003d, 0x06ff1f,
        0x070001, 0);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 8, 1, sdc, 7, 0, -8, 1, SRCCOPY);
    ROW("stretch.mirror.source", 0, 0, 0x00ffd3, 0x0100b5, 0x02ff97, 0x030079, 0x04ff5b, 0x05003d, 0x06ff1f,
        0x070001, 0);
    SetStretchBltMode(mem, HALFTONE);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 3, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.halftone.shrink3", 0, 0, 0x070001, 0x04aa51, 0x02aaa1, 0);
    clear(mem, 0);
    StretchBlt(mem, 0, 0, 16, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    ROW("stretch.halftone.enlarge16", 0, 0, 0x070001, 0x078010, 0x06ff1f, 0x06802e, 0x05003d, 0x05804c,
        0x04ff5b, 0x04806a, 0x030079, 0x038088, 0x02ff97, 0x0280a6, 0x0100b5, 0x0180c4, 0x00ffd3, 0x00ffd3);
    SetStretchBltMode(mem, COLORONCOLOR);
    clear(mem, 0);
    StretchBlt(mem, 2, 3, 4, 2, sdc, 2, 0, 2, 1, NOTSRCCOPY);
    ROW("stretch.notsrccopy.row3", 1, 3, 0, 0xfaffc2, 0xfaffc2, 0xfb00a4, 0xfb00a4, 0);
    ROW("stretch.notsrccopy.row4", 1, 4, 0, 0xfaffc2, 0xfaffc2, 0xfb00a4, 0xfb00a4, 0);
    ROW("stretch.notsrccopy.row5", 1, 5, 0, 0, 0, 0, 0, 0);
    clear(mem, 0xffffff);
    StretchBlt(mem, 0, 0, 8, 2, sdc, 4, 0, 8, 1, SRCCOPY); /* half the source is outside the bitmap */
    ROW("stretch.source_clipped.row0", 0, 0, 0x030079, 0x02ff97, 0x0100b5, 0x00ffd3, 0xffffff, 0xffffff);
    ROW("stretch.source_clipped.row1", 0, 1, 0x030079, 0x02ff97, 0x0100b5, 0x00ffd3, 0xffffff, 0xffffff);
    clear(mem, 0x123456);
    StretchBlt(mem, 0, 0, 4, 1, NULL, 0, 0, 0, 0, BLACKNESS); /* no source needed */
    ROW("stretch.blackness", 0, 0, 0, 0, 0, 0, 0x123456);
    /* clip region respected */
    clear(mem, 0);
    HRGN clip = CreateRectRgn(2, 0, 4, 1);
    SelectClipRgn(mem, clip);
    StretchBlt(mem, 0, 0, 8, 1, sdc, 0, 0, 8, 1, SRCCOPY);
    SelectClipRgn(mem, NULL);
    DeleteObject(clip);
    ROW("stretch.clip", 0, 0, 0, 0, 0x05003d, 0x04ff5b, 0, 0);

    /* ---- SetDIBitsToDevice / StretchDIBits / SetDIBits with a 2x6 32 bpp DIB ---- */
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = 2;
    bi.bmiHeader.biHeight = 6;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    uint32_t px[12];
    for (int i = 0; i < 12; i++)
        px[i] = 0x10u * (uint32_t)(i + 1); /* blue 0x10, 0x20, ... : COLORREF 0x100000, 0x200000 ... */
    clear(mem, 0);
    int r = SetDIBitsToDevice(mem, 1, 1, 2, 6, 0, 0, 2, 3, px, &bi, DIB_RGB_COLORS);
    CHECK(r == 3, "sdtd.bottomup.ret", "%d", r);
    { static const COLORREF w[] = {0, 0, 0x500000, 0x300000, 0x100000, 0, 0, 0}; char g[256]; int ok = 1; size_t k = 0;
      for (int y = 0; y < 8; y++) { COLORREF c = GetPixel(mem, 1, y); ok &= c == w[y]; k += (size_t)snprintf(g + k, sizeof g - k, "%06lx ", (unsigned long)c); }
      CHECK(ok, "sdtd.bottomup.startscan", "got %s", g); }
    clear(mem, 0);
    r = SetDIBitsToDevice(mem, 1, 1, 2, 3, 0, 1, 0, 6, px, &bi, DIB_RGB_COLORS);
    CHECK(r == 4, "sdtd.bottomup.ysrc.ret", "%d", r);
    { static const COLORREF w[] = {0, 0x700000, 0x500000, 0x300000, 0}; char g[256]; int ok = 1; size_t k = 0;
      for (int y = 0; y < 5; y++) { COLORREF c = GetPixel(mem, 1, y); ok &= c == w[y]; k += (size_t)snprintf(g + k, sizeof g - k, "%06lx ", (unsigned long)c); }
      CHECK(ok, "sdtd.bottomup.ysrc", "got %s", g); }
    bi.bmiHeader.biHeight = -6;
    clear(mem, 0);
    r = SetDIBitsToDevice(mem, 1, 1, 2, 6, 0, 0, 2, 3, px, &bi, DIB_RGB_COLORS);
    CHECK(r == 3, "sdtd.topdown.ret", "%d", r);
    { static const COLORREF w[] = {0, 0, 0x100000, 0x300000, 0x500000, 0}; char g[256]; int ok = 1; size_t k = 0;
      for (int y = 0; y < 6; y++) { COLORREF c = GetPixel(mem, 1, y); ok &= c == w[y]; k += (size_t)snprintf(g + k, sizeof g - k, "%06lx ", (unsigned long)c); }
      CHECK(ok, "sdtd.topdown.startscan", "got %s", g); }
    bi.bmiHeader.biHeight = 6;
    clear(mem, 0);
    r = StretchDIBits(mem, 1, 1, 2, 2, 0, 1, 2, 2, px, &bi, DIB_RGB_COLORS, SRCCOPY);
    CHECK(r == 6, "stretchdibits.ret", "%d", r);
    CHECK(GetPixel(mem, 1, 1) == 0x500000 && GetPixel(mem, 1, 2) == 0x300000 && GetPixel(mem, 1, 3) == 0,
          "stretchdibits.bottomup_origin", "%06lx %06lx", (unsigned long)GetPixel(mem, 1, 1), (unsigned long)GetPixel(mem, 1, 2));
    clear(mem, 0);
    r = StretchDIBits(mem, 0, 3, 4, -4, 0, 0, 2, 6, px, &bi, DIB_RGB_COLORS, SRCCOPY); /* rows 0..3, flipped, shrunk */
    { static const COLORREF w[] = {0x100000, 0x500000, 0x700000, 0xb00000, 0}; char g[256]; int ok = r == 6; size_t k = 0;
      for (int y = 0; y < 5; y++) { COLORREF c = GetPixel(mem, 0, y); ok &= c == w[y]; k += (size_t)snprintf(g + k, sizeof g - k, "%06lx ", (unsigned long)c); }
      CHECK(ok, "stretchdibits.flip", "r=%d got %s", r, g); }
    HBITMAP b6 = CreateCompatibleBitmap(scr, 2, 6);
    HDC t6 = CreateCompatibleDC(scr);
    SelectObject(t6, b6);
    r = SetDIBits(mem, b6, 1, 2, px, &bi, DIB_RGB_COLORS);
    CHECK(r == 2 && GetPixel(t6, 0, 3) == 0x300000 && GetPixel(t6, 0, 4) == 0x100000 && GetPixel(t6, 0, 2) == 0,
          "setdibits.bottomup", "r=%d %06lx %06lx", r, (unsigned long)GetPixel(t6, 0, 3), (unsigned long)GetPixel(t6, 0, 4));
    bi.bmiHeader.biHeight = -6;
    r = SetDIBits(mem, b6, 1, 2, px, &bi, DIB_RGB_COLORS);
    CHECK(r == 2 && GetPixel(t6, 0, 3) == 0x100000 && GetPixel(t6, 0, 4) == 0x300000, "setdibits.topdown", "r=%d %06lx %06lx",
          r, (unsigned long)GetPixel(t6, 0, 3), (unsigned long)GetPixel(t6, 0, 4));

    /* ---- DIB formats through StretchDIBits (1:1) ---- */
    struct { BITMAPINFOHEADER h; RGBQUAD pal[4]; } b8;
    memset(&b8, 0, sizeof b8);
    b8.h.biSize = sizeof b8.h; b8.h.biWidth = 4; b8.h.biHeight = 2; b8.h.biPlanes = 1; b8.h.biBitCount = 8;
    b8.h.biClrUsed = 4;
    b8.pal[0].rgbRed = 255; b8.pal[1].rgbGreen = 255; b8.pal[2].rgbBlue = 255; b8.pal[3].rgbRed = b8.pal[3].rgbGreen = 128;
    unsigned char pix8[8] = {0, 1, 2, 3, 3, 2, 1, 0};
    clear(mem, 0);
    r = StretchDIBits(mem, 0, 0, 8, 4, 0, 0, 4, 2, pix8, (BITMAPINFO *)&b8, DIB_RGB_COLORS, SRCCOPY);
    CHECK(r == 2, "dib8.ret", "%d", r);
    ROW("dib8.top", 0, 0, 0x008080, 0x008080, 0xff0000, 0xff0000, 0x00ff00, 0x00ff00, 0x0000ff, 0x0000ff);
    ROW("dib8.bottom", 0, 3, 0x0000ff, 0x0000ff, 0x00ff00, 0x00ff00, 0xff0000, 0xff0000, 0x008080, 0x008080);
    /* 1 bpp */
    struct { BITMAPINFOHEADER h; RGBQUAD pal[2]; } b1;
    memset(&b1, 0, sizeof b1);
    b1.h.biSize = sizeof b1.h; b1.h.biWidth = 8; b1.h.biHeight = -1; b1.h.biPlanes = 1; b1.h.biBitCount = 1;
    b1.pal[0].rgbBlue = 0x40; b1.pal[1].rgbRed = 0xff; b1.pal[1].rgbGreen = 0xff; b1.pal[1].rgbBlue = 0xff;
    unsigned char pix1[4] = {0xA5, 0, 0, 0};
    clear(mem, 0);
    SetDIBitsToDevice(mem, 0, 0, 8, 1, 0, 0, 0, 1, pix1, (BITMAPINFO *)&b1, DIB_RGB_COLORS);
    ROW("dib1", 0, 0, 0xffffff, 0x400000, 0xffffff, 0x400000, 0x400000, 0xffffff, 0x400000, 0xffffff);
    /* 4 bpp */
    struct { BITMAPINFOHEADER h; RGBQUAD pal[16]; } b4;
    memset(&b4, 0, sizeof b4);
    b4.h.biSize = sizeof b4.h; b4.h.biWidth = 3; b4.h.biHeight = -1; b4.h.biPlanes = 1; b4.h.biBitCount = 4;
    for (int i = 0; i < 16; i++) b4.pal[i].rgbGreen = (BYTE)(i * 16);
    unsigned char pix4[4] = {0x1F, 0x80, 0, 0};
    clear(mem, 0);
    SetDIBitsToDevice(mem, 0, 0, 3, 1, 0, 0, 0, 1, pix4, (BITMAPINFO *)&b4, DIB_RGB_COLORS);
    ROW("dib4", 0, 0, 0x001000, 0x00f000, 0x008000, 0);
    /* 16 bpp 5-5-5 and 5-6-5 bitfields */
    struct { BITMAPINFOHEADER h; DWORD masks[3]; } b16;
    memset(&b16, 0, sizeof b16);
    b16.h.biSize = sizeof b16.h; b16.h.biWidth = 2; b16.h.biHeight = -1; b16.h.biPlanes = 1; b16.h.biBitCount = 16;
    WORD pix16[2] = {0x7C00, 0x001F};
    clear(mem, 0);
    SetDIBitsToDevice(mem, 0, 0, 2, 1, 0, 0, 0, 1, pix16, (BITMAPINFO *)&b16, DIB_RGB_COLORS);
    ROW("dib16.555", 0, 0, 0x0000ff, 0xff0000);
    b16.h.biCompression = BI_BITFIELDS; b16.masks[0] = 0xF800; b16.masks[1] = 0x07E0; b16.masks[2] = 0x001F;
    WORD pix565[2] = {0x07E0, 0xF800};
    SetDIBitsToDevice(mem, 0, 0, 2, 1, 0, 0, 0, 1, pix565, (BITMAPINFO *)&b16, DIB_RGB_COLORS);
    ROW("dib16.565", 0, 0, 0x00ff00, 0x0000ff);
    /* 24 bpp */
    BITMAPINFO b24;
    memset(&b24, 0, sizeof b24);
    b24.bmiHeader.biSize = sizeof b24.bmiHeader; b24.bmiHeader.biWidth = 2; b24.bmiHeader.biHeight = 1;
    b24.bmiHeader.biPlanes = 1; b24.bmiHeader.biBitCount = 24;
    unsigned char pix24[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0, 0};
    SetDIBitsToDevice(mem, 0, 0, 2, 1, 0, 0, 0, 1, pix24, &b24, DIB_RGB_COLORS);
    ROW("dib24", 0, 0, 0x112233, 0x445566);
    /* RLE8: a run of 2 x index 1, an absolute run (2, 0, 1) padded to a WORD, end of line, end */
    struct { BITMAPINFOHEADER h; RGBQUAD pal[3]; } br;
    memset(&br, 0, sizeof br);
    br.h.biSize = sizeof br.h; br.h.biWidth = 5; br.h.biHeight = 1; br.h.biPlanes = 1; br.h.biBitCount = 8;
    br.h.biCompression = BI_RLE8; br.h.biClrUsed = 3;
    br.pal[0].rgbRed = 0x10; br.pal[1].rgbGreen = 0x20; br.pal[2].rgbBlue = 0x30;
    unsigned char rle[] = {2, 1, 0, 3, 2, 0, 1, 0, 0, 0, 0, 1};
    br.h.biSizeImage = sizeof rle;
    clear(mem, 0xffffff);
    StretchDIBits(mem, 0, 0, 5, 1, 0, 0, 5, 1, rle, (BITMAPINFO *)&br, DIB_RGB_COLORS, SRCCOPY);
    ROW("dib.rle8", 0, 0, 0x002000, 0x002000, 0x300000, 0x000010, 0x002000, 0xffffff);
    /* BITMAPCOREHEADER, 24 bpp */
    struct { BITMAPCOREHEADER h; } bc = {{sizeof(BITMAPCOREHEADER), 1, 1, 1, 24}};
    unsigned char pixc[4] = {0x01, 0x02, 0x03, 0};
    SetDIBitsToDevice(mem, 0, 0, 1, 1, 0, 0, 0, 1, pixc, (BITMAPINFO *)&bc, DIB_RGB_COLORS);
    ROW("dib.coreheader", 0, 0, 0x010203);

    /* ---- CreateDIBitmap ---- */
    bi.bmiHeader.biHeight = -6;
    HBITMAP cdb = CreateDIBitmap(scr, &bi.bmiHeader, CBM_INIT, px, &bi, DIB_RGB_COLORS);
    BITMAP bm;
    memset(&bm, 0, sizeof bm);
    CHECK(cdb && GetObjectA(cdb, sizeof bm, &bm) == sizeof bm && bm.bmWidth == 2 && bm.bmHeight == 6,
          "createdibitmap", "%p %ldx%ld", (void *)cdb, bm.bmWidth, bm.bmHeight);
    SelectObject(t6, cdb);
    CHECK(GetPixel(t6, 0, 0) == 0x100000 && GetPixel(t6, 1, 5) == 0xc00000, "createdibitmap.pixels", "%06lx %06lx",
          (unsigned long)GetPixel(t6, 0, 0), (unsigned long)GetPixel(t6, 1, 5));
    HBITMAP cdb2 = CreateDIBitmap(scr, &bi.bmiHeader, 0, NULL, NULL, 0);
    CHECK(cdb2 != NULL, "createdibitmap.noinit", "%p", (void *)cdb2);

    /* ---- GetDIBits ---- */
    BITMAPINFO q;
    memset(&q, 0, sizeof q);
    q.bmiHeader.biSize = sizeof q.bmiHeader;
    uint32_t rd[12];
    r = GetDIBits(mem, cdb, 0, 6, rd, &q, DIB_RGB_COLORS); /* biBitCount 0: describe only */
    CHECK(r == 6 && q.bmiHeader.biWidth == 2 && q.bmiHeader.biHeight == 6 && q.bmiHeader.biBitCount == 32,
          "getdibits.query_with_bits", "r=%d %ldx%ld bpp=%u", r, q.bmiHeader.biWidth, q.bmiHeader.biHeight, q.bmiHeader.biBitCount);
    q.bmiHeader.biHeight = -6;
    q.bmiHeader.biCompression = BI_RGB;
    memset(rd, 0, sizeof rd);
    r = GetDIBits(mem, cdb, 0, 6, rd, &q, DIB_RGB_COLORS);
    CHECK(r == 6 && rd[0] == 0x10 && rd[11] == 0xc0, "getdibits.32", "r=%d %08lx %08lx", r, (unsigned long)rd[0], (unsigned long)rd[11]);
    q.bmiHeader.biBitCount = 16;
    WORD rd16[2 * 6];
    r = GetDIBits(mem, cdb, 0, 6, rd16, &q, DIB_RGB_COLORS);
    CHECK(r == 6 && rd16[0] == (0x10 >> 3) && rd16[11] == (0xc0 >> 3), "getdibits.16", "r=%d %04x %04x", r, rd16[0], rd16[11]);
    struct { BITMAPINFOHEADER h; RGBQUAD pal[2]; } q1;
    memset(&q1, 0, sizeof q1);
    q1.h.biSize = sizeof q1.h; q1.h.biWidth = 2; q1.h.biHeight = -1; q1.h.biPlanes = 1; q1.h.biBitCount = 1;
    HBITMAP bw = CreateCompatibleBitmap(scr, 2, 1);
    SelectObject(t6, bw);
    SetPixel(t6, 0, 0, RGB(250, 250, 250));
    SetPixel(t6, 1, 0, RGB(10, 0, 0));
    SelectObject(t6, b6);
    DWORD rd1[1] = {0};
    r = GetDIBits(mem, bw, 0, 1, rd1, (BITMAPINFO *)&q1, DIB_RGB_COLORS);
    CHECK(r == 1 && (rd1[0] & 0xC0) == 0x80 && q1.pal[1].rgbRed == 255, "getdibits.1", "r=%d %08lx", r, (unsigned long)rd1[0]);

    /* ---- bitmap resources and files ---- */
    HBITMAP lb = LoadBitmapA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(101));
    memset(&bm, 0, sizeof bm);
    CHECK(lb && GetObjectA(lb, sizeof bm, &bm) && bm.bmWidth == 2 && bm.bmHeight == 2, "loadbitmap.resource",
          "%p %ldx%ld", (void *)lb, bm.bmWidth, bm.bmHeight);
    if (lb) {
        SelectObject(t6, lb);
        CHECK(GetPixel(t6, 0, 0) == RGB(255, 0, 0) && GetPixel(t6, 1, 0) == RGB(0, 255, 0) &&
              GetPixel(t6, 0, 1) == RGB(0, 0, 255) && GetPixel(t6, 1, 1) == RGB(255, 255, 255),
              "loadbitmap.pixels", "%06lx %06lx %06lx %06lx", (unsigned long)GetPixel(t6, 0, 0), (unsigned long)GetPixel(t6, 1, 0),
              (unsigned long)GetPixel(t6, 0, 1), (unsigned long)GetPixel(t6, 1, 1));
        SelectObject(t6, b6);
    }
    HBITMAP lbw = LoadBitmapW(GetModuleHandleA(NULL), L"PICTURE");
    CHECK(lbw != NULL, "loadbitmap.named", "%p", (void *)lbw);
    CHECK(LoadBitmapA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(999)) == NULL, "loadbitmap.missing", "not NULL");
    HBITMAP li = (HBITMAP)LoadImageA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(101), IMAGE_BITMAP, 0, 0, 0);
    CHECK(li != NULL, "loadimage.resource", "%p", (void *)li);
    if (argc > 1) {
        HBITMAP lf = (HBITMAP)LoadImageA(NULL, argv[1], IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE);
        memset(&bm, 0, sizeof bm);
        CHECK(lf && GetObjectA(lf, sizeof bm, &bm) && bm.bmWidth == 2 && bm.bmHeight == 2, "loadimage.file", "%p",
              (void *)lf);
        if (lf) {
            SelectObject(t6, lf);
            CHECK(GetPixel(t6, 1, 1) == RGB(255, 255, 255) && GetPixel(t6, 0, 0) == RGB(255, 0, 0), "loadimage.file.pixels",
                  "%06lx %06lx", (unsigned long)GetPixel(t6, 0, 0), (unsigned long)GetPixel(t6, 1, 1));
            SelectObject(t6, b6);
        }
        DIBSECTION ds;
        HBITMAP ld = (HBITMAP)LoadImageA(NULL, argv[1], IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION);
        CHECK(ld && GetObjectA(ld, sizeof ds, &ds) == sizeof ds && ds.dsBm.bmBits != NULL, "loadimage.dibsection", "%p",
              (void *)ld);
    }

    printf("done fails=%d\n", fails);
    return fails != 0;
}
