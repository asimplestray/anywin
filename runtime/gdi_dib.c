/* anywin GDI device-independent bitmaps in: SetDIBits, SetDIBitsToDevice, StretchDIBits,
 * CreateDIBitmap, and the bitmap resources (LoadBitmapA/W, and LoadImage's IMAGE_BITMAP through
 * gdi_load_bitmap).
 *
 * A DIB is decoded to the runtime's 32 bpp 0x00RRGGBB pixels: BITMAPCOREHEADER and
 * BITMAPINFOHEADER (and the V4/V5 headers, which start the same way), 1/4/8 bpp with an RGB
 * colour table or palette indices (DIB_PAL_COLORS), 16/32 bpp BI_RGB or BI_BITFIELDS, 24 bpp,
 * and BI_RLE8 / BI_RLE4 (pixels an RLE stream skips come out black).  32 bpp BI_RGB bits are used
 * in place, without a copy.
 *
 * Scan line placement follows Windows (checked against Wine):
 *  - SetDIBits: the `lines` rows passed land on the bitmap rows [H - start - lines, H - start)
 *    with H = |biHeight|, in the DIB's own row order;
 *  - SetDIBitsToDevice: the rows passed form a DIB of height `lines`, read from the top-down row
 *    start + lines - (ySrc + cy) on; bottom-up DIBs drop the rows below the ones used;
 *  - StretchDIBits: the source rectangle starts at the top-down row |biHeight| - ySrc - hSrc. */
#include "gdi_int.h"

#define AW_ERROR_INVALID_PARAMETER_87 87
#define BI_RGB_ 0
#define BI_RLE8_ 1
#define BI_RLE4_ 2
#define BI_BITFIELDS_ 3
#define DIB_PAL_COLORS_ 1
#define CBM_INIT_ 4

typedef struct {
    DWORD biSize;
    LONG biWidth, biHeight;
    WORD biPlanes, biBitCount;
    DWORD biCompression, biSizeImage;
    LONG biXPelsPerMeter, biYPelsPerMeter;
    DWORD biClrUsed, biClrImportant;
} dib_hdr;

typedef struct {
    DWORD bcSize;
    WORD bcWidth, bcHeight, bcPlanes, bcBitCount;
} core_hdr;

typedef struct {
    int w, h, top_down, bpp, compression;
    uint32_t mask[3];
    int shift[3], len[3];
    uint32_t pal[256];
    int npal;
    size_t stride;
} dib_t;

static int mask_shift(uint32_t m, int *len)
{
    int s = 0, l = 0;
    if (!m) {
        *len = 0;
        return 0;
    }
    while (!(m & 1)) {
        m >>= 1;
        s++;
    }
    while (m & 1) {
        m >>= 1;
        l++;
    }
    *len = l;
    return s;
}

/* a channel value of `len` bits widened to 8 bits by bit replication (31 -> 255) */
static uint32_t widen(uint32_t v, int len)
{
    if (len <= 0)
        return 0;
    if (len >= 8)
        return (v >> (len - 8)) & 0xFF;
    uint32_t r = 0;
    int have = 0;
    while (have < 8) {
        r = (r << len) | v;
        have += len;
    }
    return (r >> (have - 8)) & 0xFF;
}

/* parse a BITMAPINFO; d supplies the palette for DIB_PAL_COLORS.  0 when unsupported */
static int dib_parse(const void *bmi, UINT usage, gdi_dc *d, dib_t *o)
{
    if (!bmi)
        return 0;
    memset(o, 0, sizeof *o);
    DWORD size = *(const DWORD *)bmi;
    const uint8_t *colors;
    int csize = 4, clrused = 0;
    if (size == sizeof(core_hdr)) {
        const core_hdr *c = bmi;
        o->w = c->bcWidth;
        o->h = c->bcHeight;
        o->bpp = c->bcBitCount;
        o->compression = BI_RGB_;
        colors = (const uint8_t *)bmi + size;
        csize = 3;
    } else if (size >= sizeof(dib_hdr)) {
        const dib_hdr *hd = bmi;
        o->w = hd->biWidth;
        o->h = hd->biHeight;
        o->bpp = hd->biBitCount;
        o->compression = (int)hd->biCompression;
        clrused = (int)hd->biClrUsed;
        colors = (const uint8_t *)bmi + size;
        if (o->compression == BI_BITFIELDS_) {
            const DWORD *m = size >= 52 ? (const DWORD *)((const uint8_t *)bmi + 40) : (const DWORD *)colors;
            o->mask[0] = m[0];
            o->mask[1] = m[1];
            o->mask[2] = m[2];
            if (size < 52)
                colors += 12;
        }
    } else {
        return 0;
    }
    if (o->h < 0) {
        o->h = -o->h;
        o->top_down = 1;
    }
    if (o->w <= 0 || o->h <= 0 || o->w > 65536 || o->h > 65536)
        return 0;
    switch (o->bpp) {
    case 1:
    case 4:
    case 8:
        if (o->compression != BI_RGB_ && !(o->compression == BI_RLE8_ && o->bpp == 8) &&
            !(o->compression == BI_RLE4_ && o->bpp == 4))
            return 0;
        break;
    case 16:
    case 32:
        if (o->compression == BI_RGB_) {
            o->mask[0] = o->bpp == 16 ? 0x7C00u : 0x00FF0000u;
            o->mask[1] = o->bpp == 16 ? 0x03E0u : 0x0000FF00u;
            o->mask[2] = o->bpp == 16 ? 0x001Fu : 0x000000FFu;
        } else if (o->compression != BI_BITFIELDS_) {
            return 0;
        }
        break;
    case 24:
        if (o->compression != BI_RGB_)
            return 0;
        break;
    default:
        return 0;
    }
    if ((o->compression == BI_RLE8_ || o->compression == BI_RLE4_) && o->top_down)
        return 0; /* RLE bitmaps are bottom-up only */
    for (int i = 0; i < 3; i++)
        o->shift[i] = mask_shift(o->mask[i], &o->len[i]);
    if (o->bpp <= 8) {
        int max = 1 << o->bpp;
        o->npal = clrused > 0 && clrused < max ? clrused : max;
        if (csize == 3)
            o->npal = max;
        gdi_obj *pal = usage == DIB_PAL_COLORS_ && d ? gdi_get(d->pal, GDI_OBJ_PAL) : NULL;
        for (int i = 0; i < o->npal; i++) {
            if (usage == DIB_PAL_COLORS_) {
                WORD idx = ((const WORD *)colors)[i];
                const aw_palentry *e = pal && idx < pal->u.pal.n ? &pal->u.pal.e[idx] : NULL;
                o->pal[i] = e ? ((uint32_t)e->peRed << 16) | ((uint32_t)e->peGreen << 8) | e->peBlue : 0;
            } else {
                const uint8_t *c = colors + (size_t)i * (size_t)csize;
                o->pal[i] = ((uint32_t)c[2] << 16) | ((uint32_t)c[1] << 8) | c[0];
            }
        }
    }
    o->stride = (((size_t)o->w * (size_t)o->bpp + 31) / 32) * 4;
    return 1;
}

static int is_rle(const dib_t *di) { return di->compression == BI_RLE8_ || di->compression == BI_RLE4_; }

/* one memory row of an uncompressed DIB -> 0x00RRGGBB */
static void dib_row(const dib_t *di, const uint8_t *row, uint32_t *out)
{
    int w = di->w;
    switch (di->bpp) {
    case 1:
        for (int x = 0; x < w; x++) {
            int v = (row[x >> 3] >> (7 - (x & 7))) & 1;
            out[x] = v < di->npal ? di->pal[v] : 0;
        }
        break;
    case 4:
        for (int x = 0; x < w; x++) {
            int v = (row[x >> 1] >> ((x & 1) ? 0 : 4)) & 0xF;
            out[x] = v < di->npal ? di->pal[v] : 0;
        }
        break;
    case 8:
        for (int x = 0; x < w; x++)
            out[x] = row[x] < di->npal ? di->pal[row[x]] : 0;
        break;
    case 24:
        for (int x = 0; x < w; x++)
            out[x] = ((uint32_t)row[3 * x + 2] << 16) | ((uint32_t)row[3 * x + 1] << 8) | row[3 * x];
        break;
    default: { /* 16 / 32 through the masks */
        int bytes = di->bpp / 8;
        for (int x = 0; x < w; x++) {
            uint32_t v = bytes == 2 ? (uint32_t)(row[2 * x] | (row[2 * x + 1] << 8))
                                    : (uint32_t)row[4 * x] | ((uint32_t)row[4 * x + 1] << 8) |
                                          ((uint32_t)row[4 * x + 2] << 16) | ((uint32_t)row[4 * x + 3] << 24);
            uint32_t r = widen((v & di->mask[0]) >> di->shift[0], di->len[0]);
            uint32_t g = widen((v & di->mask[1]) >> di->shift[1], di->len[1]);
            uint32_t b = widen((v & di->mask[2]) >> di->shift[2], di->len[2]);
            out[x] = (r << 16) | (g << 8) | b;
        }
        break;
    }
    }
}

/* RLE8 / RLE4 stream -> w x h pixels, bottom-up rows (row 0 = bottom); skipped pixels black */
static void dib_rle(const dib_t *di, const uint8_t *p, size_t avail, uint32_t *px)
{
    int x = 0, y = 0, w = di->w, h = di->h, four = di->compression == BI_RLE4_;
    const uint8_t *end = avail ? p + avail : p + (size_t)w * (size_t)h * 2 + 2; /* bound when unknown */
#define PUT(v)                                                                                         \
    do {                                                                                               \
        if (x < w && y < h)                                                                            \
            px[(size_t)y * (size_t)w + (size_t)x] = (v) < di->npal ? di->pal[(v)] : 0;                 \
        x++;                                                                                           \
    } while (0)
    while (p + 1 < end && y < h) {
        int n = p[0], c = p[1];
        p += 2;
        if (n) { /* encoded run */
            for (int i = 0; i < n; i++)
                PUT(four ? ((i & 1) ? (c & 0xF) : (c >> 4)) : c);
        } else if (c == 0) { /* end of line */
            x = 0;
            y++;
        } else if (c == 1) { /* end of bitmap */
            break;
        } else if (c == 2) { /* delta */
            if (p + 1 >= end)
                break;
            x += p[0];
            y += p[1];
            p += 2;
        } else { /* absolute run of c pixels, padded to a WORD */
            int bytes = four ? (c + 1) / 2 : c;
            if (p + bytes > end)
                break;
            for (int i = 0; i < c; i++)
                PUT(four ? ((i & 1) ? (p[i / 2] & 0xF) : (p[i / 2] >> 4)) : p[i]);
            p += (bytes + 1) & ~1;
        }
    }
#undef PUT
}

/* `lines` memory rows of the DIB as a top-down surface (row 0 = the topmost of those rows).
 * 32 bpp BI_RGB bits are wrapped in place; the caller frees the surface with surface_free. */
static aw_surface *dib_surface(const dib_t *di, const void *bits, int lines, size_t avail)
{
    int w = di->w;
    if (lines <= 0)
        return NULL;
    if (di->bpp == 32 && di->mask[0] == 0x00FF0000u && di->mask[1] == 0x0000FF00u && di->mask[2] == 0x000000FFu) {
        uint32_t *base = (uint32_t *)bits;
        return di->top_down ? surface_wrap(base, w, lines, w)
                            : surface_wrap(base + (size_t)(lines - 1) * (size_t)w, w, lines, -w);
    }
    aw_surface *s = surface_new(w, lines);
    if (is_rle(di)) {
        uint32_t *tmp = calloc((size_t)w * (size_t)di->h, sizeof *tmp);
        if (!tmp)
            aw_fatal("gdi: out of memory");
        dib_rle(di, bits, avail, tmp);
        for (int t = 0; t < lines && t < di->h; t++)
            memcpy(surface_row(s, t), tmp + (size_t)(di->h - 1 - t) * (size_t)w, sizeof(uint32_t) * (size_t)w);
        free(tmp);
        return s;
    }
    for (int r = 0; r < lines; r++) {
        int t = di->top_down ? r : lines - 1 - r;
        dib_row(di, (const uint8_t *)bits + di->stride * (size_t)r, surface_row(s, t));
    }
    return s;
}

/* ---- public API ------------------------------------------------------------------------------- */

static int set_dibits(HDC hdc, HBITMAP hbm, UINT start, UINT lines, const void *bits, const void *bmi, UINT usage,
                      size_t avail)
{
    gdi_obj *b = gdi_get(hbm, GDI_OBJ_BITMAP);
    gdi_dc *d = hdc ? gdi_get_dc(hdc) : NULL;
    dib_t di;
    if (!b || !bits || !dib_parse(bmi, usage, d, &di)) {
        aw_set_last_error(b ? AW_ERROR_INVALID_PARAMETER_87 : AW_ERROR_INVALID_HANDLE);
        return 0;
    }
    if (is_rle(&di)) {
        start = 0;
        lines = (UINT)di.h;
    }
    if (start >= (UINT)di.h || !lines)
        return 0;
    if (start + lines > (UINT)di.h)
        lines = (UINT)di.h - start;
    aw_surface *src = dib_surface(&di, bits, (int)lines, avail);
    aw_surface *dst = b->u.bmp;
    int y0 = di.h - (int)start - (int)lines; /* bitmap row of the block's top row */
    int w = di.w < dst->w ? di.w : dst->w;
    for (int t = 0; t < (int)lines; t++) {
        int y = y0 + t;
        if (y < 0 || y >= dst->h)
            continue;
        const uint32_t *sr = surface_row(src, t);
        uint32_t *dr = surface_row(dst, y);
        for (int x = 0; x < w; x++)
            dr[x] = sr[x] & 0x00FFFFFFu;
    }
    surface_free(src);
    return (int)lines;
}

API(gdi32, int, SetDIBits, (HDC hdc, HBITMAP hbm, UINT start, UINT lines, const void *bits, const void *bmi, UINT usage))
{
    return set_dibits(hdc, hbm, start, lines, bits, bmi, usage, 0);
}

API(gdi32, int, SetDIBitsToDevice,
    (HDC hdc, int xd, int yd, DWORD cx, DWORD cy, int xs, int ys, UINT start, UINT lines, const void *bits,
     const void *bmi, UINT usage))
{
    gdi_dc *d = gdi_get_dc(hdc);
    dib_t di;
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return 0;
    }
    if (!bits || !lines || !dib_parse(bmi, usage, d, &di))
        return 0;
    int sy;
    if (is_rle(&di)) {
        start = 0;
        lines = (UINT)di.h;
    }
    if (start >= (UINT)di.h)
        return 0;
    if (!di.top_down && lines > (UINT)di.h - start)
        lines = (UINT)di.h - start;
    /* the rows passed as a DIB of height `lines`, in top-down coordinates */
    sy = (int)start + (int)lines - (ys + (int)cy);
    if (sy > 0) {
        if (!di.top_down) {
            if (sy >= (int)lines)
                return 0;
            lines -= (UINT)sy; /* bottom-up: the rows above the source are not needed */
            sy = 0;
        } else if (sy >= (int)lines) {
            return (int)lines;
        }
    }
    aw_surface *src = dib_surface(&di, bits, (int)lines, 0);
    int dx, dy;
    gdi_map(d, xd, yd, &dx, &dy);
    gdi_stretch_dev(d, dx, dy, (int)cx, (int)cy, src, xs, sy, (int)cx, (int)cy, 0xCC, 3);
    surface_free(src);
    return (int)lines;
}

extern BOOL WINAPI __aw_gdi32_PatBlt(HDC, int, int, int, int, DWORD);

API(gdi32, int, StretchDIBits,
    (HDC hdc, int xd, int yd, int wd, int hd, int xs, int ys, int ws, int hs, const void *bits, const void *bmi,
     UINT usage, DWORD rop))
{
    gdi_dc *d = gdi_get_dc(hdc);
    dib_t di;
    if (!d) {
        aw_set_last_error(AW_ERROR_INVALID_HANDLE);
        return 0;
    }
    uint32_t rop3 = (rop >> 16) & 0xFF;
    if (!bmi || !dib_parse(bmi, usage, d, &di)) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return 0;
    }
    if (((rop3 >> 2) & 0x33) == (rop3 & 0x33)) { /* no source needed */
        int l = wd < 0 ? xd + wd + 1 : xd, t = hd < 0 ? yd + hd + 1 : yd;
        __aw_gdi32_PatBlt(hdc, l, t, wd < 0 ? -wd : wd, hd < 0 ? -hd : hd, rop);
        return di.h;
    }
    if (!bits)
        return 0;
    aw_surface *src = dib_surface(&di, bits, di.h, 0);
    int dx, dy;
    gdi_map(d, xd, yd, &dx, &dy);
    gdi_stretch_dev(d, dx, dy, wd, hd, src, xs, di.h - ys - hs, ws, hs, rop3, d->stretch_mode);
    surface_free(src);
    return di.h;
}

API(gdi32, HBITMAP, CreateDIBitmap,
    (HDC hdc, const void *header, DWORD init, const void *bits, const void *bmi, UINT usage))
{
    if (!header) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return NULL;
    }
    int w, h;
    DWORD size = *(const DWORD *)header;
    if (size == sizeof(core_hdr)) {
        w = ((const core_hdr *)header)->bcWidth;
        h = ((const core_hdr *)header)->bcHeight;
    } else if (size >= sizeof(dib_hdr)) {
        w = ((const dib_hdr *)header)->biWidth;
        h = ((const dib_hdr *)header)->biHeight;
    } else {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return NULL;
    }
    if (h < 0)
        h = -h;
    if (w < 0) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER_87);
        return NULL;
    }
    HBITMAP hb = __aw_gdi32_CreateCompatibleBitmap(hdc, w ? w : 1, h ? h : 1);
    if (hb && (init & CBM_INIT_) && bits && bmi) {
        dib_t di;
        if (dib_parse(bmi, usage, hdc ? gdi_get_dc(hdc) : NULL, &di))
            set_dibits(hdc, hb, 0, (UINT)di.h, bits, bmi, usage, 0);
    }
    return hb;
}

/* size in bytes of a packed DIB's header and colour table: the bits follow */
static size_t packed_header_size(const void *bmi)
{
    DWORD size = *(const DWORD *)bmi;
    dib_t di;
    if (!dib_parse(bmi, 0, NULL, &di))
        return 0;
    size_t n = size;
    if (size == sizeof(core_hdr))
        return n + (size_t)di.npal * 3;
    if (di.compression == BI_BITFIELDS_ && size < 52)
        n += 12;
    return n + (size_t)di.npal * 4;
}

extern BOOL WINAPI __aw_gdi32_DeleteObject(HGDIOBJ);
extern HBITMAP WINAPI __aw_gdi32_CreateDIBSection(HDC, const void *, UINT, void **, HANDLE, DWORD);

/* a bitmap from a packed DIB (header, colour table, bits); as a 32 bpp DIB section on request */
static HBITMAP bitmap_from_packed(const void *bmi, size_t total, int dib_section)
{
    size_t hs = packed_header_size(bmi);
    dib_t di;
    if (!hs || hs > total || !dib_parse(bmi, 0, NULL, &di))
        return NULL;
    const uint8_t *bits = (const uint8_t *)bmi + hs;
    size_t avail = total - hs;
    if (!is_rle(&di) && di.stride * (size_t)di.h > avail)
        return NULL;
    if (dib_section) {
        dib_hdr h32 = {sizeof(dib_hdr), di.w, di.top_down ? -di.h : di.h, 1, 32, BI_RGB_, 0, 0, 0, 0, 0};
        void *px = NULL;
        HBITMAP hb = __aw_gdi32_CreateDIBSection(NULL, &h32, 0, &px, NULL, 0);
        if (hb && !set_dibits(NULL, hb, 0, (UINT)di.h, bits, bmi, 0, avail)) {
            __aw_gdi32_DeleteObject(hb);
            hb = NULL;
        }
        return hb;
    }
    HBITMAP hb = __aw_gdi32_CreateCompatibleBitmap(NULL, di.w, di.h);
    if (hb)
        set_dibits(NULL, hb, 0, (UINT)di.h, bits, bmi, 0, avail);
    return hb;
}

/* LoadImage(IMAGE_BITMAP) and LoadBitmap: an RT_BITMAP resource (name: an id or a UTF-16 name),
 * or with from_file a .bmp file (Windows path in UTF-8).  The predefined OBM_* bitmaps (module NULL) are
 * not provided: NULL. */
HBITMAP gdi_load_bitmap(HINSTANCE hi, const void *name, int from_file, int dib_section)
{
    if (from_file) {
        char *path = name ? aw_unix_path((const char *)name) : NULL;
        FILE *f = path ? fopen(path, "rb") : NULL;
        free(path);
        if (!f)
            return NULL;
        HBITMAP hb = NULL;
        uint8_t *buf = NULL;
        long len = 0;
        if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) > 14 + 12 && fseek(f, 0, SEEK_SET) == 0 &&
            (buf = malloc((size_t)len)) && fread(buf, 1, (size_t)len, f) == (size_t)len && buf[0] == 'B' &&
            buf[1] == 'M') {
            uint32_t off = buf[10] | (buf[11] << 8) | (buf[12] << 16) | ((uint32_t)buf[13] << 24);
            const void *bmi = buf + 14;
            size_t hs = packed_header_size(bmi);
            /* the bits sit at bfOffBits; make the DIB packed when there is a gap */
            if (hs && off >= 14 + hs && off < (uint32_t)len) {
                if (off != 14 + hs)
                    memmove(buf + 14 + hs, buf + off, (size_t)len - off);
                hb = bitmap_from_packed(bmi, (size_t)len - off + hs, dib_section);
            }
        }
        free(buf);
        fclose(f);
        return hb;
    }
    if (!hi)
        return NULL;
    uint32_t size = 0;
    const void *data = aw_find_resource(hi, (const void *)(uintptr_t)2 /* RT_BITMAP */, name, &size);
    if (!data || size < 12)
        return NULL;
    return bitmap_from_packed(data, size, dib_section);
}

API(user32, HBITMAP, LoadBitmapW, (HINSTANCE hi, LPCWSTR name))
{
    HBITMAP hb = gdi_load_bitmap(hi, name, 0, 0);
    if (!hb)
        aw_set_last_error(1814 /* ERROR_RESOURCE_NAME_NOT_FOUND */);
    return hb;
}

API(user32, HBITMAP, LoadBitmapA, (HINSTANCE hi, LPCSTR name))
{
    if (IS_INTRESOURCE(name))
        return __aw_user32_LoadBitmapW(hi, (LPCWSTR)name);
    WCHAR *w = aw_u2w(name, -1);
    HBITMAP hb = __aw_user32_LoadBitmapW(hi, w);
    free(w);
    return hb;
}
