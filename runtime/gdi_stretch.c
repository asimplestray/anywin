/* anywin GDI stretching blits: StretchBlt, SetStretchBltMode / GetStretchBltMode, and the
 * stretch core the DIB calls (StretchDIBits, SetDIBitsToDevice in gdi_dib.c) share.
 *
 * Geometry follows Windows: a rectangle with a negative width or height covers
 * [x + w + 1, x + 1) and the image is mirrored on an axis when the source and destination signs
 * differ.  Scaling partitions the larger side among the pixels of the smaller one with
 * boundaries at round(k * big / small), so every source pixel shows up when enlarging.  When
 * shrinking, the stretch mode decides how the pixels that fall on one destination pixel mix:
 * BLACKONWHITE ANDs them, WHITEONBLACK ORs them, COLORONCOLOR keeps the last one.  HALFTONE
 * interpolates linearly at source position k * src / dst on both axes.  (All four checked pixel
 * for pixel against Wine.)  Source pixels outside the source surface leave the destination
 * pixel untouched. */
#include "gdi_int.h"

#define AW_ERROR_INVALID_PARAMETER_87 87
enum { MODE_BLACKONWHITE = 1, MODE_WHITEONBLACK = 2, MODE_COLORONCOLOR = 3, MODE_HALFTONE = 4 };

/* the Windows bounding rectangle of (x, w): start and positive extent */
static void bound(int x, int w, int *start, int *len)
{
    if (w < 0) {
        *start = x + w + 1;
        *len = -w;
    } else {
        *start = x;
        *len = w;
    }
}

/* round(a / b) for a >= 0, b > 0, halves up */
static int rdiv(long long a, long long b) { return (int)((2 * a + b) / (2 * b)); }

/* per destination index: first source index and the number that mix into it (>= 1);
 * mirrored maps read the source from its far end */
static void axis_map(int dn, int sn, int mirror, int *first, int *count)
{
    if (dn >= sn) {
        for (int s = 0; s < sn; s++) {
            int a = rdiv((long long)s * dn, sn), b = rdiv((long long)(s + 1) * dn, sn);
            for (int j = a; j < b && j < dn; j++) {
                first[j] = s;
                count[j] = 1;
            }
        }
    } else {
        for (int j = 0; j < dn; j++) {
            int a = rdiv((long long)j * sn, dn), b = rdiv((long long)(j + 1) * sn, dn);
            first[j] = a;
            count[j] = b > a ? b - a : 1;
        }
    }
    if (mirror)
        for (int j = 0; j < dn; j++)
            first[j] = sn - first[j] - count[j];
}

/* HALFTONE: 16.16 source position j * sn / dn per destination index (mirrored from the end) */
static void axis_lerp(int dn, int sn, int mirror, int *pos)
{
    for (int j = 0; j < dn; j++) {
        long long p = ((long long)j * sn << 16) / dn;
        if (mirror) /* read the source from its far end */
            p = ((long long)(sn - 1) << 16) - p < 0 ? 0 : ((long long)(sn - 1) << 16) - p;
        pos[j] = (int)p;
    }
}

static uint32_t lerp_px(uint32_t a, uint32_t b, uint32_t f) /* f in 0..65536 */
{
    uint32_t r = 0;
    for (int sh = 0; sh < 24; sh += 8) {
        int ca = (int)((a >> sh) & 0xFF), cb = (int)((b >> sh) & 0xFF);
        int c = ca + (int)(((long long)(cb - ca) * f + 32768) >> 16);
        r |= (uint32_t)(c & 0xFF) << sh;
    }
    return r;
}

static int rop3_uses_pat(uint32_t rop3) { return ((rop3 >> 4) & 0x0F) != (rop3 & 0x0F); }

void gdi_stretch_dev(gdi_dc *d, int x, int y, int w, int h, const aw_surface *src, int sx, int sy, int sw, int sh,
                     uint32_t rop3, int mode)
{
    int dl, dt, dw, dh, sl, st, sW, sH;
    bound(x, w, &dl, &dw);
    bound(y, h, &dt, &dh);
    bound(sx, sw, &sl, &sW);
    bound(sy, sh, &st, &sH);
    if (!dw || !dh || !sW || !sH || !src || !d->surf)
        return;
    int mirror_x = (w < 0) != (sw < 0), mirror_y = (h < 0) != (sh < 0);
    RECT dr = {dl, dt, dl + dw, dt + dh};
    RECT srf = {0, 0, d->surf->w, d->surf->h};
    RECT c = dr;
    if (c.left < d->cb.left) c.left = d->cb.left;
    if (c.top < d->cb.top) c.top = d->cb.top;
    if (c.right > d->cb.right) c.right = d->cb.right;
    if (c.bottom > d->cb.bottom) c.bottom = d->cb.bottom;
    if (c.left < srf.left) c.left = srf.left;
    if (c.top < srf.top) c.top = srf.top;
    if (c.right > srf.right) c.right = srf.right;
    if (c.bottom > srf.bottom) c.bottom = srf.bottom;
    if (c.left >= c.right || c.top >= c.bottom)
        return;

    /* drawing onto its own source: read from a copy of the source rectangle */
    aw_surface *tmp = NULL;
    if (src == d->surf) {
        tmp = surface_new(sW, sH);
        for (int j = 0; j < sH; j++)
            for (int i = 0; i < sW; i++) {
                int px = sl + i, py = st + j;
                tmp->px[(size_t)j * (size_t)sW + (size_t)i] =
                    (unsigned)px < (unsigned)src->w && (unsigned)py < (unsigned)src->h ? surface_row(src, py)[px] : 0;
            }
        src = tmp;
        sl = st = 0;
    }

    int halftone = mode == MODE_HALFTONE;
    int *xf = malloc(sizeof(int) * (size_t)dw * 2), *yf = malloc(sizeof(int) * (size_t)dh * 2);
    if (!xf || !yf)
        aw_fatal("gdi: out of memory");
    int *xc = xf + dw, *yc = yf + dh;
    if (halftone) {
        axis_lerp(dw, sW, mirror_x, xf);
        axis_lerp(dh, sH, mirror_y, yf);
    } else {
        axis_map(dw, sW, mirror_x, xf, xc);
        axis_map(dh, sH, mirror_y, yf, yc);
        if (mode != MODE_BLACKONWHITE && mode != MODE_WHITEONBLACK) {
            /* COLORONCOLOR: the last (in source order, mirrored or not) of the source pixels
             * that fall on a destination pixel */
            for (int i = 0; i < dw; i++) {
                xf[i] += xc[i] - 1;
                xc[i] = 1;
            }
            for (int j = 0; j < dh; j++) {
                yf[j] += yc[j] - 1;
                yc[j] = 1;
            }
        }
    }
    int and_mix = mode == MODE_BLACKONWHITE;
    gdi_brush pb = {0, 0, 0, 0, NULL};
    int use_pat = rop3_uses_pat(rop3);
    if (use_pat && gdi_brush_get(d, d->brush, &pb) != 1)
        pb = (gdi_brush){0, 0, 0, 0, NULL};
    int sw_ = src->w, sh_ = src->h;

    for (int k = 0; k < d->clip.n; k++) {
        RECT q = d->clip.r[k];
        if (q.left < c.left) q.left = c.left;
        if (q.top < c.top) q.top = c.top;
        if (q.right > c.right) q.right = c.right;
        if (q.bottom > c.bottom) q.bottom = c.bottom;
        for (int yy = q.top; yy < q.bottom; yy++) {
            int j = yy - dt;
            uint32_t *row = surface_row(d->surf, yy);
            for (int xx = q.left; xx < q.right; xx++) {
                int i = xx - dl;
                uint32_t s;
                if (halftone) {
                    int px = sl + (xf[i] >> 16), py = st + (yf[j] >> 16);
                    if ((unsigned)px >= (unsigned)sw_ || (unsigned)py >= (unsigned)sh_)
                        continue;
                    int px1 = px + 1 < sl + sW && px + 1 < sw_ ? px + 1 : px;
                    int py1 = py + 1 < st + sH && py + 1 < sh_ ? py + 1 : py;
                    uint32_t fx = (uint32_t)(xf[i] & 0xFFFF), fy = (uint32_t)(yf[j] & 0xFFFF);
                    const uint32_t *r0 = surface_row(src, py), *r1 = surface_row(src, py1);
                    uint32_t top = lerp_px(r0[px] & 0x00FFFFFFu, r0[px1] & 0x00FFFFFFu, fx);
                    uint32_t bot = lerp_px(r1[px] & 0x00FFFFFFu, r1[px1] & 0x00FFFFFFu, fx);
                    s = lerp_px(top, bot, fy);
                } else if (xc[i] == 1 && yc[j] == 1) {
                    int px = sl + xf[i], py = st + yf[j];
                    if ((unsigned)px >= (unsigned)sw_ || (unsigned)py >= (unsigned)sh_)
                        continue;
                    s = surface_row(src, py)[px] & 0x00FFFFFFu;
                } else {
                    uint32_t acc = and_mix ? 0x00FFFFFFu : 0;
                    int any = 0;
                    for (int b = 0; b < yc[j]; b++) {
                        int py = st + yf[j] + b;
                        if ((unsigned)py >= (unsigned)sh_)
                            continue;
                        const uint32_t *sr = surface_row(src, py);
                        for (int a = 0; a < xc[i]; a++) {
                            int px = sl + xf[i] + a;
                            if ((unsigned)px >= (unsigned)sw_)
                                continue;
                            acc = and_mix ? acc & sr[px] : acc | sr[px];
                            any = 1;
                        }
                    }
                    if (!any)
                        continue;
                    s = acc & 0x00FFFFFFu;
                }
                if (rop3 == 0xCC) {
                    row[xx] = s;
                    continue;
                }
                uint32_t p = pb.fg;
                if (use_pat && pb.hatched && !gdi_brush_at(&pb, xx, yy, &p))
                    continue; /* transparent hatch background */
                row[xx] = gdi_rop3(rop3, p, s, row[xx]);
            }
        }
    }
    gdi_mark(d, &c);
    free(xf);
    free(yf);
    surface_free(tmp);
}

/* ---- public API ----------------------------------------------------------------------------- */

API(gdi32, int, SetStretchBltMode, (HDC hdc, int mode))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return 0;
    }
    if (mode < MODE_BLACKONWHITE || mode > MODE_HALFTONE) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return 0;
    }
    int old = d->stretch_mode;
    d->stretch_mode = mode;
    return old;
}

API(gdi32, int, GetStretchBltMode, (HDC hdc))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return 0;
    }
    return d->stretch_mode;
}

extern BOOL WINAPI __aw_gdi32_PatBlt(HDC, int, int, int, int, DWORD);

API(gdi32, BOOL, StretchBlt,
    (HDC hdc, int x, int y, int w, int h, HDC hsrc, int sx, int sy, int sw, int sh, DWORD rop))
{
    gdi_dc *d = gdi_get_dc(hdc);
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    uint32_t rop3 = (rop >> 16) & 0xFF;
    if (((rop3 >> 2) & 0x33) == (rop3 & 0x33)) { /* the raster op ignores the source */
        int l, t, bw, bh;
        bound(x, w, &l, &bw);
        bound(y, h, &t, &bh);
        return __aw_gdi32_PatBlt(hdc, l, t, bw, bh, rop);
    }
    gdi_dc *s = hsrc ? gdi_get_dc(hsrc) : NULL;
    if (!s) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return FALSE;
    }
    int dx, dy, ox, oy;
    gdi_map(d, x, y, &dx, &dy);
    gdi_map(s, sx, sy, &ox, &oy);
    gdi_stretch_dev(d, dx, dy, w, h, s->surf, ox, oy, sw, sh, rop3, d->stretch_mode);
    return TRUE;
}
