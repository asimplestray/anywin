/* anywin GDI regions built from shapes: elliptic, round-rectangle and polygon regions, and the
 * region painting calls (FillRgn, PaintRgn, InvertRgn).
 *
 * The rasterization follows Windows (and Wine, checked pixel for pixel):
 *  - polygons: scan line y takes the edges with min(y0, y1) <= y < max(y0, y1); a span covers
 *    the pixels [ceil(x_left), ceil(x_right)), the spans chosen by ALTERNATE or WINDING.  So a
 *    rectangle polygon (l,t)-(r,b) gives exactly the rectangle [l,r) x [t,b).
 *  - ellipses and round rectangles: the box loses its right column and bottom row, and the
 *    quarter arcs come from Zingl's integer ellipse algorithm (as Wine's CreateRoundRectRgn).
 * Regions are produced directly in the canonical form region.c keeps (rects ordered by top then
 * left, an interval that continues unchanged into the next row extends its rect). */
#include "gdi_int.h"

#define AW_ERROR_INVALID_PARAMETER_87 87

/* ---- canonical region from rows of sorted, disjoint, non-touching spans ------------- */

typedef struct {
    aw_region *g;
    int *open, nopen, *nopen_buf, cap; /* rects that end at the current row, by left edge */
} rgn_builder;

static void rb_init(rgn_builder *b, aw_region *g)
{
    rgn_clear(g);
    b->g = g;
    b->open = b->nopen_buf = NULL;
    b->nopen = b->cap = 0;
}

static void rb_reserve(aw_region *g, int need)
{
    if (need <= g->cap)
        return;
    int nc = g->cap > 0 ? g->cap * 2 : 16;
    while (nc < need)
        nc *= 2;
    RECT *p = realloc(g->r, sizeof *p * (size_t)nc);
    if (!p)
        aw_fatal("gdi: out of memory");
    g->r = p;
    g->cap = nc;
}

/* spans x[2i] .. x[2i+1] of rows [y0, y1); spans must be sorted, non-empty and separated */
static void rb_row(rgn_builder *b, int y0, int y1, const int *x, int nspan)
{
    if (nspan + 1 > b->cap) {
        int nc = nspan + 16;
        b->open = realloc(b->open, sizeof(int) * (size_t)nc);
        b->nopen_buf = realloc(b->nopen_buf, sizeof(int) * (size_t)nc);
        if (!b->open || !b->nopen_buf)
            aw_fatal("gdi: out of memory");
        b->cap = nc;
    }
    aw_region *g = b->g;
    int nnew = 0, j = 0;
    for (int i = 0; i < nspan; i++) {
        int l = x[2 * i], r = x[2 * i + 1];
        while (j < b->nopen && g->r[b->open[j]].left < l)
            j++;
        if (j < b->nopen && g->r[b->open[j]].left == l && g->r[b->open[j]].right == r &&
            g->r[b->open[j]].bottom == y0) {
            g->r[b->open[j]].bottom = y1;
            b->nopen_buf[nnew++] = b->open[j];
            j++;
        } else {
            rb_reserve(g, g->n + 1);
            g->r[g->n] = (RECT){l, y0, r, y1};
            b->nopen_buf[nnew++] = g->n;
            g->n++;
        }
    }
    int *t = b->open;
    b->open = b->nopen_buf;
    b->nopen_buf = t;
    b->nopen = nnew;
}

static void rb_done(rgn_builder *b)
{
    free(b->open);
    free(b->nopen_buf);
}

/* ---- polygons ------------------------------------------------------------------------ */

typedef struct {
    int x0, y0, x1, y1; /* y0 < y1 */
    int dir;            /* +1 downwards in the original order, -1 upwards */
} edge_t;

typedef struct {
    int x, dir;
} cross_t;

static int cmp_cross(const void *a, const void *b)
{
    int x = ((const cross_t *)a)->x, y = ((const cross_t *)b)->x;
    return (x > y) - (x < y);
}

static long long ceil_div(long long n, long long d) /* d > 0 */
{
    long long q = n / d;
    if (n % d != 0 && n > 0)
        q++;
    return q;
}

void gdi_rgn_polygons(aw_region *out, const POINT *pts, const INT *counts, int npoly, int winding)
{
    rgn_clear(out);
    int total = 0;
    for (int i = 0; i < npoly; i++)
        total += counts[i] > 0 ? counts[i] : 0;
    if (total < 2)
        return;
    edge_t *e = malloc(sizeof *e * (size_t)total);
    cross_t *cr = malloc(sizeof *cr * (size_t)total);
    int *xs = malloc(sizeof(int) * (size_t)(2 * total + 2));
    if (!e || !cr || !xs)
        aw_fatal("gdi: out of memory");
    int ne = 0, ymin = 0, ymax = 0, base = 0;
    for (int p = 0; p < npoly; p++) {
        int n = counts[p] > 0 ? counts[p] : 0;
        for (int i = 0; i < n; i++) {
            POINT a = pts[base + i], c = pts[base + (i + 1) % n];
            if (a.y == c.y)
                continue;
            edge_t *g = &e[ne++];
            if (a.y < c.y)
                *g = (edge_t){a.x, a.y, c.x, c.y, 1};
            else
                *g = (edge_t){c.x, c.y, a.x, a.y, -1};
            if (ne == 1 || g->y0 < ymin)
                ymin = g->y0;
            if (ne == 1 || g->y1 > ymax)
                ymax = g->y1;
        }
        base += n;
    }
    rgn_builder b;
    rb_init(&b, out);
    for (int y = ymin; ne && y < ymax; y++) {
        int nc = 0;
        for (int i = 0; i < ne; i++) {
            const edge_t *g = &e[i];
            if (y < g->y0 || y >= g->y1)
                continue;
            long long num = (long long)(y - g->y0) * (g->x1 - g->x0);
            cr[nc].x = (int)(g->x0 + ceil_div(num, g->y1 - g->y0));
            cr[nc].dir = g->dir;
            nc++;
        }
        qsort(cr, (size_t)nc, sizeof *cr, cmp_cross);
        int nx = 0;
        if (!winding) {
            for (int k = 0; k + 1 < nc; k += 2)
                if (cr[k + 1].x > cr[k].x) {
                    xs[nx++] = cr[k].x;
                    xs[nx++] = cr[k + 1].x;
                }
        } else {
            int w = 0, start = 0;
            for (int k = 0; k < nc; k++) {
                int before = w;
                w += cr[k].dir;
                if (before == 0 && w != 0)
                    start = cr[k].x;
                else if (before != 0 && w == 0 && cr[k].x > start) {
                    xs[nx++] = start;
                    xs[nx++] = cr[k].x;
                }
            }
        }
        /* merge touching spans (canonical form) */
        int m = 0;
        for (int k = 0; k < nx; k += 2) {
            if (m && xs[k] <= xs[m - 1]) {
                if (xs[k + 1] > xs[m - 1])
                    xs[m - 1] = xs[k + 1];
            } else {
                xs[m++] = xs[k];
                xs[m++] = xs[k + 1];
            }
        }
        rb_row(&b, y, y + 1, xs, m / 2);
    }
    rb_done(&b);
    free(e);
    free(cr);
    free(xs);
}

/* ---- ellipses and round rectangles ---------------------------------------------------- */

void gdi_rgn_roundrect(aw_region *out, int l, int t, int r, int b, int ew, int eh)
{
    rgn_clear(out);
    if (l > r) {
        int x = l;
        l = r;
        r = x;
    }
    if (t > b) {
        int x = t;
        t = b;
        b = x;
    }
    /* the region is the interior: the right column and bottom row are left out */
    r--;
    b--;
    ew = abs(ew);
    eh = abs(eh);
    if (ew > r - l)
        ew = r - l;
    if (eh > b - t)
        eh = b - t;
    if (ew < 2 || eh < 2) {
        RECT rc = {l, t, r, b};
        rgn_set_rect(out, &rc);
        return;
    }
    int *L = malloc(sizeof(int) * (size_t)(eh + 2)), *R = malloc(sizeof(int) * (size_t)(eh + 2));
    if (!L || !R)
        aw_fatal("gdi: out of memory");
    for (int i = 0; i < eh + 2; i++) {
        L[i] = l;
        R[i] = r;
    }
    /* Alois Zingl's ellipse rasterizer over one quarter, mirrored */
    long long a = ew - 1, bb = eh - 1;
    long long asq = 8 * a * a, bsq = 8 * bb * bb;
    long long dx = 4 * bb * bb * (1 - a), dy = 4 * a * a * (1 + (bb % 2));
    long long err = dx + dy + a * a * (bb % 2);
    int x = 0, y = eh / 2;
    L[y] = l;
    R[y] = r;
    while (x <= ew / 2) {
        long long e2 = 2 * err;
        if (e2 >= dx) {
            x++;
            err += dx += bsq;
        }
        if (e2 <= dy) {
            y++;
            err += dy += asq;
            if (y < eh + 2) {
                L[y] = l + x;
                R[y] = r - x;
            }
        }
    }
    for (int i = 0; i < eh / 2; i++) {
        L[i] = L[bb - i];
        R[i] = R[bb - i];
    }
    rgn_builder rb;
    rb_init(&rb, out);
    for (int i = 0; i < eh; i++) {
        int y0 = i < eh / 2 ? t + i : b - eh + i, y1 = y0 + 1;
        if (i == eh / 2)
            y0 = t + eh / 2; /* the middle row stretches over the straight sides */
        int xs[2] = {L[i], R[i]};
        if (y1 > y0)
            rb_row(&rb, y0, y1, xs, xs[1] > xs[0] ? 1 : 0);
    }
    rb_done(&rb);
    free(L);
    free(R);
}

/* ---- public API ------------------------------------------------------------------------- */

static HRGN rgn_object(gdi_obj **out)
{
    gdi_obj *o = gdi_alloc_obj(GDI_OBJ_REGION);
    rgn_init(&o->u.rgn);
    *out = o;
    return (HRGN)gdi_obj_handle(o);
}

API(gdi32, HRGN, CreateRoundRectRgn, (int l, int t, int r, int b, int ew, int eh))
{
    gdi_obj *o;
    HRGN h = rgn_object(&o);
    gdi_rgn_roundrect(&o->u.rgn, l, t, r, b, ew, eh);
    return h;
}

API(gdi32, HRGN, CreateEllipticRgn, (int l, int t, int r, int b))
{
    gdi_obj *o;
    HRGN h = rgn_object(&o);
    gdi_rgn_roundrect(&o->u.rgn, l, t, r, b, r - l, b - t);
    return h;
}

API(gdi32, HRGN, CreateEllipticRgnIndirect, (const RECT *rc))
{
    if (!rc) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return NULL;
    }
    return __aw_gdi32_CreateEllipticRgn(rc->left, rc->top, rc->right, rc->bottom);
}

API(gdi32, HRGN, CreatePolyPolygonRgn, (const POINT *pts, const INT *counts, int npoly, int mode))
{
    if (!pts || !counts || npoly <= 0 || (mode != ALTERNATE && mode != WINDING)) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return NULL;
    }
    gdi_obj *o;
    HRGN h = rgn_object(&o);
    gdi_rgn_polygons(&o->u.rgn, pts, counts, npoly, mode == WINDING);
    return h;
}

API(gdi32, HRGN, CreatePolygonRgn, (const POINT *pts, int n, int mode))
{
    INT c = n;
    if (n < 0)
        n = 0;
    return __aw_gdi32_CreatePolyPolygonRgn(pts, &c, 1, mode);
}

/* a region (logical coordinates) painted with a brush through the clip region */
static BOOL paint_rgn(HDC hdc, HRGN hrgn, HBRUSH hbr, int use_dc_brush, int invert)
{
    gdi_dc *d = gdi_get_dc(hdc);
    gdi_obj *o = gdi_get(hrgn, GDI_OBJ_REGION);
    if (!d || !o) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    gdi_brush b;
    int rop = R2_COPYPEN;
    if (invert) {
        b = (gdi_brush){0, 0x00FFFFFFu, 0, 0, NULL};
        rop = R2_XORPEN;
    } else {
        int r = gdi_brush_get(d, use_dc_brush ? d->brush : hbr, &b);
        if (r < 0) {
            aw_set_last_error(AW_ERROR_INVALID_HANDLE);
            return FALSE;
        }
        if (r == 0)
            return TRUE;
        if (use_dc_brush)
            rop = d->rop2;
    }
    aw_region g;
    rgn_init(&g);
    rgn_copy(&g, &o->u.rgn);
    rgn_offset(&g, d->vx - d->wx, d->vy - d->wy);
    gdi_fill_rgn_dev(d, &g, &b, rop);
    rgn_free(&g);
    return TRUE;
}

API(gdi32, BOOL, FillRgn, (HDC hdc, HRGN hrgn, HBRUSH hbr)) { return paint_rgn(hdc, hrgn, hbr, 0, 0); }
API(gdi32, BOOL, PaintRgn, (HDC hdc, HRGN hrgn)) { return paint_rgn(hdc, hrgn, NULL, 1, 0); }
API(gdi32, BOOL, InvertRgn, (HDC hdc, HRGN hrgn)) { return paint_rgn(hdc, hrgn, NULL, 0, 1); }
