/* anywin GDI paths: BeginPath / EndPath brackets, the path queries and the operations that
 * consume a path (StrokePath, FillPath, StrokeAndFillPath, PathToRegion, SelectClipPath), plus
 * the curve and polyline calls that record into a path or draw (PolyBezier, PolyBezierTo,
 * PolylineTo).
 *
 * A path is a list of device-space points with PT_* types, as Windows keeps it.  Between
 * BeginPath and EndPath the drawing calls (MoveToEx, LineTo, Polyline, Polygon, Rectangle,
 * Ellipse, PolyBezier...) record into it instead of drawing (the hooks are in gdi.c and
 * gdi_draw.c).  A figure starts with PT_MOVETO; LineTo after MoveToEx, or after a shape that
 * makes its own figure, first records a PT_MOVETO at the current position.  Rectangles and
 * ellipses lose their right column and bottom row (GM_COMPATIBLE), ellipses are four Bezier
 * arcs (13 points).  WidenPath only flattens: pens wider than one pixel are not outlined. */
#include "gdi_int.h"

#define PT_CLOSEFIGURE 1
#define PT_LINETO 2
#define PT_BEZIERTO 4
#define PT_MOVETO 6
#define AW_ERROR_INVALID_PARAMETER_87 87
#define AW_ERROR_CAN_NOT_COMPLETE 1003

enum { PATH_OPEN = 1, PATH_CLOSED = 2 };

struct gdi_path {
    int state;      /* PATH_OPEN while recording, PATH_CLOSED after EndPath */
    int n, cap;
    POINT *pts;     /* device coordinates */
    BYTE *types;    /* PT_* */
    int new_stroke; /* the next line records a PT_MOVETO at the current position first */
};

int gdi_path_recording(const gdi_dc *d) { return d->path && d->path->state == PATH_OPEN; }

void gdi_path_free(gdi_dc *d)
{
    if (!d->path)
        return;
    free(d->path->pts);
    free(d->path->types);
    free(d->path);
    d->path = NULL;
}

static void add_pt(struct gdi_path *p, int x, int y, BYTE type)
{
    if (p->n == p->cap) {
        int nc = p->cap ? p->cap * 2 : 32;
        POINT *np = realloc(p->pts, sizeof *np * (size_t)nc);
        BYTE *nt = realloc(p->types, (size_t)nc);
        if (!np || !nt)
            aw_fatal("gdi: out of memory");
        p->pts = np;
        p->types = nt;
        p->cap = nc;
    }
    p->pts[p->n].x = x;
    p->pts[p->n].y = y;
    p->types[p->n] = type;
    p->n++;
}

static void add_logical(gdi_dc *d, int lx, int ly, BYTE type)
{
    int x, y;
    gdi_map(d, lx, ly, &x, &y);
    add_pt(d->path, x, y, type);
}

/* the current position opens a figure when a line follows a MoveToEx or a closed shape */
static void begin_stroke(gdi_dc *d)
{
    if (d->path->new_stroke) {
        add_logical(d, d->cur_x, d->cur_y, PT_MOVETO);
        d->path->new_stroke = 0;
    }
}

void gdi_path_moveto(gdi_dc *d) { d->path->new_stroke = 1; }

void gdi_path_lineto(gdi_dc *d, int x, int y)
{
    begin_stroke(d);
    add_logical(d, x, y, PT_LINETO);
}

void gdi_path_poly(gdi_dc *d, const POINT *pts, int n, int closed)
{
    if (n < 1)
        return;
    add_logical(d, pts[0].x, pts[0].y, PT_MOVETO);
    for (int i = 1; i < n; i++)
        add_logical(d, pts[i].x, pts[i].y, PT_LINETO);
    if (closed)
        d->path->types[d->path->n - 1] |= PT_CLOSEFIGURE;
    d->path->new_stroke = 1;
}

/* device box of a shape: normalized, right column and bottom row excluded; 0 when empty */
static int shape_box(gdi_dc *d, int l, int t, int r, int b, RECT *out)
{
    RECT dr;
    gdi_map_rect(d, &(RECT){l, t, r, b}, &dr);
    if (dr.left > dr.right) {
        int x = dr.left;
        dr.left = dr.right;
        dr.right = x;
    }
    if (dr.top > dr.bottom) {
        int x = dr.top;
        dr.top = dr.bottom;
        dr.bottom = x;
    }
    if (dr.left == dr.right || dr.top == dr.bottom)
        return 0;
    dr.right--;
    dr.bottom--;
    *out = dr;
    return 1;
}

void gdi_path_rect(gdi_dc *d, int l, int t, int r, int b)
{
    RECT q;
    if (!shape_box(d, l, t, r, b, &q))
        return;
    struct gdi_path *p = d->path;
    add_pt(p, q.right, q.top, PT_MOVETO);
    add_pt(p, q.left, q.top, PT_LINETO);
    add_pt(p, q.left, q.bottom, PT_LINETO);
    add_pt(p, q.right, q.bottom, PT_LINETO | PT_CLOSEFIGURE);
    p->new_stroke = 1;
}

static int round_i(double v) /* floor(v + 0.5) without libm */
{
    double f = v + 0.5;
    int i = (int)f;
    return (double)i > f ? i - 1 : i;
}

void gdi_path_ellipse(gdi_dc *d, int l, int t, int r, int b)
{
    RECT q;
    if (!shape_box(d, l, t, r, b, &q))
        return;
    const double k = 0.5522847498307936; /* 4/3 (sqrt 2 - 1): quarter circle as one Bezier */
    double cx = (q.left + q.right) / 2.0, cy = (q.top + q.bottom) / 2.0;
    double rx = (q.right - q.left) / 2.0, ry = (q.bottom - q.top) / 2.0;
    double pts[13][2] = {
        {q.right, cy},
        {q.right, cy - k * ry}, {cx + k * rx, q.top}, {cx, q.top},
        {cx - k * rx, q.top}, {q.left, cy - k * ry}, {q.left, cy},
        {q.left, cy + k * ry}, {cx - k * rx, q.bottom}, {cx, q.bottom},
        {cx + k * rx, q.bottom}, {q.right, cy + k * ry}, {q.right, cy},
    };
    struct gdi_path *p = d->path;
    for (int i = 0; i < 13; i++)
        add_pt(p, round_i(pts[i][0]), round_i(pts[i][1]), i == 0 ? PT_MOVETO : i == 12 ? PT_BEZIERTO | PT_CLOSEFIGURE : PT_BEZIERTO);
    p->new_stroke = 1;
}

/* ---- Bezier flattening ------------------------------------------------------------------ */

typedef struct {
    POINT *p;
    int n, cap;
} ptbuf;

static void pb_add(ptbuf *b, int x, int y)
{
    if (b->n && b->p[b->n - 1].x == x && b->p[b->n - 1].y == y)
        return;
    if (b->n == b->cap) {
        int nc = b->cap ? b->cap * 2 : 64;
        POINT *np = realloc(b->p, sizeof *np * (size_t)nc);
        if (!np)
            aw_fatal("gdi: out of memory");
        b->p = np;
        b->cap = nc;
    }
    b->p[b->n].x = x;
    b->p[b->n].y = y;
    b->n++;
}

/* points after p0 of the cubic p0..p3 (doubles), until the control polygon is within 1/4 px */
static void bez_flatten(ptbuf *b, double x0, double y0, double x1, double y1, double x2, double y2, double x3,
                        double y3, int depth)
{
    double ux = 3 * x1 - 2 * x0 - x3, uy = 3 * y1 - 2 * y0 - y3;
    double vx = 3 * x2 - 2 * x3 - x0, vy = 3 * y2 - 2 * y3 - y0;
    ux *= ux, uy *= uy, vx *= vx, vy *= vy;
    if (ux < vx)
        ux = vx;
    if (uy < vy)
        uy = vy;
    if (depth >= 16 || ux + uy <= 16 * 0.25 * 0.25) { /* Roger Willcocks' flatness bound */
        pb_add(b, round_i(x3), round_i(y3));
        return;
    }
    double ax = (x0 + x1) / 2, ay = (y0 + y1) / 2, bx = (x1 + x2) / 2, by = (y1 + y2) / 2;
    double cx = (x2 + x3) / 2, cy = (y2 + y3) / 2, dx = (ax + bx) / 2, dy = (ay + by) / 2;
    double ex = (bx + cx) / 2, ey = (by + cy) / 2, fx = (dx + ex) / 2, fy = (dy + ey) / 2;
    bez_flatten(b, x0, y0, ax, ay, dx, dy, fx, fy, depth + 1);
    bez_flatten(b, fx, fy, ex, ey, cx, cy, x3, y3, depth + 1);
}

static void bez_points(ptbuf *b, POINT p0, POINT p1, POINT p2, POINT p3)
{
    bez_flatten(b, p0.x, p0.y, p1.x, p1.y, p2.x, p2.y, p3.x, p3.y, 0);
}

/* the path with every Bezier run replaced by lines (types keep their close flags) */
static void flatten(const struct gdi_path *src, struct gdi_path *dst)
{
    memset(dst, 0, sizeof *dst);
    dst->state = src->state;
    for (int i = 0; i < src->n; i++) {
        BYTE t = src->types[i];
        if ((t & ~PT_CLOSEFIGURE) == PT_BEZIERTO && i > 0 && i + 2 < src->n) {
            ptbuf b = {0};
            BYTE last = src->types[i + 2];
            bez_points(&b, src->pts[i - 1], src->pts[i], src->pts[i + 1], src->pts[i + 2]);
            for (int k = 0; k < b.n; k++)
                add_pt(dst, b.p[k].x, b.p[k].y, k + 1 == b.n ? (BYTE)(PT_LINETO | (last & PT_CLOSEFIGURE)) : PT_LINETO);
            if (!b.n) /* degenerate curve: keep the end point so the figure's flags survive */
                add_pt(dst, src->pts[i + 2].x, src->pts[i + 2].y, (BYTE)(PT_LINETO | (last & PT_CLOSEFIGURE)));
            free(b.p);
            i += 2;
        } else {
            add_pt(dst, src->pts[i].x, src->pts[i].y, (t & ~PT_CLOSEFIGURE) == PT_BEZIERTO ? (BYTE)(PT_LINETO | (t & PT_CLOSEFIGURE)) : t);
        }
    }
}

/* figures of a flat path: start index and length of each, and whether it is closed */
typedef struct {
    int start, n, closed;
} figure_t;

static int figures(const struct gdi_path *p, figure_t **out)
{
    figure_t *f = malloc(sizeof *f * (size_t)(p->n + 1));
    if (!f)
        aw_fatal("gdi: out of memory");
    int nf = 0;
    for (int i = 0; i < p->n; i++) {
        if ((p->types[i] & ~PT_CLOSEFIGURE) == PT_MOVETO || nf == 0) {
            f[nf].start = i;
            f[nf].n = 0;
            f[nf].closed = 0;
            nf++;
        }
        f[nf - 1].n++;
        if (p->types[i] & PT_CLOSEFIGURE)
            f[nf - 1].closed = 1;
    }
    *out = f;
    return nf;
}

static void path_region(const struct gdi_path *flat, int winding, aw_region *g)
{
    figure_t *f;
    int nf = figures(flat, &f);
    INT *counts = malloc(sizeof(INT) * (size_t)(nf + 1));
    if (!counts)
        aw_fatal("gdi: out of memory");
    for (int i = 0; i < nf; i++)
        counts[i] = f[i].n;
    /* the figures are contiguous in the point array, so the counts index it directly */
    gdi_rgn_polygons(g, flat->pts, counts, nf, winding);
    free(counts);
    free(f);
}

static void free_flat(struct gdi_path *p)
{
    free(p->pts);
    free(p->types);
}

/* the DC and its closed path, or NULL with ERROR_CAN_NOT_COMPLETE (no path / still open) */
static gdi_dc *closed_path_dc(HDC hdc)
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return NULL;
    }
    if (!d->path || d->path->state != PATH_CLOSED) {
        aw_set_last_error(AW_ERROR_CAN_NOT_COMPLETE);
        return NULL;
    }
    return d;
}

/* ---- public API: brackets and queries ----------------------------------------------------- */

API(gdi32, BOOL, BeginPath, (HDC hdc))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    gdi_path_free(d);
    d->path = calloc(1, sizeof *d->path);
    if (!d->path)
        aw_fatal("gdi: out of memory");
    d->path->state = PATH_OPEN;
    d->path->new_stroke = 1;
    return TRUE;
}

API(gdi32, BOOL, EndPath, (HDC hdc))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!gdi_path_recording(d))
        return FALSE;
    d->path->state = PATH_CLOSED;
    return TRUE;
}

API(gdi32, BOOL, AbortPath, (HDC hdc))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    gdi_path_free(d);
    return TRUE;
}

API(gdi32, BOOL, CloseFigure, (HDC hdc))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!gdi_path_recording(d)) {
        aw_set_last_error(AW_ERROR_CAN_NOT_COMPLETE);
        return FALSE;
    }
    struct gdi_path *p = d->path;
    if (p->n)
        p->types[p->n - 1] |= PT_CLOSEFIGURE;
    p->new_stroke = 1;
    return TRUE;
}

API(gdi32, int, GetPath, (HDC hdc, POINT *pts, BYTE *types, int n))
{
    gdi_dc *d = closed_path_dc(hdc);
    if (!d)
        return -1;
    struct gdi_path *p = d->path;
    if (n == 0)
        return p->n;
    if (n < p->n || !pts || !types) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return -1;
    }
    for (int i = 0; i < p->n; i++) {
        gdi_unmap(d, p->pts[i].x, p->pts[i].y, (int *)&pts[i].x, (int *)&pts[i].y);
        types[i] = p->types[i];
    }
    return p->n;
}

API(gdi32, BOOL, FlattenPath, (HDC hdc))
{
    gdi_dc *d = closed_path_dc(hdc);
    if (!d)
        return FALSE;
    struct gdi_path flat;
    flatten(d->path, &flat);
    free_flat(d->path);
    *d->path = flat;
    return TRUE;
}

/* the outline of the stroked path is not computed: the path is flattened, which is the outline
 * of a one-pixel pen */
API(gdi32, BOOL, WidenPath, (HDC hdc)) { return __aw_gdi32_FlattenPath(hdc); }

/* ---- public API: consuming the path ---------------------------------------------------------- */

static void stroke(gdi_dc *d, const struct gdi_path *flat)
{
    figure_t *f;
    int nf = figures(flat, &f);
    for (int i = 0; i < nf; i++)
        gdi_stroke_dev(d, flat->pts + f[i].start, f[i].n, f[i].closed);
    free(f);
}

static void fill(gdi_dc *d, const struct gdi_path *flat)
{
    gdi_brush b;
    if (gdi_brush_get(d, d->brush, &b) != 1)
        return;
    aw_region g;
    rgn_init(&g);
    path_region(flat, d->poly_fill == WINDING, &g);
    gdi_fill_rgn_dev(d, &g, &b, d->rop2);
    rgn_free(&g);
}

static BOOL consume(HDC hdc, int do_fill, int do_stroke)
{
    gdi_dc *d = closed_path_dc(hdc);
    if (!d)
        return FALSE;
    struct gdi_path flat;
    flatten(d->path, &flat);
    if (do_fill)
        fill(d, &flat);
    if (do_stroke)
        stroke(d, &flat);
    free_flat(&flat);
    gdi_path_free(d);
    return TRUE;
}

API(gdi32, BOOL, StrokePath, (HDC hdc)) { return consume(hdc, 0, 1); }
API(gdi32, BOOL, FillPath, (HDC hdc)) { return consume(hdc, 1, 0); }
API(gdi32, BOOL, StrokeAndFillPath, (HDC hdc)) { return consume(hdc, 1, 1); }

/* the path's interior as a region, in device coordinates (as Windows returns it) */
API(gdi32, HRGN, PathToRegion, (HDC hdc))
{
    gdi_dc *d = closed_path_dc(hdc);
    if (!d)
        return NULL;
    struct gdi_path flat;
    flatten(d->path, &flat);
    gdi_obj *o = gdi_alloc_obj(GDI_OBJ_REGION);
    rgn_init(&o->u.rgn);
    path_region(&flat, d->poly_fill == WINDING, &o->u.rgn);
    free_flat(&flat);
    gdi_path_free(d);
    return (HRGN)gdi_obj_handle(o);
}

API(gdi32, BOOL, SelectClipPath, (HDC hdc, int mode))
{
    gdi_dc *d = closed_path_dc(hdc);
    if (!d)
        return FALSE;
    if (mode < RGN_AND || mode > RGN_COPY) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return FALSE;
    }
    struct gdi_path flat;
    flatten(d->path, &flat);
    aw_region g, t;
    rgn_init(&g);
    rgn_init(&t);
    path_region(&flat, d->poly_fill == WINDING, &g);
    switch (mode) {
    case RGN_AND:
        rgn_intersect(&d->clip, &g);
        break;
    case RGN_OR:
        rgn_union(&d->clip, &g);
        break;
    case RGN_DIFF:
        rgn_subtract(&d->clip, &g);
        break;
    case RGN_XOR:
        rgn_copy(&t, &g);
        rgn_subtract(&t, &d->clip);
        rgn_subtract(&d->clip, &g);
        rgn_union(&d->clip, &t);
        break;
    default: /* RGN_COPY */
        rgn_copy(&d->clip, &g);
        break;
    }
    rgn_intersect(&d->clip, &d->vis);
    gdi_clip_update(d);
    rgn_free(&g);
    rgn_free(&t);
    free_flat(&flat);
    gdi_path_free(d);
    return TRUE;
}

/* ---- curves and polylines from the current position ------------------------------------------ */

/* logical points of the flattened curves pts[0..n) (n = 3k + 1), the first point included */
static int flatten_logical(const POINT *pts, int n, ptbuf *b)
{
    pb_add(b, pts[0].x, pts[0].y);
    for (int i = 1; i + 2 < n; i += 3)
        bez_points(b, pts[i - 1], pts[i], pts[i + 1], pts[i + 2]);
    return b->n;
}

API(gdi32, BOOL, PolyBezier, (HDC hdc, const POINT *pts, DWORD n))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d || !pts || n < 4 || (n - 1) % 3) {
        aw_set_last_error(d ? AW_ERROR_INVALID_PARAMETER_87 : AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (gdi_path_recording(d)) {
        add_logical(d, pts[0].x, pts[0].y, PT_MOVETO);
        for (DWORD i = 1; i < n; i++)
            add_logical(d, pts[i].x, pts[i].y, PT_BEZIERTO);
        d->path->new_stroke = 1;
        return TRUE;
    }
    ptbuf b = {0};
    flatten_logical(pts, (int)n, &b);
    if (b.n == 1)
        pb_add(&b, b.p[0].x + 1, b.p[0].y); /* a one-point curve still marks its pixel */
    BOOL r = __aw_gdi32_Polyline(hdc, b.p, b.n);
    free(b.p);
    return r;
}

API(gdi32, BOOL, PolyBezierTo, (HDC hdc, const POINT *pts, DWORD n))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d || !pts || n < 3 || n % 3) {
        aw_set_last_error(d ? AW_ERROR_INVALID_PARAMETER_87 : AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (gdi_path_recording(d)) {
        begin_stroke(d);
        for (DWORD i = 0; i < n; i++)
            add_logical(d, pts[i].x, pts[i].y, PT_BEZIERTO);
    } else {
        POINT *all = malloc(sizeof *all * (size_t)(n + 1));
        if (!all)
            aw_fatal("gdi: out of memory");
        all[0].x = d->cur_x;
        all[0].y = d->cur_y;
        memcpy(all + 1, pts, sizeof *pts * n);
        ptbuf b = {0};
        flatten_logical(all, (int)n + 1, &b);
        for (int i = 1; i < b.n; i++)
            __aw_gdi32_LineTo(hdc, b.p[i].x, b.p[i].y);
        free(b.p);
        free(all);
    }
    d->cur_x = pts[n - 1].x;
    d->cur_y = pts[n - 1].y;
    return TRUE;
}

API(gdi32, BOOL, PolylineTo, (HDC hdc, const POINT *pts, DWORD n))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d || !pts) {
        aw_set_last_error(d ? AW_ERROR_INVALID_PARAMETER_87 : AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    for (DWORD i = 0; i < n; i++)
        __aw_gdi32_LineTo(hdc, pts[i].x, pts[i].y); /* records into an open path itself */
    return TRUE;
}
