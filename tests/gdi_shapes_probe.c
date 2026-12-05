/* gdi_shapes_probe: regions built from shapes, hatched brushes and paths, checked against what
 * Wine produces for the same calls (span lists and pixels).
 *   CreateEllipticRgn(+Indirect), CreateRoundRectRgn, CreatePolygonRgn (ALTERNATE / WINDING),
 *   CreatePolyPolygonRgn, FillRgn / PaintRgn / InvertRgn, CreateHatchBrush (six HS_* patterns,
 *   OPAQUE / TRANSPARENT background, FillRect / Rectangle / PatBlt), Rectangle with a null pen,
 *   BeginPath / EndPath / AbortPath / CloseFigure, recording of MoveToEx / LineTo / Polyline /
 *   Polygon / Rectangle / Ellipse / PolyBezier, GetPath, FlattenPath, PathToRegion, FillPath,
 *   StrokePath, StrokeAndFillPath, SelectClipPath, PolyBezier / PolylineTo drawing.
 * Prints "ok NAME" / "FAIL NAME ..." and "done fails=N". */
#include <windows.h>
#include <stdio.h>
#include <string.h>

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

/* spans of rows y0..y1-1 within x0..x1-1: "a-b,c-d|..." (b exclusive) */
static void spans(HRGN r, int x0, int y0, int x1, int y1, char *out, size_t cap)
{
    size_t k = 0;
    out[0] = 0;
    for (int y = y0; y < y1; y++) {
        int in = 0, start = 0, first = 1;
        if (y > y0 && k + 1 < cap)
            out[k++] = '|';
        for (int x = x0; x <= x1; x++) {
            int p = x < x1 && PtInRegion(r, x, y);
            if (p && !in) {
                start = x;
                in = 1;
            }
            if (!p && in) {
                if (k + 24 < cap)
                    k += (size_t)snprintf(out + k, cap - k, "%s%d-%d", first ? "" : ",", start, x);
                first = 0;
                in = 0;
            }
        }
        out[k] = 0;
    }
}

static void check_rgn(const char *name, HRGN r, int type, RECT box, int x0, int y0, int x1, int y1, const char *want)
{
    char got[4096];
    RECT b;
    int t = GetRgnBox(r, &b);
    spans(r, x0, y0, x1, y1, got, sizeof got);
    CHECK(r && t == type && EqualRect(&b, &box) && !strcmp(got, want), name, "type %d box %ld,%ld,%ld,%ld spans %s", t,
          b.left, b.top, b.right, b.bottom, got);
}

/* pixels of a DC as '#' (== c) / '.' rows joined by '|' */
static void pixmap(HDC dc, int x0, int y0, int x1, int y1, COLORREF c, char *out)
{
    size_t k = 0;
    for (int y = y0; y < y1; y++) {
        if (y > y0)
            out[k++] = '|';
        for (int x = x0; x < x1; x++)
            out[k++] = GetPixel(dc, x, y) == c ? '#' : '.';
    }
    out[k] = 0;
}

static HDC mem;

static void clear(COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    RECT rc = {0, 0, 64, 64};
    FillRect(mem, &rc, b);
    DeleteObject(b);
}

static const BYTE hatch_bits[6][8] = {
    {0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00}, {0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08},
    {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01}, {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80},
    {0x08, 0x08, 0x08, 0xFF, 0x08, 0x08, 0x08, 0x08}, {0x81, 0x42, 0x24, 0x18, 0x18, 0x24, 0x42, 0x81},
};

int main(void)
{
    HDC scr = GetDC(NULL);
    mem = CreateCompatibleDC(scr);
    HBITMAP bmp = CreateCompatibleBitmap(scr, 64, 64);
    SelectObject(mem, bmp);
    char got[4096];

    /* ---- regions ---- */
    check_rgn("rgn.ellipse40", CreateEllipticRgn(0, 0, 40, 40), COMPLEXREGION, (RECT){0, 0, 39, 39}, -1, -1, 41, 41,
              "|15-24|12-27|10-29|9-30|7-32|6-33|5-34|4-35|4-35|3-36|2-37|2-37|1-38|1-38|1-38|0-39|0-39|0-39|0-39|0-39|"
              "0-39|0-39|0-39|0-39|1-38|1-38|1-38|2-37|2-37|3-36|4-35|4-35|5-34|6-33|7-32|9-30|10-29|12-27|15-24||");
    RECT er = {3, 5, 20, 11};
    check_rgn("rgn.ellipse_indirect", CreateEllipticRgnIndirect(&er), COMPLEXREGION, (RECT){3, 5, 19, 10}, 0, 3, 22, 13,
              "||6-16|4-18|3-19|4-18|6-16|||");
    check_rgn("rgn.ellipse_small", CreateEllipticRgn(0, 0, 7, 4), COMPLEXREGION, (RECT){0, 0, 6, 3}, -1, -1, 9, 6,
              "|1-5|0-6|1-5|||");
    check_rgn("rgn.roundrect", CreateRoundRectRgn(0, 0, 20, 12, 8, 6), COMPLEXREGION, (RECT){0, 0, 19, 11}, -1, -1, 22,
              14, "|2-17|1-18|0-19|0-19|0-19|0-19|0-19|0-19|0-19|1-18|2-17|||");
    POINT tri[3] = {{2, 1}, {17, 6}, {5, 13}};
    check_rgn("rgn.polygon_triangle", CreatePolygonRgn(tri, 3, ALTERNATE), COMPLEXREGION, (RECT){3, 2, 17, 13}, 0, 0,
              20, 15, "||3-5|3-8|3-11|3-14|4-17|4-16|4-14|4-12|5-11|5-9|5-7||");
    POINT star[5] = {{10, 0}, {16, 19}, {0, 7}, {20, 7}, {4, 19}};
    check_rgn("rgn.polygon_alternate", CreatePolygonRgn(star, 5, ALTERNATE), COMPLEXREGION, (RECT){0, 1, 20, 19}, 0,
              -1, 21, 21,
              "||10-11|10-11|10-11|9-12|9-12|9-12|0-8,13-20|2-8,13-19|3-8,13-18|4-7,14-16|6-7,14-15||6-8,12-15|6-10,11-15|"
              "6-10,11-15|5-8,12-16|5-7,14-16|5-6,15-16||");
    check_rgn("rgn.polygon_winding", CreatePolygonRgn(star, 5, WINDING), COMPLEXREGION, (RECT){0, 1, 20, 19}, 0, -1,
              21, 21,
              "||10-11|10-11|10-11|9-12|9-12|9-12|0-20|2-19|3-18|4-16|6-15|7-14|6-15|6-15|6-10,11-15|5-8,12-16|5-7,14-16|"
              "5-6,15-16||");
    POINT sq[4] = {{0, 0}, {30, 0}, {30, 30}, {0, 30}};
    check_rgn("rgn.polygon_rect", CreatePolygonRgn(sq, 4, ALTERNATE), SIMPLEREGION, (RECT){0, 0, 30, 30}, 29, 29, 31,
              31, "29-30|");
    POINT two[8] = {{0, 0}, {4, 0}, {4, 2}, {0, 2}, {6, 0}, {9, 0}, {9, 2}, {6, 2}};
    INT cnt[2] = {4, 4};
    check_rgn("rgn.polypolygon", CreatePolyPolygonRgn(two, cnt, 2, ALTERNATE), COMPLEXREGION, (RECT){0, 0, 9, 2}, 0, 0,
              10, 3, "0-4,6-9|0-4,6-9|");
    HRGN ell = CreateEllipticRgn(10, 10, 20, 16);
    clear(0);
    HBRUSH red = CreateSolidBrush(RGB(255, 0, 0));
    CHECK(FillRgn(mem, ell, red), "fillrgn.ret", "FALSE");
    CHECK(GetPixel(mem, 14, 12) == RGB(255, 0, 0) && GetPixel(mem, 10, 10) == 0 && GetPixel(mem, 19, 13) == 0,
          "fillrgn.pixels", "%06lx %06lx", GetPixel(mem, 14, 12), GetPixel(mem, 10, 10));
    CHECK(InvertRgn(mem, ell) && GetPixel(mem, 14, 12) == RGB(0, 255, 255), "invertrgn", "%06lx", GetPixel(mem, 14, 12));
    SelectObject(mem, GetStockObject(GRAY_BRUSH));
    CHECK(PaintRgn(mem, ell) && GetPixel(mem, 14, 12) == RGB(128, 128, 128), "paintrgn", "%06lx", GetPixel(mem, 14, 12));
    SetViewportOrgEx(mem, 20, 0, NULL);
    FillRgn(mem, ell, red);
    SetViewportOrgEx(mem, 0, 0, NULL);
    CHECK(GetPixel(mem, 34, 12) == RGB(255, 0, 0), "fillrgn.viewport_origin", "%06lx", GetPixel(mem, 34, 12));
    SelectObject(mem, GetStockObject(WHITE_BRUSH));
    DeleteObject(ell);

    /* ---- hatched brushes ---- */
    for (int hs = 0; hs < 6; hs++) {
        clear(0);
        HBRUSH br = CreateHatchBrush(hs, RGB(255, 0, 0));
        SetBkColor(mem, RGB(0, 0, 255));
        SetBkMode(mem, OPAQUE);
        RECT r2 = {1, 2, 11, 12};
        FillRect(mem, &r2, br);
        int ok = 1;
        for (int y = 0; y < 13 && ok; y++)
            for (int x = 0; x < 12 && ok; x++) {
                COLORREF want = (x < 1 || x >= 11 || y < 2 || y >= 12) ? 0
                                : (hatch_bits[hs][y & 7] & (0x80 >> (x & 7))) ? RGB(255, 0, 0) : RGB(0, 0, 255);
                if (GetPixel(mem, x, y) != want)
                    ok = 0;
            }
        char name[32];
        snprintf(name, sizeof name, "hatch.fillrect.%d", hs);
        pixmap(mem, 0, 0, 12, 13, RGB(255, 0, 0), got);
        CHECK(ok, name, "%s", got);
        LOGBRUSH lb;
        memset(&lb, 0, sizeof lb);
        snprintf(name, sizeof name, "hatch.logbrush.%d", hs);
        CHECK(GetObjectA(br, sizeof lb, &lb) == sizeof lb && lb.lbStyle == BS_HATCHED && lb.lbHatch == (ULONG_PTR)hs &&
                  lb.lbColor == RGB(255, 0, 0), name, "style %u hatch %lu", lb.lbStyle, (unsigned long)lb.lbHatch);
        DeleteObject(br);
    }
    clear(0);
    HBRUSH cross = CreateHatchBrush(HS_CROSS, RGB(0, 255, 0));
    SelectObject(mem, cross);
    SelectObject(mem, GetStockObject(NULL_PEN));
    SetBkMode(mem, TRANSPARENT);
    Rectangle(mem, 0, 0, 10, 10); /* null pen: the interior is 9x9 */
    pixmap(mem, 0, 0, 11, 11, RGB(0, 255, 0), got);
    CHECK(!strcmp(got, "....#......|....#......|....#......|#########..|....#......|....#......|....#......|....#......|"
                       "....#......|...........|..........."),
          "hatch.transparent_rectangle", "%s", got);
    clear(RGB(10, 10, 10));
    SetBkMode(mem, OPAQUE);
    SetBkColor(mem, RGB(0, 0, 0));
    PatBlt(mem, 0, 0, 8, 8, PATCOPY);
    CHECK(GetPixel(mem, 4, 0) == RGB(0, 255, 0) && GetPixel(mem, 0, 0) == 0 && GetPixel(mem, 0, 3) == RGB(0, 255, 0),
          "hatch.patblt", "%06lx %06lx", GetPixel(mem, 4, 0), GetPixel(mem, 0, 0));
    SelectObject(mem, GetStockObject(WHITE_BRUSH));
    SelectObject(mem, GetStockObject(BLACK_PEN));
    DeleteObject(cross);
    clear(0);
    SelectObject(mem, red);
    SelectObject(mem, GetStockObject(NULL_PEN));
    Rectangle(mem, 2, 2, 6, 6);
    CHECK(GetPixel(mem, 4, 4) == RGB(255, 0, 0) && GetPixel(mem, 5, 4) == 0 && GetPixel(mem, 4, 5) == 0,
          "rectangle.null_pen", "%06lx %06lx", GetPixel(mem, 5, 4), GetPixel(mem, 4, 5));
    SelectObject(mem, GetStockObject(WHITE_BRUSH));
    SelectObject(mem, GetStockObject(BLACK_PEN));

    /* ---- paths ---- */
    POINT pts[64];
    BYTE ty[64];
    int n;
    CHECK(BeginPath(mem), "path.begin", "FALSE");
    Rectangle(mem, 1, 2, 11, 8);
    CHECK(EndPath(mem), "path.end", "FALSE");
    n = GetPath(mem, pts, ty, 64);
    CHECK(n == 4 && pts[0].x == 10 && pts[0].y == 2 && ty[0] == PT_MOVETO && pts[1].x == 1 && pts[2].y == 7 &&
              pts[3].x == 10 && pts[3].y == 7 && ty[3] == (PT_LINETO | PT_CLOSEFIGURE),
          "path.rectangle", "n=%d (%ld,%ld:%x)", n, pts[0].x, pts[0].y, ty[0]);
    CHECK(GetPath(mem, NULL, NULL, 0) == 4, "path.count", "%d", GetPath(mem, NULL, NULL, 0));
    clear(0);
    CHECK(GetPixel(mem, 1, 2) == 0, "path.rectangle_not_drawn", "%06lx", GetPixel(mem, 1, 2));
    BeginPath(mem);
    Ellipse(mem, 0, 0, 20, 10);
    EndPath(mem);
    n = GetPath(mem, pts, ty, 64);
    {
        static const POINT want[12] = {{19, 5}, {19, 2}, {15, 0}, {10, 0}, {4, 0}, {0, 2},
                                       {0, 5},  {0, 7},  {4, 9},  {10, 9}, {15, 9}, {19, 7}};
        int ok = n == 13 && ty[0] == PT_MOVETO && ty[12] == (PT_BEZIERTO | PT_CLOSEFIGURE) && pts[12].x == 19 &&
                 (pts[12].y == 4 || pts[12].y == 5);
        for (int i = 0; i < 12 && ok; i++)
            ok = pts[i].x == want[i].x && pts[i].y == want[i].y && (i == 0 || ty[i] == PT_BEZIERTO);
        CHECK(ok, "path.ellipse", "n=%d", n);
    }
    BeginPath(mem);
    MoveToEx(mem, 0, 0, NULL);
    MoveToEx(mem, 3, 3, NULL);
    LineTo(mem, 5, 5);
    POINT pl[3] = {{1, 1}, {2, 2}, {3, 1}};
    Polyline(mem, pl, 3);
    LineTo(mem, 9, 9);
    Polygon(mem, pl, 3);
    LineTo(mem, 7, 7);
    SetLastError(0);
    n = GetPath(mem, pts, ty, 64);
    CHECK(n == -1 && GetLastError() == ERROR_CAN_NOT_COMPLETE, "path.getpath_open", "n=%d err=%lu", n, GetLastError());
    EndPath(mem);
    n = GetPath(mem, pts, ty, 64);
    {
        static const struct { int x, y, t; } want[12] = {{3, 3, 6}, {5, 5, 2}, {1, 1, 6}, {2, 2, 2}, {3, 1, 2}, {5, 5, 6},
                                                         {9, 9, 2}, {1, 1, 6}, {2, 2, 2}, {3, 1, 3}, {9, 9, 6}, {7, 7, 2}};
        int ok = n == 12;
        for (int i = 0; i < 12 && ok; i++)
            ok = pts[i].x == want[i].x && pts[i].y == want[i].y && ty[i] == want[i].t;
        CHECK(ok, "path.figures", "n=%d", n);
    }
    POINT bz[4] = {{0, 0}, {10, 0}, {10, 10}, {0, 10}};
    BeginPath(mem);
    PolyBezier(mem, bz, 4);
    CHECK(CloseFigure(mem), "path.closefigure", "FALSE");
    EndPath(mem);
    n = GetPath(mem, pts, ty, 64);
    CHECK(n == 4 && ty[0] == PT_MOVETO && ty[1] == PT_BEZIERTO && ty[3] == (PT_BEZIERTO | PT_CLOSEFIGURE) &&
              pts[2].x == 10 && pts[2].y == 10,
          "path.polybezier", "n=%d", n);
    CHECK(FlattenPath(mem), "path.flatten", "FALSE");
    n = GetPath(mem, pts, ty, 64);
    {
        int ok = n >= 4 && ty[0] == PT_MOVETO && pts[n - 1].x == 0 && pts[n - 1].y == 10 &&
                 ty[n - 1] == (PT_LINETO | PT_CLOSEFIGURE);
        for (int i = 1; i < n - 1 && ok; i++)
            ok = ty[i] == PT_LINETO && pts[i].x >= 0 && pts[i].x <= 8 && pts[i].y >= 0 && pts[i].y <= 10;
        CHECK(ok, "path.flattened", "n=%d", n);
    }
    CHECK(AbortPath(mem) && GetPath(mem, NULL, NULL, 0) == -1, "path.abort", "path still there");
    SetLastError(0);
    CHECK(!EndPath(mem) && !CloseFigure(mem) && !StrokePath(mem), "path.no_path", "succeeded");
    BeginPath(mem);
    Rectangle(mem, 2, 2, 12, 9);
    EndPath(mem);
    HRGN pr = PathToRegion(mem);
    check_rgn("path.to_region", pr, SIMPLEREGION, (RECT){2, 2, 11, 8}, 0, 0, 14, 11, "||2-11|2-11|2-11|2-11|2-11|2-11|||");
    CHECK(GetPath(mem, NULL, NULL, 0) == -1, "path.to_region_consumes", "path still there");
    DeleteObject(pr);
    clear(0);
    BeginPath(mem);
    POINT trp[3] = {{1, 1}, {12, 1}, {1, 12}};
    Polygon(mem, trp, 3);
    EndPath(mem);
    CHECK(FillPath(mem), "path.fill.ret", "FALSE");
    pixmap(mem, 0, 0, 14, 14, RGB(255, 255, 255), got);
    CHECK(!strcmp(got, "..............|.###########..|.##########...|.#########....|.########.....|.#######......|"
                       ".######.......|.#####........|.####.........|.###..........|.##...........|.#............|"
                       "..............|.............."),
          "path.fill", "%s", got);
    clear(0);
    SelectObject(mem, GetStockObject(WHITE_PEN));
    BeginPath(mem);
    MoveToEx(mem, 1, 1, NULL);
    LineTo(mem, 8, 1);
    LineTo(mem, 8, 6);
    CloseFigure(mem);
    EndPath(mem);
    CHECK(StrokePath(mem), "path.stroke.ret", "FALSE");
    pixmap(mem, 0, 0, 10, 8, RGB(255, 255, 255), got);
    CHECK(!strcmp(got, "..........|.########.|..##....#.|....#...#.|.....#..#.|......###.|........#.|.........."),
          "path.stroke", "%s", got);
    clear(0);
    BeginPath(mem);
    Rectangle(mem, 1, 1, 9, 7);
    EndPath(mem);
    CHECK(StrokeAndFillPath(mem), "path.strokeandfill.ret", "FALSE");
    pixmap(mem, 0, 0, 11, 9, RGB(255, 255, 255), got);
    CHECK(!strcmp(got, "...........|.########..|.########..|.########..|.########..|.########..|.########..|"
                       "...........|..........."),
          "path.strokeandfill", "%s", got);
    SelectObject(mem, GetStockObject(BLACK_PEN));
    /* SelectClipPath: only the path's interior can be painted afterwards */
    clear(0);
    BeginPath(mem);
    Rectangle(mem, 4, 4, 9, 9);
    EndPath(mem);
    CHECK(SelectClipPath(mem, RGN_COPY), "path.selectclip.ret", "FALSE");
    RECT all = {0, 0, 64, 64};
    FillRect(mem, &all, red);
    SelectClipRgn(mem, NULL); /* GetPixel answers CLR_INVALID outside the clip region */
    CHECK(GetPixel(mem, 4, 4) == RGB(255, 0, 0) && GetPixel(mem, 7, 7) == RGB(255, 0, 0) && GetPixel(mem, 3, 4) == 0 &&
              GetPixel(mem, 8, 8) == 0,
          "path.selectclip", "%06lx %06lx %06lx", GetPixel(mem, 4, 4), GetPixel(mem, 3, 4), GetPixel(mem, 8, 8));
    /* drawing curves and polylines outside a path */
    clear(0);
    SelectObject(mem, GetStockObject(WHITE_PEN));
    POINT bz2[4] = {{2, 2}, {2, 20}, {20, 20}, {20, 2}};
    CHECK(PolyBezier(mem, bz2, 4), "polybezier.draw.ret", "FALSE");
    { /* the curve passes (11, 15.5) at t = 1/2; the chord between the ends stays empty */
        int mid = 0;
        for (int y = 14; y <= 17; y++)
            mid |= GetPixel(mem, 11, y) == RGB(255, 255, 255);
        CHECK(GetPixel(mem, 2, 2) == RGB(255, 255, 255) && mid && GetPixel(mem, 11, 2) == 0 && GetPixel(mem, 11, 10) == 0,
              "polybezier.draw", "%06lx mid %d", GetPixel(mem, 2, 2), mid);
    }
    MoveToEx(mem, 30, 30, NULL);
    POINT plt[2] = {{40, 30}, {40, 40}};
    CHECK(PolylineTo(mem, plt, 2), "polylineto.ret", "FALSE");
    POINT cp;
    MoveToEx(mem, 0, 0, &cp);
    CHECK(GetPixel(mem, 35, 30) == RGB(255, 255, 255) && GetPixel(mem, 40, 35) == RGB(255, 255, 255) && cp.x == 40 &&
              cp.y == 40,
          "polylineto.draw", "%06lx %06lx cur %ld,%ld", GetPixel(mem, 35, 30), GetPixel(mem, 40, 35), cp.x, cp.y);
    SelectObject(mem, GetStockObject(BLACK_PEN));
    DeleteObject(red);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
