/* anywin runtime - gdiplus: the GDI+ flat API for bitmaps.
 *
 * Images are GpBitmap objects.  A bitmap keeps its pixels in the memory layout of its GDI+ pixel
 * format (1/4/8 bpp indexed with a palette, 16 bpp 555/565/1555, 24, 32 RGB/ARGB/PARGB, 48, 64
 * ARGB/PARGB), so GdipBitmapLockBits can hand out a direct pointer when the requested format is the
 * stored one, and a bitmap made by GdipCreateBitmapFromScan0 with a caller buffer references that
 * buffer, as on Windows.  Everything else goes through 32-bit non-premultiplied ARGB: px_get /
 * px_put convert one pixel between a storage format and 0xAARRGGBB.
 *
 * Decoding (PNG, BMP, JPEG, GIF, ICO) is in gdiplus_*.c behind gdiplus_codec.h; this file turns a
 * gp_decoded into a bitmap (indexed images keep their indices and palette, animated GIFs keep their
 * composed frames and delays) and answers the image, pixel, conversion and Graphics calls.
 *
 * Graphics: a Graphics object draws either into an HDC (a window DC or a memory DC with a selected
 * bitmap: the pixels of the runtime's own GDI surface, through the DC's clip region, then the
 * surface is marked dirty so the window flushes it) or into a GpBitmap.  DrawImage does source
 * rectangle selection, nearest / bilinear / area-averaging sampling and SourceOver / SourceCopy
 * compositing itself.
 *
 * Status mapping of undecodable data, as GDI+ answers it: a stream (GdipCreateBitmapFromStream,
 * GdipLoadImageFromStream) with data no codec accepts gives InvalidParameter ("Parameter is not
 * valid" in .NET); a file (GdipCreateBitmapFromFile, GdipLoadImageFromFile) gives OutOfMemory
 * ("Out of memory", the classic Image.FromFile error); a missing file gives FileNotFound.  Not
 * implemented: metafiles, image encoding, ImageAttributes, world transforms, clip regions. */
#include "gdi_int.h"
#include "user32_int.h"
#include "aw_api.h"
#include "gdiplus_codec.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>

HBITMAP WINAPI __aw_gdi32_CreateDIBSection(HDC, const void *, UINT, void **, HANDLE, DWORD);
HICON WINAPI __aw_user32_CreateIconIndirect(ICONINFO *);

/* ---- statuses, enums ----------------------------------------------------------------------- */
enum {
    GPS_OK = 0, GPS_GENERIC = 1, GPS_INVALID = 2, GPS_NOMEM = 3, GPS_BUSY = 4, GPS_INSUFFICIENT = 5,
    GPS_NOTIMPL = 6, GPS_WIN32 = 7, GPS_WRONGSTATE = 8, GPS_ABORTED = 9, GPS_FILENOTFOUND = 10,
    GPS_OVERFLOW = 11, GPS_ACCESSDENIED = 12, GPS_UNKNOWNFORMAT = 13, GPS_UNSUPPORTEDVER = 17,
    GPS_NOTINIT = 18, GPS_PROPNOTFOUND = 19
};

#define PF_INDEXED 0x00010000u
#define PF_ALPHA 0x00040000u
#define PF_PALPHA 0x00080000u
#define PF_DONTCARE 0u

#define IMG_LOCK_READ 1u
#define IMG_LOCK_WRITE 2u
#define IMG_LOCK_USERBUF 4u

#define UNIT_WORLD 0
#define UNIT_DISPLAY 1
#define UNIT_PIXEL 2
#define UNIT_POINT 3
#define UNIT_INCH 4
#define UNIT_DOCUMENT 5
#define UNIT_MM 6

typedef uint32_t ARGB;
typedef int GpStatus;
typedef struct { float X, Y, Width, Height; } GpRectF;
typedef struct { int X, Y, Width, Height; } GpRect;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GpGUID;

typedef struct {
    UINT Width, Height;
    INT Stride;
    INT PixelFormat;
    void *Scan0;
    UINT_PTR Reserved;
} GpBitmapData;

typedef struct {
    UINT Flags, Count;
    ARGB Entries[1];
} GpColorPalette;

typedef struct {
    uint32_t id;
    ULONG length;
    WORD type;
    void *value;
} GpPropertyItem;

typedef struct {
    uint32_t GdiplusVersion;
    void *DebugEventCallback;
    BOOL SuppressBackgroundThread;
    BOOL SuppressExternalCodecs;
} GpStartupInput;

typedef struct {
    void *NotificationHook;
    void *NotificationUnhook;
} GpStartupOutput;

#define GUID_(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) {a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}}
static const GpGUID FMT_MEMBMP = GUID_(0xB96B3CAAu, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID FMT_BMP = GUID_(0xB96B3CABu, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID FMT_JPEG = GUID_(0xB96B3CAEu, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID FMT_PNG = GUID_(0xB96B3CAFu, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID FMT_GIF = GUID_(0xB96B3CB0u, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID FMT_ICON = GUID_(0xB96B3CB5u, 0x0728, 0x11D3, 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E);
static const GpGUID DIM_TIME = GUID_(0x6AEDBD6Du, 0x3FB5, 0x418A, 0x83, 0xA6, 0x7F, 0x45, 0x22, 0x9D, 0xC8, 0x72);
static const GpGUID DIM_PAGE = GUID_(0x7462DC86u, 0x6180, 0x4C7E, 0x8E, 0x59, 0x85, 0x1B, 0x2A, 0x3F, 0x9F, 0xE6);

/* ---- objects and the registry that tells a live object from a stale pointer --------------------- */
enum { K_IMAGE = 0x47504931, K_GRAPHICS = 0x47504732 };

typedef struct gp_anim {
    int refs, count, loop;
    uint32_t **frames; /* composed frames, non-premultiplied ARGB, width * height */
    int *delays;       /* 1/100 s */
    /* frame 0 as decoded (storage bytes and palette), so that selecting it again restores the
     * exact indices; NULL once the image has been turned */
    uint8_t *store0;
    size_t store0_size;
    uint32_t pal0[256], pal0_count, pal0_flags;
} gp_anim;

typedef struct gp_image {
    int kind;
    int w, h;
    uint32_t fmt;     /* storage format */
    uint32_t rep_fmt; /* what GdipGetImagePixelFormat reports (differs from fmt only when the codec's
                         format has no storage here, e.g. 16bppGrayScale, stored as 32bppARGB) */
    uint8_t *data;    /* address of row 0 */
    ptrdiff_t stride; /* bytes, negative for bottom-up caller memory */
    uint8_t *block;   /* malloc'd storage (NULL when the bitmap references caller memory) */
    uint32_t pal_count, pal_flags;
    uint32_t pal[256];
    double dpi_x, dpi_y;
    int raw_format;    /* GP_IMG_*, 0 = memory bitmap */
    int loaded;        /* decoded from a file or stream */
    int dpi_known;     /* the file stated a resolution (ImageFlagsHasRealDPI) */
    int translucent;   /* has a pixel with 0 < alpha < 255 */
    int gray_space;    /* ColorSpaceGRAY */
    gp_anim *anim;
    int cur_frame;
    void *stream;      /* IStream the image was loaded from (AddRef'd until the image goes) */
    struct {
        int active;
        GpRect r;
        uint32_t fmt, mode;
        void *scan0;   /* what the caller was given */
        uint8_t *tmp;  /* converted copy, NULL when scan0 points into the bitmap */
        int tmp_owned;
        ptrdiff_t tmp_stride;
    } lock;
    uint32_t *cache;   /* 32bppARGB view of owned storage, rebuilt after any change */
    int gfx_refs;      /* Graphics objects drawing into this bitmap */
    int zombie;        /* disposed while a Graphics still used it */
} gp_image;

typedef struct gp_graphics {
    int kind;
    HDC hdc;
    HWND hwnd;       /* GdipCreateFromHWND: the DC is released with the Graphics */
    int own_dc;
    gp_image *img;   /* bitmap target (hdc NULL) */
    int interp, smooth, comp_mode, comp_quality, pixoff, unit;
    float scale;
    float dpi_x, dpi_y;
    /* GdipGetDC on a bitmap target: a memory DC over a DIB copy, merged back on release */
    int dc_out;
    HDC tmp_dc;
    HBITMAP tmp_bmp, tmp_old;
    uint32_t *tmp_bits, *tmp_orig;
} gp_graphics;

static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
static void **reg_tab;
static size_t reg_cap, reg_live, reg_used;
#define REG_TOMB ((void *)1)

static size_t reg_hash(const void *p)
{
    uint64_t v = (uint64_t)(uintptr_t)p;
    v ^= v >> 33;
    v *= 0xFF51AFD7ED558CCDull;
    v ^= v >> 29;
    return (size_t)v;
}

static int reg_grow(void)
{
    size_t ncap = reg_cap ? reg_cap * 2 : 256;
    void **nt = calloc(ncap, sizeof *nt);
    if (!nt)
        return 0;
    for (size_t i = 0; i < reg_cap; i++)
        if (reg_tab[i] && reg_tab[i] != REG_TOMB) {
            size_t k = reg_hash(reg_tab[i]) & (ncap - 1);
            while (nt[k])
                k = (k + 1) & (ncap - 1);
            nt[k] = reg_tab[i];
        }
    free(reg_tab);
    reg_tab = nt;
    reg_cap = ncap;
    reg_used = reg_live;
    return 1;
}

static int reg_add(void *p)
{
    pthread_mutex_lock(&reg_lock);
    if ((reg_used + 1) * 2 > reg_cap && !reg_grow()) {
        pthread_mutex_unlock(&reg_lock);
        return 0;
    }
    size_t k = reg_hash(p) & (reg_cap - 1);
    while (reg_tab[k] && reg_tab[k] != REG_TOMB)
        k = (k + 1) & (reg_cap - 1);
    if (!reg_tab[k])
        reg_used++;
    reg_tab[k] = p;
    reg_live++;
    pthread_mutex_unlock(&reg_lock);
    return 1;
}

static int reg_has(const void *p)
{
    if (!p)
        return 0;
    int found = 0;
    pthread_mutex_lock(&reg_lock);
    if (reg_cap) {
        size_t k = reg_hash(p) & (reg_cap - 1);
        while (reg_tab[k]) {
            if (reg_tab[k] == p) {
                found = 1;
                break;
            }
            k = (k + 1) & (reg_cap - 1);
        }
    }
    pthread_mutex_unlock(&reg_lock);
    return found;
}

static void reg_del(const void *p)
{
    pthread_mutex_lock(&reg_lock);
    if (reg_cap) {
        size_t k = reg_hash(p) & (reg_cap - 1);
        while (reg_tab[k]) {
            if (reg_tab[k] == p) {
                reg_tab[k] = REG_TOMB;
                reg_live--;
                break;
            }
            k = (k + 1) & (reg_cap - 1);
        }
    }
    pthread_mutex_unlock(&reg_lock);
}

static gp_image *IMG(const void *p) { return reg_has(p) && *(const int *)p == K_IMAGE ? (gp_image *)p : NULL; }
static gp_graphics *GFX(const void *p) { return reg_has(p) && *(const int *)p == K_GRAPHICS ? (gp_graphics *)p : NULL; }

/* ---- startup ------------------------------------------------------------------------------- */
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static ULONG_PTR tokens[64];
static int ntokens;
static ULONG_PTR next_token = 0x47500001u;
static int hook_active;

#define NEED_INIT()                                                                                        \
    do {                                                                                                   \
        if (!ntokens && !hook_active)                                                                      \
            return GPS_NOTINIT;                                                                            \
    } while (0)

/* With SuppressBackgroundThread the application drives the (here nonexistent) background work
 * itself through these two entry points; they only keep GDI+ initialized for the caller. */
static GpStatus WINAPI notification_hook(ULONG_PTR *token)
{
    if (!token)
        return GPS_INVALID;
    pthread_mutex_lock(&init_lock);
    hook_active++;
    pthread_mutex_unlock(&init_lock);
    *token = 0x47504857u;
    return GPS_OK;
}

static void WINAPI notification_unhook(ULONG_PTR token)
{
    (void)token;
    pthread_mutex_lock(&init_lock);
    if (hook_active > 0)
        hook_active--;
    pthread_mutex_unlock(&init_lock);
}

API(gdiplus, int, GdiplusStartup, (ULONG_PTR *token, const GpStartupInput *input, GpStartupOutput *output))
{
    if (!token || !input)
        return GPS_INVALID;
    if (input->GdiplusVersion < 1 || input->GdiplusVersion > 3)
        return GPS_UNSUPPORTEDVER;
    if (input->SuppressBackgroundThread) {
        if (!output)
            return GPS_INVALID;
        output->NotificationHook = (void *)notification_hook;
        output->NotificationUnhook = (void *)notification_unhook;
        /* the application's hook call starts GDI+; the token output is unused in this mode */
        *token = 0;
        return GPS_OK;
    }
    pthread_mutex_lock(&init_lock);
    if (ntokens >= (int)(sizeof tokens / sizeof *tokens)) {
        pthread_mutex_unlock(&init_lock);
        return GPS_NOMEM;
    }
    tokens[ntokens++] = *token = next_token++;
    pthread_mutex_unlock(&init_lock);
    if (output)
        memset(output, 0, sizeof *output);
    return GPS_OK;
}

API(gdiplus, void, GdiplusShutdown, (ULONG_PTR token))
{
    pthread_mutex_lock(&init_lock);
    for (int i = 0; i < ntokens; i++)
        if (tokens[i] == token) {
            tokens[i] = tokens[--ntokens];
            break;
        }
    pthread_mutex_unlock(&init_lock);
}

API(gdiplus, void *, GdipAlloc, (size_t size)) { return malloc(size ? size : 1); }

API(gdiplus, void, GdipFree, (void *ptr)) { free(ptr); }

/* ---- pixel formats --------------------------------------------------------------------------- */
static int fmt_bpp(uint32_t f) { return (int)((f >> 8) & 0xFF); }
static int fmt_indexed(uint32_t f) { return (f & PF_INDEXED) != 0; }
static int fmt_has_alpha(uint32_t f) { return (f & (PF_ALPHA | PF_PALPHA)) != 0; }

static int fmt_storable(uint32_t f)
{
    switch (f) {
    case GP_PF_1BPP_INDEXED: case GP_PF_4BPP_INDEXED: case GP_PF_8BPP_INDEXED:
    case GP_PF_16BPP_RGB555: case GP_PF_16BPP_RGB565: case GP_PF_16BPP_ARGB1555:
    case GP_PF_24BPP_RGB: case GP_PF_32BPP_RGB: case GP_PF_32BPP_ARGB: case GP_PF_32BPP_PARGB:
    case GP_PF_48BPP_RGB: case GP_PF_64BPP_ARGB: case GP_PF_64BPP_PARGB:
        return 1;
    }
    return 0;
}

static int64_t row_bytes(int w, int bpp) { return (((int64_t)w * bpp + 31) / 32) * 4; }

static uint32_t premul(uint32_t c)
{
    uint32_t a = c >> 24;
    if (a == 255)
        return c;
    if (!a)
        return 0;
    uint32_t r = (((c >> 16) & 255) * a + 127) / 255, g = (((c >> 8) & 255) * a + 127) / 255,
             b = ((c & 255) * a + 127) / 255;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static uint32_t unpremul(uint32_t c)
{
    uint32_t a = c >> 24;
    if (a == 255)
        return c;
    if (!a)
        return 0;
    uint32_t r = ((c >> 16) & 255) * 255 + a / 2, g = ((c >> 8) & 255) * 255 + a / 2, b = (c & 255) * 255 + a / 2;
    r /= a;
    g /= a;
    b /= a;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static uint32_t pal_nearest(const uint32_t *pal, uint32_t n, ARGB c)
{
    uint32_t best = 0;
    uint64_t bd = ~0ull;
    for (uint32_t i = 0; i < n; i++) {
        if (pal[i] == c)
            return i;
        int da = (int)(c >> 24) - (int)(pal[i] >> 24), dr = (int)((c >> 16) & 255) - (int)((pal[i] >> 16) & 255),
            dg = (int)((c >> 8) & 255) - (int)((pal[i] >> 8) & 255), db = (int)(c & 255) - (int)(pal[i] & 255);
        uint64_t d = (uint64_t)(da * da + dr * dr + dg * dg + db * db);
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

/* the raw bits of pixel x of a row, as an integer (index, 16-bit word, 3 or 4 bytes, 48/64 bit) */
static uint64_t raw_get(uint32_t f, const uint8_t *row, int x)
{
    switch (fmt_bpp(f)) {
    case 1: return (row[x >> 3] >> (7 - (x & 7))) & 1u;
    case 4: return (row[x >> 1] >> ((x & 1) ? 0 : 4)) & 15u;
    case 8: return row[x];
    case 16: return (uint64_t)row[2 * x] | ((uint64_t)row[2 * x + 1] << 8);
    case 24: return (uint64_t)row[3 * x] | ((uint64_t)row[3 * x + 1] << 8) | ((uint64_t)row[3 * x + 2] << 16);
    case 32: { uint32_t v; memcpy(&v, row + 4 * x, 4); return v; }
    case 48: { uint64_t v = 0; memcpy(&v, row + 6 * x, 6); return v; }
    default: { uint64_t v; memcpy(&v, row + 8 * x, 8); return v; }
    }
}

static void raw_put(uint32_t f, uint8_t *row, int x, uint64_t v)
{
    switch (fmt_bpp(f)) {
    case 1: {
        int sh = 7 - (x & 7);
        row[x >> 3] = (uint8_t)((row[x >> 3] & ~(1u << sh)) | ((v & 1u) << sh));
        break;
    }
    case 4: {
        int sh = (x & 1) ? 0 : 4;
        row[x >> 1] = (uint8_t)((row[x >> 1] & ~(15u << sh)) | ((v & 15u) << sh));
        break;
    }
    case 8: row[x] = (uint8_t)v; break;
    case 16: row[2 * x] = (uint8_t)v; row[2 * x + 1] = (uint8_t)(v >> 8); break;
    case 24: row[3 * x] = (uint8_t)v; row[3 * x + 1] = (uint8_t)(v >> 8); row[3 * x + 2] = (uint8_t)(v >> 16); break;
    case 32: { uint32_t t = (uint32_t)v; memcpy(row + 4 * x, &t, 4); break; }
    case 48: memcpy(row + 6 * x, &v, 6); break;
    default: memcpy(row + 8 * x, &v, 8); break;
    }
}

static uint32_t px_get(uint32_t f, const uint8_t *row, int x, const uint32_t *pal, uint32_t pn)
{
    switch (f) {
    case GP_PF_1BPP_INDEXED: case GP_PF_4BPP_INDEXED: case GP_PF_8BPP_INDEXED: {
        uint32_t i = (uint32_t)raw_get(f, row, x);
        return i < pn ? pal[i] : 0xFF000000u;
    }
    case GP_PF_16BPP_RGB555: case GP_PF_16BPP_ARGB1555: {
        uint32_t v = (uint32_t)raw_get(f, row, x), r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        uint32_t a = f == GP_PF_16BPP_ARGB1555 ? ((v & 0x8000) ? 255u : 0u) : 255u;
        return (a << 24) | (((r << 3) | (r >> 2)) << 16) | (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
    }
    case GP_PF_16BPP_RGB565: {
        uint32_t v = (uint32_t)raw_get(f, row, x), r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        return 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
    }
    case GP_PF_24BPP_RGB:
        return 0xFF000000u | (uint32_t)raw_get(f, row, x);
    case GP_PF_32BPP_RGB:
        return 0xFF000000u | (uint32_t)raw_get(f, row, x);
    case GP_PF_32BPP_ARGB:
        return (uint32_t)raw_get(f, row, x);
    case GP_PF_32BPP_PARGB:
        return unpremul((uint32_t)raw_get(f, row, x));
    case GP_PF_48BPP_RGB: {
        uint64_t v = raw_get(f, row, x);
        return 0xFF000000u | ((uint32_t)((v >> 40) & 0xFF) << 16) | ((uint32_t)((v >> 24) & 0xFF) << 8) |
               (uint32_t)((v >> 8) & 0xFF);
    }
    case GP_PF_64BPP_ARGB: case GP_PF_64BPP_PARGB: {
        uint64_t v = raw_get(f, row, x);
        uint32_t c = ((uint32_t)((v >> 56) & 0xFF) << 24) | ((uint32_t)((v >> 40) & 0xFF) << 16) |
                     ((uint32_t)((v >> 24) & 0xFF) << 8) | (uint32_t)((v >> 8) & 0xFF);
        return f == GP_PF_64BPP_PARGB ? unpremul(c) : c;
    }
    }
    return 0;
}

static void px_put(uint32_t f, uint8_t *row, int x, ARGB c, const uint32_t *pal, uint32_t pn)
{
    uint32_t a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    switch (f) {
    case GP_PF_1BPP_INDEXED: case GP_PF_4BPP_INDEXED: case GP_PF_8BPP_INDEXED:
        raw_put(f, row, x, pal_nearest(pal, pn, c));
        return;
    case GP_PF_16BPP_RGB555:
        raw_put(f, row, x, (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3));
        return;
    case GP_PF_16BPP_ARGB1555:
        raw_put(f, row, x, (a >= 128 ? 0x8000u : 0u) | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3));
        return;
    case GP_PF_16BPP_RGB565:
        raw_put(f, row, x, (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
        return;
    case GP_PF_24BPP_RGB:
        raw_put(f, row, x, c & 0xFFFFFFu);
        return;
    case GP_PF_32BPP_RGB:
        raw_put(f, row, x, c | 0xFF000000u);
        return;
    case GP_PF_32BPP_ARGB:
        raw_put(f, row, x, c);
        return;
    case GP_PF_32BPP_PARGB:
        raw_put(f, row, x, premul(c));
        return;
    case GP_PF_48BPP_RGB:
        raw_put(f, row, x, (uint64_t)(r * 257) << 32 | (uint64_t)(g * 257) << 16 | (uint64_t)(b * 257));
        return;
    case GP_PF_64BPP_PARGB:
        c = premul(c);
        a = c >> 24;
        r = (c >> 16) & 255;
        g = (c >> 8) & 255;
        b = c & 255;
        /* fall through */
    case GP_PF_64BPP_ARGB:
        raw_put(f, row, x, (uint64_t)(a * 257) << 48 | (uint64_t)(r * 257) << 32 | (uint64_t)(g * 257) << 16 | (uint64_t)(b * 257));
        return;
    }
}

/* the palette a fresh indexed bitmap gets: black/white, the 16 VGA colors, and for 8 bpp the
 * 6x6x6 color cube followed by a gray ramp (GDI+'s fixed halftone palette family) */
static void pal_default(uint32_t f, uint32_t *pal, uint32_t *count, uint32_t *flags)
{
    *flags = 0;
    switch (fmt_bpp(f)) {
    case 1:
        pal[0] = 0xFF000000u;
        pal[1] = 0xFFFFFFFFu;
        *count = 2;
        return;
    case 4: {
        static const uint32_t vga[16] = {0xFF000000u, 0xFF800000u, 0xFF008000u, 0xFF808000u, 0xFF000080u, 0xFF800080u,
                                          0xFF008080u, 0xFFC0C0C0u, 0xFF808080u, 0xFFFF0000u, 0xFF00FF00u, 0xFFFFFF00u,
                                          0xFF0000FFu, 0xFFFF00FFu, 0xFF00FFFFu, 0xFFFFFFFFu};
        memcpy(pal, vga, sizeof vga);
        *count = 16;
        return;
    }
    default: {
        uint32_t n = 0;
        for (int r = 0; r < 6; r++)
            for (int g = 0; g < 6; g++)
                for (int b = 0; b < 6; b++)
                    pal[n++] = 0xFF000000u | (uint32_t)(r * 51) << 16 | (uint32_t)(g * 51) << 8 | (uint32_t)(b * 51);
        for (; n < 256; n++) {
            uint32_t v = (n - 216) * 255 / 39;
            pal[n] = 0xFF000000u | v << 16 | v << 8 | v;
        }
        *count = 256;
        *flags = 4; /* PaletteFlagsHalftone */
        return;
    }
    }
}

/* ---- image objects --------------------------------------------------------------------------- */
static void img_touch(gp_image *im)
{
    free(im->cache);
    im->cache = NULL;
}

static gp_image *img_new_raw(int w, int h, uint32_t fmt, void *scan0, ptrdiff_t stride, GpStatus *st)
{
    gp_image *im = calloc(1, sizeof *im);
    if (!im) {
        *st = GPS_NOMEM;
        return NULL;
    }
    im->kind = K_IMAGE;
    im->w = w;
    im->h = h;
    im->fmt = im->rep_fmt = fmt;
    im->dpi_x = im->dpi_y = 96.0;
    if (scan0) {
        im->data = scan0;
        im->stride = stride;
    } else {
        int64_t rb = row_bytes(w, fmt_bpp(fmt));
        if (rb * h > ((int64_t)1 << 31)) {
            free(im);
            *st = GPS_NOMEM;
            return NULL;
        }
        im->block = calloc(1, (size_t)(rb * h));
        if (!im->block) {
            free(im);
            *st = GPS_NOMEM;
            return NULL;
        }
        im->data = im->block;
        im->stride = (ptrdiff_t)rb;
    }
    if (fmt_indexed(fmt))
        pal_default(fmt, im->pal, &im->pal_count, &im->pal_flags);
    *st = GPS_OK;
    return im;
}

static void anim_unref(gp_anim *a)
{
    if (!a || --a->refs > 0)
        return;
    free(a->store0);
    for (int i = 0; i < a->count; i++)
        free(a->frames[i]);
    free(a->frames);
    free(a->delays);
    free(a);
}

typedef HRESULT(WINAPI *stream_release_fn)(void *);
typedef HRESULT(WINAPI *stream_addref_fn)(void *);

static void img_free(gp_image *im)
{
    if (im->lock.active && im->lock.tmp_owned)
        free(im->lock.tmp);
    free(im->block);
    free(im->cache);
    anim_unref(im->anim);
    if (im->stream)
        ((stream_release_fn)(*(const void ***)im->stream)[2])(im->stream);
    im->kind = 0;
    free(im);
}

static GpStatus img_publish(gp_image *im, gp_image **out)
{
    if (!reg_add(im)) {
        img_free(im);
        return GPS_NOMEM;
    }
    *out = im;
    return GPS_OK;
}

static int img_xy_ok(const gp_image *im, int x, int y) { return x >= 0 && y >= 0 && x < im->w && y < im->h; }
static uint8_t *img_row(const gp_image *im, int y) { return im->data + (ptrdiff_t)y * im->stride; }

static uint32_t img_get(const gp_image *im, int x, int y)
{
    return px_get(im->fmt, img_row(im, y), x, im->pal, im->pal_count);
}

/* the whole image as non-premultiplied ARGB, width * height, row stride = width.  Storage that is
 * already that is used in place; owned storage is converted once and cached; caller memory is
 * converted every time (it may change behind our back) into *tmp, which the caller frees. */
static const uint32_t *img_argb(gp_image *im, uint32_t **tmp)
{
    *tmp = NULL;
    if (im->fmt == GP_PF_32BPP_ARGB && im->stride == (ptrdiff_t)im->w * 4)
        return (const uint32_t *)im->data;
    if (im->cache && im->block)
        return im->cache;
    uint32_t *buf = malloc((size_t)im->w * (size_t)im->h * 4);
    if (!buf)
        return NULL;
    for (int y = 0; y < im->h; y++) {
        const uint8_t *row = img_row(im, y);
        for (int x = 0; x < im->w; x++)
            buf[(size_t)y * (size_t)im->w + (size_t)x] = px_get(im->fmt, row, x, im->pal, im->pal_count);
    }
    if (im->block) {
        im->cache = buf;
        return buf;
    }
    *tmp = buf;
    return buf;
}

static void img_scan_alpha(gp_image *im, const uint32_t *argb)
{
    im->translucent = 0;
    if (!fmt_has_alpha(im->rep_fmt) && !(im->pal_flags & 1))
        return;
    size_t n = (size_t)im->w * (size_t)im->h;
    for (size_t i = 0; i < n; i++) {
        uint32_t a = argb[i] >> 24;
        if (a && a < 255) {
            im->translucent = 1;
            return;
        }
    }
}

/* a decoded file as a bitmap: indexed sources keep indices and palette, other formats the pixel
 * format GDI+ reports for the file (when it can be stored), animation frames are kept */
static GpStatus img_from_decoded(gp_decoded *d, gp_image **out)
{
    uint32_t rep = d->pixel_format, fmt = rep;
    int indexed = fmt_indexed(rep) && d->indices && d->palette_count > 0;
    if (fmt_indexed(rep) && !indexed)
        fmt = GP_PF_32BPP_ARGB;
    else if (!fmt_storable(fmt))
        fmt = GP_PF_32BPP_ARGB;
    GpStatus st;
    gp_image *im = img_new_raw(d->width, d->height, fmt, NULL, 0, &st);
    if (!im)
        return st;
    im->rep_fmt = rep;
    im->loaded = 1;
    im->raw_format = d->format;
    im->dpi_x = d->dpi_x > 0 ? d->dpi_x : 96.0;
    im->dpi_y = d->dpi_y > 0 ? d->dpi_y : 96.0;
    im->dpi_known = d->dpi_x > 0 || d->dpi_y > 0;
    if (indexed) {
        uint32_t n = (uint32_t)d->palette_count;
        if (n > 256)
            n = 256;
        memcpy(im->pal, d->palette, n * 4);
        im->pal_count = n;
        im->pal_flags = d->palette_has_alpha ? 1u : 0u;
        int gray = 1;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t c = im->pal[i];
            if (((c >> 16) & 255) != ((c >> 8) & 255) || ((c >> 8) & 255) != (c & 255))
                gray = 0;
        }
        if (gray) {
            im->pal_flags |= 2; /* PaletteFlagsGrayScale */
            if (d->format == GP_IMG_JPEG)
                im->gray_space = 1;
        }
        for (int y = 0; y < im->h; y++) {
            uint8_t *row = img_row(im, y);
            const uint8_t *src = d->indices + (size_t)y * (size_t)d->width;
            for (int x = 0; x < im->w; x++)
                raw_put(fmt, row, x, src[x] < n ? src[x] : 0);
        }
    } else {
        for (int y = 0; y < im->h; y++) {
            uint8_t *row = img_row(im, y);
            const uint32_t *src = d->pixels + (size_t)y * (size_t)d->width;
            for (int x = 0; x < im->w; x++)
                px_put(fmt, row, x, src[x], im->pal, im->pal_count);
        }
        if (fmt_indexed(rep))
            im->pal_flags = 0;
    }
    img_scan_alpha(im, d->pixels);
    if (d->frame_count > 1 && d->frames && d->delays) {
        gp_anim *a = calloc(1, sizeof *a);
        if (a) {
            a->frames = calloc((size_t)d->frame_count, sizeof *a->frames);
            a->delays = malloc((size_t)d->frame_count * sizeof(int));
        }
        if (!a || !a->frames || !a->delays) {
            if (a) {
                free(a->frames);
                free(a->delays);
                free(a);
            }
            img_free(im);
            return GPS_NOMEM;
        }
        a->refs = 1;
        a->count = d->frame_count;
        a->loop = d->loop_count;
        memcpy(a->delays, d->delays, (size_t)d->frame_count * sizeof(int));
        size_t bytes = (size_t)d->width * (size_t)d->height * 4;
        for (int i = 0; i < d->frame_count; i++) {
            if (i == 0 || d->frames[i] == d->pixels) {
                a->frames[i] = malloc(bytes);
                if (a->frames[i])
                    memcpy(a->frames[i], d->pixels, bytes);
            } else {
                a->frames[i] = d->frames[i];
                d->frames[i] = NULL; /* now owned by the animation */
            }
            if (!a->frames[i]) {
                a->count = i;
                anim_unref(a);
                img_free(im);
                return GPS_NOMEM;
            }
        }
        if (indexed) {
            a->store0_size = (size_t)im->stride * (size_t)im->h;
            a->store0 = malloc(a->store0_size);
            if (a->store0)
                memcpy(a->store0, im->block, a->store0_size);
            memcpy(a->pal0, im->pal, sizeof a->pal0);
            a->pal0_count = im->pal_count;
            a->pal0_flags = im->pal_flags;
        }
        im->anim = a;
    }
    return img_publish(im, out);
}

static GpStatus status_of_decode(int rc, int from_file)
{
    if (rc == GP_DEC_NO_MEMORY)
        return GPS_NOMEM;
    /* undecodable data: see the status mapping in the file header */
    return from_file ? GPS_NOMEM : GPS_INVALID;
}

static GpStatus decode_bytes(const uint8_t *data, size_t len, int from_file, gp_image **out)
{
    gp_decoded d;
    int rc = gp_decode_any(data, len, &d);
    if (rc != GP_DEC_OK)
        return status_of_decode(rc, from_file);
    GpStatus st = img_from_decoded(&d, out);
    gp_decoded_free(&d);
    return st;
}

/* ---- loading: streams and files ---------------------------------------------------------------- */
typedef HRESULT(WINAPI *stream_read_fn)(void *, void *, ULONG, ULONG *);
typedef HRESULT(WINAPI *stream_seek_fn)(void *, LONGLONG, DWORD, ULONGLONG *);
typedef HRESULT(WINAPI *stream_stat_fn)(void *, void *, DWORD);

#define IMG_MAX_BYTES ((size_t)1 << 30)

/* all bytes from the stream's current position to its end */
static int stream_read_all(void *s, uint8_t **out, size_t *len)
{
    const void *const *vt = *(const void *const *)s;
    stream_read_fn rd = (stream_read_fn)vt[3];
    stream_seek_fn seek = (stream_seek_fn)vt[5];
    stream_stat_fn stat = (stream_stat_fn)vt[12];
    size_t cap = 1 << 16;
    uint8_t statbuf[96];
    memset(statbuf, 0, sizeof statbuf);
    ULONGLONG pos = 0;
    if (seek(s, 0, 1 /* STREAM_SEEK_CUR */, &pos) >= 0 && stat(s, statbuf, 1 /* STATFLAG_NONAME */) >= 0) {
        ULONGLONG size;
        memcpy(&size, statbuf + (AW_X86 ? 8 : 16), 8); /* STATSTG.cbSize */
        if (size > pos && size - pos < IMG_MAX_BYTES)
            cap = (size_t)(size - pos) + 1;
    }
    uint8_t *buf = malloc(cap);
    size_t n = 0;
    if (!buf)
        return 0;
    for (;;) {
        if (n == cap) {
            if (cap >= IMG_MAX_BYTES) {
                free(buf);
                return 0;
            }
            uint8_t *nb = realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                return 0;
            }
            buf = nb;
            cap *= 2;
        }
        ULONG got = 0, want = (ULONG)((cap - n) > (1u << 24) ? (1u << 24) : (cap - n));
        HRESULT hr = rd(s, buf + n, want, &got);
        if (hr < 0) {
            free(buf);
            return 0;
        }
        if (!got)
            break;
        n += got;
    }
    *out = buf;
    *len = n;
    return 1;
}

static GpStatus load_stream(void *stream, gp_image **out)
{
    if (!stream || !out)
        return GPS_INVALID;
    uint8_t *data;
    size_t len;
    if (!stream_read_all(stream, &data, &len))
        return GPS_INVALID;
    GpStatus st = len ? decode_bytes(data, len, 0, out) : GPS_INVALID;
    free(data);
    if (st == GPS_OK) {
        /* GDI+ keeps the stream for the life of the image */
        gp_image *im = *out;
        ((stream_addref_fn)(*(const void ***)stream)[1])(stream);
        im->stream = stream;
    }
    return st;
}

static GpStatus read_file(const WCHAR *path, uint8_t **data, size_t *len)
{
    if (!path)
        return GPS_INVALID;
    char *u = aw_unix_pathW(path);
    FILE *f = u ? fopen(u, "rb") : NULL;
    int e = errno;
    struct stat sb;
    int isdir = f && fstat(fileno(f), &sb) == 0 && S_ISDIR(sb.st_mode);
    free(u);
    if (!f || isdir) {
        if (f)
            fclose(f);
        if (isdir)
            return GPS_ACCESSDENIED;
        return e == ENOENT || e == ENOTDIR ? GPS_FILENOTFOUND : e == EACCES || e == EPERM ? GPS_ACCESSDENIED : GPS_WIN32;
    }
    size_t cap = 1 << 16, n = 0;
    uint8_t *buf = malloc(cap);
    while (buf) {
        if (n == cap) {
            if (cap >= IMG_MAX_BYTES) {
                free(buf);
                fclose(f);
                return GPS_NOMEM;
            }
            uint8_t *nb = realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
            cap *= 2;
        }
        size_t got = fread(buf + n, 1, cap - n, f);
        if (!got)
            break;
        n += got;
    }
    int err = ferror(f);
    fclose(f);
    if (!buf)
        return GPS_NOMEM;
    if (err) {
        free(buf);
        return GPS_WIN32;
    }
    *data = buf;
    *len = n;
    return GPS_OK;
}

static GpStatus load_file(const WCHAR *path, gp_image **out)
{
    if (!path || !out)
        return GPS_INVALID;
    uint8_t *data;
    size_t len;
    GpStatus st = read_file(path, &data, &len);
    if (st != GPS_OK)
        return st;
    st = decode_bytes(data, len, 1, out);
    free(data);
    return st;
}

API(gdiplus, int, GdipCreateBitmapFromStream, (void *stream, gp_image **bitmap))
{
    NEED_INIT();
    return load_stream(stream, bitmap);
}

API(gdiplus, int, GdipCreateBitmapFromStreamICM, (void *stream, gp_image **bitmap))
{
    NEED_INIT();
    return load_stream(stream, bitmap);
}

API(gdiplus, int, GdipLoadImageFromStream, (void *stream, gp_image **image))
{
    NEED_INIT();
    return load_stream(stream, image);
}

API(gdiplus, int, GdipLoadImageFromStreamICM, (void *stream, gp_image **image))
{
    NEED_INIT();
    return load_stream(stream, image);
}

API(gdiplus, int, GdipCreateBitmapFromFile, (const WCHAR *filename, gp_image **bitmap))
{
    NEED_INIT();
    return load_file(filename, bitmap);
}

API(gdiplus, int, GdipCreateBitmapFromFileICM, (const WCHAR *filename, gp_image **bitmap))
{
    NEED_INIT();
    return load_file(filename, bitmap);
}

API(gdiplus, int, GdipLoadImageFromFile, (const WCHAR *filename, gp_image **image))
{
    NEED_INIT();
    return load_file(filename, image);
}

API(gdiplus, int, GdipLoadImageFromFileICM, (const WCHAR *filename, gp_image **image))
{
    NEED_INIT();
    return load_file(filename, image);
}

/* ---- creating bitmaps ---------------------------------------------------------------------------- */
API(gdiplus, int, GdipCreateBitmapFromScan0, (int width, int height, int stride, int format, void *scan0, gp_image **bitmap))
{
    NEED_INIT();
    if (!bitmap)
        return GPS_INVALID;
    *bitmap = NULL;
    if (width <= 0 || height <= 0)
        return GPS_INVALID;
    uint32_t f = (uint32_t)format;
    if (f == PF_DONTCARE)
        f = GP_PF_32BPP_ARGB;
    if (f == GP_PF_16BPP_GRAYSCALE)
        return GPS_NOTIMPL;
    if (!fmt_storable(f))
        return GPS_INVALID;
    if (scan0) {
        if (!stride || (stride & 3))
            return GPS_INVALID;
        int64_t need = ((int64_t)width * fmt_bpp(f) + 7) / 8, as = stride < 0 ? -(int64_t)stride : stride;
        if (as < need)
            return GPS_INVALID;
    }
    GpStatus st;
    gp_image *im = img_new_raw(width, height, f, scan0, stride, &st);
    if (!im)
        return st;
    return img_publish(im, bitmap);
}

/* a copy of a packed DIB whose bits are elsewhere, as one buffer gp_decode_dib can read */
static GpStatus dib_decode_split(const uint8_t *info, const uint8_t *bits, gp_decoded *d)
{
    uint32_t hs;
    memcpy(&hs, info, 4);
    int64_t w, h;
    uint32_t bpp, comp = 0, clr = 0, sizeimg = 0;
    if (hs == 12) {
        uint16_t v[4];
        memcpy(v, info + 4, 8);
        w = v[0];
        h = v[1];
        bpp = v[3];
    } else if (hs >= 40) {
        int32_t iw, ih;
        uint16_t b16;
        memcpy(&iw, info + 4, 4);
        memcpy(&ih, info + 8, 4);
        memcpy(&b16, info + 14, 2);
        memcpy(&comp, info + 16, 4);
        memcpy(&sizeimg, info + 20, 4);
        memcpy(&clr, info + 32, 4);
        w = iw;
        h = ih < 0 ? -(int64_t)ih : ih;
        bpp = b16;
    } else
        return GPS_INVALID;
    if (w <= 0 || h <= 0 || w > 65536 || h > 65536 || !bpp || bpp > 32)
        return GPS_INVALID;
    size_t hdr = hs;
    if (bpp <= 8) {
        uint32_t n = clr ? clr : 1u << bpp;
        if (n > 256)
            n = 256;
        hdr += (size_t)n * (hs == 12 ? 3 : 4);
    } else if (hs == 40 && comp == 3) {
        hdr += 12;
    } else if (hs == 40 && comp == 6) {
        hdr += 16;
    }
    size_t bsz = (size_t)row_bytes((int)w, (int)bpp) * (size_t)h;
    if (comp == 1 || comp == 2 || comp == 4 || comp == 5) { /* RLE, JPEG, PNG: the header says how big */
        if (!sizeimg)
            return GPS_INVALID;
        bsz = sizeimg;
    }
    uint8_t *buf = malloc(hdr + bsz);
    if (!buf)
        return GPS_NOMEM;
    memcpy(buf, info, hdr);
    memcpy(buf + hdr, bits, bsz);
    int rc = gp_decode_dib(buf, hdr + bsz, 0, d);
    free(buf);
    if (rc != GP_DEC_OK)
        return rc == GP_DEC_NO_MEMORY ? GPS_NOMEM : GPS_INVALID;
    return GPS_OK;
}

API(gdiplus, int, GdipCreateBitmapFromGdiDib, (const void *info, void *bits, gp_image **bitmap))
{
    NEED_INIT();
    if (!info || !bits || !bitmap)
        return GPS_INVALID;
    gp_decoded d;
    GpStatus st = dib_decode_split(info, bits, &d);
    if (st != GPS_OK)
        return st;
    st = img_from_decoded(&d, bitmap);
    gp_decoded_free(&d);
    if (st == GPS_OK) { /* an in-memory bitmap, not a loaded file */
        (*bitmap)->raw_format = 0;
        (*bitmap)->loaded = 0;
        (*bitmap)->dpi_known = 0;
    }
    return st;
}

API(gdiplus, int, GdipCreateBitmapFromResource, (HINSTANCE inst, const WCHAR *name, gp_image **bitmap))
{
    NEED_INIT();
    if (!name || !bitmap)
        return GPS_INVALID;
    uint32_t size = 0;
    uint8_t *res = aw_find_resource(inst, (const void *)(uintptr_t)2 /* RT_BITMAP */, name, &size);
    if (!res || size < 12)
        return GPS_INVALID;
    gp_decoded d;
    int rc = gp_decode_dib(res, size, 0, &d);
    if (rc != GP_DEC_OK)
        return rc == GP_DEC_NO_MEMORY ? GPS_NOMEM : GPS_INVALID;
    GpStatus st = img_from_decoded(&d, bitmap);
    gp_decoded_free(&d);
    if (st == GPS_OK) { /* an in-memory bitmap, not a loaded file */
        (*bitmap)->raw_format = 0;
        (*bitmap)->loaded = 0;
        (*bitmap)->dpi_known = 0;
    }
    return st;
}

API(gdiplus, int, GdipCreateBitmapFromHBITMAP, (HBITMAP hbm, HPALETTE pal, gp_image **bitmap))
{
    (void)pal; /* palettes only matter for palette-indexed DDBs, which the runtime stores as RGB */
    NEED_INIT();
    if (!bitmap)
        return GPS_INVALID;
    aw_surface *s = hbm ? gdi_bitmap_surface(hbm) : NULL;
    if (!s || s->w <= 0 || s->h <= 0)
        return GPS_INVALID;
    GpStatus st;
    /* like Bitmap::FromHBITMAP: an RGB image, the alpha byte of a 32 bpp DIB is not read */
    gp_image *im = img_new_raw(s->w, s->h, GP_PF_32BPP_RGB, NULL, 0, &st);
    if (!im)
        return st;
    for (int y = 0; y < s->h; y++) {
        uint32_t *dst = (uint32_t *)img_row(im, y);
        const uint32_t *src = surface_row(s, y);
        for (int x = 0; x < s->w; x++)
            dst[x] = 0xFF000000u | (src[x] & 0x00FFFFFFu);
    }
    return img_publish(im, bitmap);
}

/* an HICON is a pointer to the runtime's icon record: refuse one that is not even mapped */
static int ptr_mapped(const void *p)
{
    unsigned char v;
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)4095;
    return p && mincore((void *)a, 4096, &v) == 0;
}

API(gdiplus, int, GdipCreateBitmapFromHICON, (HICON hicon, gp_image **bitmap))
{
    NEED_INIT();
    if (!bitmap || !ptr_mapped(hicon))
        return GPS_INVALID;
    aw_icon *ic = aw_icon_from_handle(hicon);
    if (!ic || !ic->argb || ic->w <= 0 || ic->h <= 0)
        return GPS_INVALID;
    GpStatus st;
    gp_image *im = img_new_raw(ic->w, ic->h, GP_PF_32BPP_ARGB, NULL, 0, &st);
    if (!im)
        return st;
    memcpy(im->data, ic->argb, (size_t)ic->w * (size_t)ic->h * 4);
    return img_publish(im, bitmap);
}

/* ---- Graphics: object life ---------------------------------------------------------------------- */
static gp_graphics *gfx_new(void)
{
    gp_graphics *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    g->kind = K_GRAPHICS;
    g->unit = UNIT_PIXEL;
    g->scale = 1.0f;
    g->interp = 3; /* InterpolationModeBilinear */
    g->smooth = 0;
    g->comp_mode = 0;
    g->comp_quality = 0;
    g->pixoff = 0;
    g->dpi_x = g->dpi_y = 96.0f;
    return g;
}

static GpStatus gfx_publish(gp_graphics *g, gp_graphics **out)
{
    if (!reg_add(g)) {
        free(g);
        return GPS_NOMEM;
    }
    *out = g;
    return GPS_OK;
}

static GpStatus create_from_hdc(HDC hdc, gp_graphics **graphics)
{
    if (!graphics)
        return GPS_INVALID;
    *graphics = NULL;
    if (!hdc || !gdi_get_dc(hdc))
        return GPS_NOMEM; /* GDI+ answers OutOfMemory for a missing or invalid DC */
    gp_graphics *g = gfx_new();
    if (!g)
        return GPS_NOMEM;
    g->hdc = hdc;
    return gfx_publish(g, graphics);
}

API(gdiplus, int, GdipCreateFromHDC, (HDC hdc, gp_graphics **graphics))
{
    NEED_INIT();
    return create_from_hdc(hdc, graphics);
}

API(gdiplus, int, GdipCreateFromHDC2, (HDC hdc, HANDLE device, gp_graphics **graphics))
{
    (void)device; /* a device token only selects a printer / display; there is one display */
    NEED_INIT();
    return create_from_hdc(hdc, graphics);
}

API(gdiplus, int, GdipCreateFromHWND, (HWND hwnd, gp_graphics **graphics))
{
    NEED_INIT();
    if (!graphics)
        return GPS_INVALID;
    *graphics = NULL;
    HDC dc = __aw_user32_GetDC(hwnd);
    if (!dc || !gdi_get_dc(dc))
        return GPS_NOMEM;
    gp_graphics *g = gfx_new();
    if (!g) {
        __aw_user32_ReleaseDC(hwnd, dc);
        return GPS_NOMEM;
    }
    g->hdc = dc;
    g->hwnd = hwnd;
    g->own_dc = 1;
    return gfx_publish(g, graphics);
}

API(gdiplus, int, GdipGetImageGraphicsContext, (gp_image *image, gp_graphics **graphics))
{
    NEED_INIT();
    if (!graphics)
        return GPS_INVALID;
    gp_image *im = IMG(image);
    if (!im)
        return GPS_INVALID;
    /* GDI+ cannot draw into indexed or 16 bpp gray bitmaps */
    if (fmt_indexed(im->fmt) || im->rep_fmt == GP_PF_16BPP_GRAYSCALE)
        return GPS_NOMEM;
    gp_graphics *g = gfx_new();
    if (!g)
        return GPS_NOMEM;
    g->img = im;
    g->dpi_x = (float)im->dpi_x;
    g->dpi_y = (float)im->dpi_y;
    im->gfx_refs++;
    return gfx_publish(g, graphics);
}

static void gfx_drop_tmp(gp_graphics *g)
{
    if (g->tmp_dc) {
        if (g->tmp_old)
            __aw_gdi32_SelectObject(g->tmp_dc, g->tmp_old);
        __aw_gdi32_DeleteDC(g->tmp_dc);
    }
    if (g->tmp_bmp)
        __aw_gdi32_DeleteObject(g->tmp_bmp);
    free(g->tmp_orig);
    g->tmp_dc = NULL;
    g->tmp_bmp = g->tmp_old = NULL;
    g->tmp_bits = g->tmp_orig = NULL;
}

API(gdiplus, int, GdipDeleteGraphics, (gp_graphics *graphics))
{
    NEED_INIT();
    gp_graphics *g = GFX(graphics);
    if (!g)
        return GPS_INVALID;
    reg_del(g);
    if (g->dc_out && g->img)
        gfx_drop_tmp(g);
    if (g->own_dc)
        __aw_user32_ReleaseDC(g->hwnd, g->hdc);
    if (g->img && --g->img->gfx_refs == 0 && g->img->zombie)
        img_free(g->img);
    g->kind = 0;
    free(g);
    return GPS_OK;
}

API(gdiplus, int, GdipDisposeImage, (gp_image *image))
{
    NEED_INIT();
    gp_image *im = IMG(image);
    if (!im)
        return image ? GPS_BUSY : GPS_INVALID; /* a stale pointer is "busy", as for a disposed object */
    reg_del(im);
    if (im->gfx_refs > 0) {
        im->zombie = 1; /* a Graphics still draws into it: freed with the last one */
        return GPS_OK;
    }
    img_free(im);
    return GPS_OK;
}

/* ---- image queries --------------------------------------------------------------------------------- */
#define GET_IMG(var, p)                                                                                    \
    NEED_INIT();                                                                                           \
    gp_image *var = IMG(p);                                                                                \
    if (!var)                                                                                              \
        return GPS_INVALID

API(gdiplus, int, GdipGetImageType, (gp_image *image, int *type))
{
    GET_IMG(im, image);
    if (!type)
        return GPS_INVALID;
    *type = 1; /* ImageTypeBitmap */
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageWidth, (gp_image *image, UINT *width))
{
    GET_IMG(im, image);
    if (!width)
        return GPS_INVALID;
    *width = (UINT)im->w;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageHeight, (gp_image *image, UINT *height))
{
    GET_IMG(im, image);
    if (!height)
        return GPS_INVALID;
    *height = (UINT)im->h;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageDimension, (gp_image *image, float *width, float *height))
{
    GET_IMG(im, image);
    if (!width || !height)
        return GPS_INVALID;
    *width = (float)im->w;
    *height = (float)im->h;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageBounds, (gp_image *image, GpRectF *rect, int *unit))
{
    GET_IMG(im, image);
    if (!rect || !unit)
        return GPS_INVALID;
    rect->X = rect->Y = 0;
    rect->Width = (float)im->w;
    rect->Height = (float)im->h;
    *unit = UNIT_PIXEL;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImagePixelFormat, (gp_image *image, int *format))
{
    GET_IMG(im, image);
    if (!format)
        return GPS_INVALID;
    *format = (int)im->rep_fmt;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageRawFormat, (gp_image *image, GpGUID *format))
{
    GET_IMG(im, image);
    if (!format)
        return GPS_INVALID;
    switch (im->raw_format) {
    case GP_IMG_PNG: *format = FMT_PNG; break;
    case GP_IMG_BMP: *format = FMT_BMP; break;
    case GP_IMG_JPEG: *format = FMT_JPEG; break;
    case GP_IMG_GIF: *format = FMT_GIF; break;
    case GP_IMG_ICO: *format = FMT_ICON; break;
    default: *format = FMT_MEMBMP; break;
    }
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageFlags, (gp_image *image, UINT *flags))
{
    GET_IMG(im, image);
    if (!flags)
        return GPS_INVALID;
    UINT f = 0;
    if (fmt_has_alpha(im->rep_fmt) || (im->pal_flags & 1))
        f |= 0x2; /* ImageFlagsHasAlpha */
    if (im->translucent)
        f |= 0x4; /* ImageFlagsHasTranslucent */
    if (im->loaded) {
        f |= im->gray_space ? 0x40u : 0x10u; /* ColorSpaceGRAY / ColorSpaceRGB */
        f |= 0x2000u;                        /* HasRealPixelSize */
        if (im->dpi_known)
            f |= 0x1000u; /* HasRealDPI: the file stated a resolution */
        f |= 0x10000u;    /* ReadOnly */
    }
    *flags = f;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageHorizontalResolution, (gp_image *image, float *res))
{
    GET_IMG(im, image);
    if (!res)
        return GPS_INVALID;
    *res = (float)im->dpi_x;
    return GPS_OK;
}

API(gdiplus, int, GdipGetImageVerticalResolution, (gp_image *image, float *res))
{
    GET_IMG(im, image);
    if (!res)
        return GPS_INVALID;
    *res = (float)im->dpi_y;
    return GPS_OK;
}

API(gdiplus, int, GdipBitmapSetResolution, (gp_image *image, float xdpi, float ydpi))
{
    GET_IMG(im, image);
    if (!(xdpi > 0) || !(ydpi > 0))
        return GPS_INVALID;
    im->dpi_x = xdpi;
    im->dpi_y = ydpi;
    return GPS_OK;
}

API(gdiplus, int, GdipImageForceValidation, (gp_image *image))
{
    GET_IMG(im, image);
    return GPS_OK;
}

/* palettes */
API(gdiplus, int, GdipGetImagePaletteSize, (gp_image *image, int *size))
{
    GET_IMG(im, image);
    if (!size)
        return GPS_INVALID;
    *size = 8 + (fmt_indexed(im->rep_fmt) ? 4 * (int)im->pal_count : 0);
    return GPS_OK;
}

API(gdiplus, int, GdipGetImagePalette, (gp_image *image, GpColorPalette *palette, int size))
{
    GET_IMG(im, image);
    if (!palette)
        return GPS_INVALID;
    if (!fmt_indexed(im->rep_fmt) || !im->pal_count)
        return GPS_GENERIC;
    int need = 8 + 4 * (int)im->pal_count;
    if (size < need)
        return GPS_INSUFFICIENT;
    palette->Flags = im->pal_flags;
    palette->Count = im->pal_count;
    memcpy(palette->Entries, im->pal, im->pal_count * 4);
    return GPS_OK;
}

API(gdiplus, int, GdipSetImagePalette, (gp_image *image, const GpColorPalette *palette))
{
    GET_IMG(im, image);
    if (!palette)
        return GPS_INVALID;
    if (!fmt_indexed(im->fmt))
        return GPS_GENERIC;
    if (!palette->Count || palette->Count > 256u || palette->Count > (1u << fmt_bpp(im->fmt)))
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_WRONGSTATE;
    memcpy(im->pal, palette->Entries, palette->Count * 4);
    im->pal_count = palette->Count;
    im->pal_flags = palette->Flags;
    img_touch(im);
    return GPS_OK;
}

/* GdipInitializePalette: the fixed palettes (custom / black-white / halftone cubes / gray) */
API(gdiplus, int, GdipInitializePalette, (GpColorPalette *palette, int type, int count, BOOL optimal, gp_image *image))
{
    (void)optimal;
    NEED_INIT();
    if (!palette)
        return GPS_INVALID;
    (void)image;
    uint32_t n = 0;
    palette->Flags = 0;
    switch (type) {
    case 0: /* PaletteTypeCustom */
        if (count < 0 || count > 256)
            return GPS_INVALID;
        palette->Count = (UINT)count;
        memset(palette->Entries, 0, (size_t)count * 4);
        return GPS_OK;
    case 1: /* FixedBW */
        palette->Entries[0] = 0xFF000000u;
        palette->Entries[1] = 0xFFFFFFFFu;
        palette->Count = 2;
        return GPS_OK;
    case 2: /* FixedHalftone8 */
        for (int i = 0; i < 8; i++)
            palette->Entries[n++] = 0xFF000000u | ((i & 1) ? 0xFF0000u : 0) | ((i & 2) ? 0xFF00u : 0) | ((i & 4) ? 0xFFu : 0);
        palette->Count = n;
        palette->Flags = 4;
        return GPS_OK;
    case 3: case 4: case 5: case 6: { /* 27, 64, 125, 216: n x n x n cubes */
        static const int side[] = {0, 0, 0, 3, 4, 5, 6};
        int s = side[type];
        for (int r = 0; r < s; r++)
            for (int g = 0; g < s; g++)
                for (int b = 0; b < s; b++)
                    palette->Entries[n++] = 0xFF000000u | (uint32_t)(r * 255 / (s - 1)) << 16 |
                                            (uint32_t)(g * 255 / (s - 1)) << 8 | (uint32_t)(b * 255 / (s - 1));
        palette->Count = n;
        palette->Flags = 4;
        return GPS_OK;
    }
    case 7: case 8: { /* 252 / 256 halftone */
        uint32_t tmp[256], cnt, fl;
        pal_default(GP_PF_8BPP_INDEXED, tmp, &cnt, &fl);
        palette->Count = type == 7 ? 252 : 256;
        memcpy(palette->Entries, tmp, palette->Count * 4);
        palette->Flags = 4;
        return GPS_OK;
    }
    }
    return GPS_NOTIMPL; /* PaletteTypeOptimal needs an image histogram */
}

/* frames and properties */
API(gdiplus, int, GdipImageGetFrameDimensionsCount, (gp_image *image, UINT *count))
{
    GET_IMG(im, image);
    if (!count)
        return GPS_INVALID;
    *count = 1;
    return GPS_OK;
}

API(gdiplus, int, GdipImageGetFrameDimensionsList, (gp_image *image, GpGUID *ids, UINT count))
{
    GET_IMG(im, image);
    if (!ids || count != 1)
        return GPS_INVALID;
    *ids = im->anim ? DIM_TIME : DIM_PAGE;
    return GPS_OK;
}

static int dim_matches(const gp_image *im, const GpGUID *dim)
{
    return !memcmp(dim, im->anim ? &DIM_TIME : &DIM_PAGE, sizeof *dim);
}

API(gdiplus, int, GdipImageGetFrameCount, (gp_image *image, const GpGUID *dim, UINT *count))
{
    GET_IMG(im, image);
    if (!dim || !count)
        return GPS_INVALID;
    if (!dim_matches(im, dim))
        return GPS_WIN32;
    *count = im->anim ? (UINT)im->anim->count : 1;
    return GPS_OK;
}

/* An indexed frame: GIF frames carry their own palettes, so the image's palette becomes the
 * colors of the composed frame (in order of first use) and the indices point into it.  A frame
 * with more than 256 colors keeps the first 256 and maps the rest to the nearest. */
static void frame_to_indices(gp_image *im, const uint32_t *argb)
{
    uint32_t pal[256], n = 0, last = 0, lastidx = 0;
    int have = 0, has_alpha = 0;
    size_t cnt = (size_t)im->w * (size_t)im->h;
    for (size_t i = 0; i < cnt; i++) {
        uint32_t c = argb[i];
        if (have && c == last)
            continue;
        last = c;
        have = 1;
        uint32_t k = 0;
        while (k < n && pal[k] != c)
            k++;
        if (k == n && n < 256)
            pal[n++] = c;
        if ((c >> 24) != 255)
            has_alpha = 1;
    }
    have = 0;
    for (int y = 0; y < im->h; y++) {
        uint8_t *row = img_row(im, y);
        for (int x = 0; x < im->w; x++) {
            uint32_t c = argb[(size_t)y * (size_t)im->w + (size_t)x];
            if (!have || c != last) {
                lastidx = pal_nearest(pal, n, c);
                last = c;
                have = 1;
            }
            raw_put(im->fmt, row, x, lastidx);
        }
    }
    memcpy(im->pal, pal, n * 4);
    im->pal_count = n;
    im->pal_flags = has_alpha ? 1u : 0u;
}

API(gdiplus, int, GdipImageSelectActiveFrame, (gp_image *image, const GpGUID *dim, UINT index))
{
    GET_IMG(im, image);
    if (!dim)
        return GPS_INVALID;
    if (!dim_matches(im, dim))
        return GPS_WIN32;
    UINT n = im->anim ? (UINT)im->anim->count : 1;
    if (index >= n)
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_WRONGSTATE;
    if (!im->anim || (int)index == im->cur_frame)
        return GPS_OK;
    const uint32_t *fr = im->anim->frames[index];
    gp_anim *an = im->anim;
    if (fmt_indexed(im->fmt) && index == 0 && an->store0 && im->block && an->store0_size == (size_t)im->stride * (size_t)im->h) {
        memcpy(im->block, an->store0, an->store0_size);
        memcpy(im->pal, an->pal0, sizeof im->pal);
        im->pal_count = an->pal0_count;
        im->pal_flags = an->pal0_flags;
    } else if (fmt_indexed(im->fmt)) {
        frame_to_indices(im, fr);
    } else {
        for (int y = 0; y < im->h; y++) {
            uint8_t *row = img_row(im, y);
            for (int x = 0; x < im->w; x++)
                px_put(im->fmt, row, x, fr[(size_t)y * (size_t)im->w + (size_t)x], im->pal, im->pal_count);
        }
    }
    im->cur_frame = (int)index;
    img_touch(im);
    return GPS_OK;
}

/* the properties animation code reads: PropertyTagFrameDelay (0x5100, LONG per frame, 1/100 s)
 * and PropertyTagLoopCount (0x5101, SHORT, 0 = forever) of an animated GIF; a GIF without a loop
 * extension plays once and has no loop count item */
#define PROP_FRAMEDELAY 0x5100u
#define PROP_LOOPCOUNT 0x5101u

static int has_loop(const gp_image *im) { return im->anim && im->anim->loop >= 0; }

static int prop_count(const gp_image *im) { return im->anim ? 1 + has_loop(im) : 0; }

static ULONG prop_len(const gp_image *im, uint32_t id) { return id == PROP_FRAMEDELAY ? 4u * (ULONG)im->anim->count : 2u; }

static int prop_exists(const gp_image *im, uint32_t id)
{
    return im->anim && (id == PROP_FRAMEDELAY || (id == PROP_LOOPCOUNT && has_loop(im)));
}

static void prop_fill(const gp_image *im, uint32_t id, GpPropertyItem *it, uint8_t *value)
{
    it->id = id;
    it->length = prop_len(im, id);
    it->value = value;
    if (id == PROP_FRAMEDELAY) {
        it->type = 4; /* PropertyTagTypeLong */
        for (int i = 0; i < im->anim->count; i++) {
            uint32_t d = (uint32_t)im->anim->delays[i];
            memcpy(value + 4 * i, &d, 4);
        }
    } else {
        it->type = 3; /* PropertyTagTypeShort */
        uint16_t l = (uint16_t)im->anim->loop;
        memcpy(value, &l, 2);
    }
}

API(gdiplus, int, GdipGetPropertyCount, (gp_image *image, UINT *count))
{
    GET_IMG(im, image);
    if (!count)
        return GPS_INVALID;
    *count = (UINT)prop_count(im);
    return GPS_OK;
}

API(gdiplus, int, GdipGetPropertyIdList, (gp_image *image, UINT num, uint32_t *list))
{
    GET_IMG(im, image);
    if (!list && num)
        return GPS_INVALID;
    if ((int)num != prop_count(im))
        return GPS_INVALID;
    if (im->anim) {
        list[0] = PROP_FRAMEDELAY;
        if (has_loop(im))
            list[1] = PROP_LOOPCOUNT;
    }
    return GPS_OK;
}

API(gdiplus, int, GdipGetPropertyItemSize, (gp_image *image, uint32_t id, UINT *size))
{
    GET_IMG(im, image);
    if (!size)
        return GPS_INVALID;
    if (!prop_exists(im, id))
        return GPS_PROPNOTFOUND;
    *size = (UINT)sizeof(GpPropertyItem) + prop_len(im, id);
    return GPS_OK;
}

API(gdiplus, int, GdipGetPropertyItem, (gp_image *image, uint32_t id, UINT size, GpPropertyItem *item))
{
    GET_IMG(im, image);
    if (!item)
        return GPS_INVALID;
    if (!prop_exists(im, id))
        return GPS_PROPNOTFOUND;
    if (size != sizeof(GpPropertyItem) + prop_len(im, id))
        return GPS_INVALID;
    prop_fill(im, id, item, (uint8_t *)(item + 1));
    return GPS_OK;
}

API(gdiplus, int, GdipGetPropertySize, (gp_image *image, UINT *total, UINT *num))
{
    GET_IMG(im, image);
    if (!total || !num)
        return GPS_INVALID;
    UINT t = 0;
    if (im->anim)
        t = (UINT)prop_count(im) * (UINT)sizeof(GpPropertyItem) + prop_len(im, PROP_FRAMEDELAY) +
            (has_loop(im) ? prop_len(im, PROP_LOOPCOUNT) : 0);
    *total = t;
    *num = (UINT)prop_count(im);
    return GPS_OK;
}

API(gdiplus, int, GdipGetAllPropertyItems, (gp_image *image, UINT total, UINT num, GpPropertyItem *items))
{
    GET_IMG(im, image);
    if (!items && num)
        return GPS_INVALID;
    UINT t = 0;
    if (im->anim)
        t = (UINT)prop_count(im) * (UINT)sizeof(GpPropertyItem) + prop_len(im, PROP_FRAMEDELAY) +
            (has_loop(im) ? prop_len(im, PROP_LOOPCOUNT) : 0);
    if (total != t || (int)num != prop_count(im))
        return GPS_INVALID;
    if (im->anim) {
        uint8_t *v = (uint8_t *)(items + prop_count(im));
        prop_fill(im, PROP_FRAMEDELAY, &items[0], v);
        v += items[0].length;
        if (has_loop(im))
            prop_fill(im, PROP_LOOPCOUNT, &items[1], v);
    }
    return GPS_OK;
}

/* ---- pixels --------------------------------------------------------------------------------------- */
API(gdiplus, int, GdipBitmapGetPixel, (gp_image *image, int x, int y, ARGB *color))
{
    GET_IMG(im, image);
    if (!color || !img_xy_ok(im, x, y))
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_WRONGSTATE;
    *color = img_get(im, x, y);
    return GPS_OK;
}

API(gdiplus, int, GdipBitmapSetPixel, (gp_image *image, int x, int y, ARGB color))
{
    GET_IMG(im, image);
    if (!img_xy_ok(im, x, y))
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_WRONGSTATE;
    /* an indexed bitmap takes the nearest palette entry */
    px_put(im->fmt, img_row(im, y), x, color, im->pal, im->pal_count);
    img_touch(im);
    return GPS_OK;
}

/* Can pixels of image `im` be handed out as `dst` / read back from `dst`?  Indexed output needs an
 * indexed source whose indices fit; everything else converts through ARGB. */
static int conv_to_ok(const gp_image *im, uint32_t dst)
{
    if (!fmt_storable(dst))
        return 0;
    if (fmt_indexed(dst))
        return fmt_indexed(im->fmt) && fmt_bpp(im->fmt) <= fmt_bpp(dst);
    return 1;
}

/* r of src converted to format f into dst (row stride dstride) */
static void convert_rect(const gp_image *src, const GpRect *r, uint32_t f, uint8_t *dst, ptrdiff_t dstride)
{
    int idx_copy = fmt_indexed(f) && fmt_indexed(src->fmt);
    for (int y = 0; y < r->Height; y++) {
        const uint8_t *srow = img_row(src, r->Y + y);
        uint8_t *drow = dst + (ptrdiff_t)y * dstride;
        for (int x = 0; x < r->Width; x++) {
            if (idx_copy)
                raw_put(f, drow, x, raw_get(src->fmt, srow, r->X + x));
            else
                px_put(f, drow, x, px_get(src->fmt, srow, r->X + x, src->pal, src->pal_count), NULL, 0);
        }
    }
}

/* the reverse: a buffer in format f written back into r of the bitmap */
static void store_rect(gp_image *im, const GpRect *r, uint32_t f, const uint8_t *src, ptrdiff_t sstride)
{
    int idx_copy = fmt_indexed(f) && fmt_indexed(im->fmt);
    for (int y = 0; y < r->Height; y++) {
        const uint8_t *srow = src + (ptrdiff_t)y * sstride;
        uint8_t *drow = img_row(im, r->Y + y);
        for (int x = 0; x < r->Width; x++) {
            if (idx_copy) {
                uint64_t v = raw_get(f, srow, x);
                raw_put(im->fmt, drow, r->X + x, v < (1u << fmt_bpp(im->fmt)) ? v : 0);
            } else {
                px_put(im->fmt, drow, r->X + x, px_get(f, srow, x, im->pal, im->pal_count), im->pal, im->pal_count);
            }
        }
    }
}

API(gdiplus, int, GdipBitmapLockBits, (gp_image *image, const GpRect *rect, UINT flags, int format, GpBitmapData *bd))
{
    GET_IMG(im, image);
    if (!bd)
        return GPS_INVALID;
    if (!(flags & (IMG_LOCK_READ | IMG_LOCK_WRITE)))
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_WRONGSTATE;
    GpRect r = rect ? *rect : (GpRect){0, 0, im->w, im->h};
    if (r.Width <= 0 || r.Height <= 0 || r.X < 0 || r.Y < 0 || (int64_t)r.X + r.Width > im->w ||
        (int64_t)r.Y + r.Height > im->h)
        return GPS_INVALID;
    uint32_t f = (uint32_t)format;
    if (f == GP_PF_16BPP_GRAYSCALE)
        return GPS_NOTIMPL;
    if (!fmt_storable(f))
        return GPS_INVALID;
    if (!conv_to_ok(im, f))
        return GPS_NOTIMPL; /* quantizing true color to an indexed format is not done */
    int user = (flags & IMG_LOCK_USERBUF) != 0;
    if (user && !bd->Scan0)
        return GPS_INVALID;
    int bpp = fmt_bpp(f);
    int direct = !user && f == im->fmt && (bpp >= 8 || (r.X == 0 && r.Width == im->w));
    void *scan0;
    ptrdiff_t stride;
    uint8_t *tmp = NULL;
    int owned = 0;
    if (direct) {
        scan0 = img_row(im, r.Y) + (bpp >= 8 ? (size_t)r.X * (size_t)bpp / 8 : 0);
        stride = im->stride;
    } else {
        if (user) {
            tmp = bd->Scan0;
            stride = bd->Stride;
        } else {
            stride = (ptrdiff_t)row_bytes(r.Width, bpp);
            tmp = calloc(1, (size_t)stride * (size_t)r.Height);
            if (!tmp)
                return GPS_NOMEM;
            owned = 1;
        }
        scan0 = tmp;
        if (flags & IMG_LOCK_READ)
            convert_rect(im, &r, f, tmp, stride);
    }
    im->lock.active = 1;
    im->lock.r = r;
    im->lock.fmt = f;
    im->lock.mode = flags;
    im->lock.scan0 = scan0;
    im->lock.tmp = tmp;
    im->lock.tmp_owned = owned;
    im->lock.tmp_stride = stride;
    bd->Width = (UINT)r.Width;
    bd->Height = (UINT)r.Height;
    bd->Stride = (INT)stride;
    bd->PixelFormat = (INT)f;
    bd->Scan0 = scan0;
    bd->Reserved = 0;
    if (direct && (flags & IMG_LOCK_WRITE))
        img_touch(im);
    return GPS_OK;
}

API(gdiplus, int, GdipBitmapUnlockBits, (gp_image *image, GpBitmapData *bd))
{
    GET_IMG(im, image);
    if (!bd)
        return GPS_INVALID;
    if (!im->lock.active)
        return GPS_WRONGSTATE;
    if (bd->Scan0 != im->lock.scan0)
        return GPS_INVALID;
    if (im->lock.tmp && (im->lock.mode & IMG_LOCK_WRITE))
        store_rect(im, &im->lock.r, im->lock.fmt, im->lock.tmp, im->lock.tmp_stride);
    if (im->lock.mode & IMG_LOCK_WRITE)
        img_touch(im);
    if (im->lock.tmp_owned)
        free(im->lock.tmp);
    memset(&im->lock, 0, sizeof im->lock);
    return GPS_OK;
}

/* ---- cloning, area copies, rotation ------------------------------------------------------------------ */
static GpStatus img_clone(gp_image *im, gp_image **out)
{
    GpStatus st;
    gp_image *c = img_new_raw(im->w, im->h, im->fmt, NULL, 0, &st);
    if (!c)
        return st;
    for (int y = 0; y < im->h; y++)
        memcpy(c->data + (ptrdiff_t)y * c->stride, img_row(im, y), (size_t)(((int64_t)im->w * fmt_bpp(im->fmt) + 7) / 8));
    c->rep_fmt = im->rep_fmt;
    memcpy(c->pal, im->pal, sizeof c->pal);
    c->pal_count = im->pal_count;
    c->pal_flags = im->pal_flags;
    c->dpi_x = im->dpi_x;
    c->dpi_y = im->dpi_y;
    c->dpi_known = im->dpi_known;
    c->raw_format = im->raw_format;
    c->loaded = im->loaded;
    c->translucent = im->translucent;
    c->gray_space = im->gray_space;
    c->cur_frame = im->cur_frame;
    if (im->anim) {
        c->anim = im->anim;
        c->anim->refs++;
    }
    if (im->stream) {
        ((stream_addref_fn)(*(const void ***)im->stream)[1])(im->stream);
        c->stream = im->stream;
    }
    return img_publish(c, out);
}

API(gdiplus, int, GdipCloneImage, (gp_image *image, gp_image **clone))
{
    GET_IMG(im, image);
    if (!clone)
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_BUSY;
    return img_clone(im, clone);
}

static GpStatus clone_area(gp_image *im, int x, int y, int w, int h, int format, gp_image **out)
{
    if (!out)
        return GPS_INVALID;
    uint32_t f = format == (int)PF_DONTCARE ? im->fmt : (uint32_t)format;
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || (int64_t)x + w > im->w || (int64_t)y + h > im->h)
        return GPS_INVALID;
    if (f == GP_PF_16BPP_GRAYSCALE)
        return GPS_NOTIMPL;
    if (!fmt_storable(f))
        return GPS_INVALID;
    if (im->lock.active)
        return GPS_BUSY;
    if (!conv_to_ok(im, f))
        return GPS_NOTIMPL;
    GpStatus st;
    gp_image *c = img_new_raw(w, h, f, NULL, 0, &st);
    if (!c)
        return st;
    GpRect r = {x, y, w, h};
    convert_rect(im, &r, f, c->data, c->stride);
    if (fmt_indexed(f)) {
        memcpy(c->pal, im->pal, sizeof c->pal);
        c->pal_count = im->pal_count;
        c->pal_flags = im->pal_flags;
    }
    c->dpi_x = im->dpi_x;
    c->dpi_y = im->dpi_y;
    return img_publish(c, out);
}

API(gdiplus, int, GdipCloneBitmapAreaI, (int x, int y, int w, int h, int format, gp_image *src, gp_image **dst))
{
    GET_IMG(im, src);
    return clone_area(im, x, y, w, h, format, dst);
}

API(gdiplus, int, GdipCloneBitmapArea, (float x, float y, float w, float h, int format, gp_image *src, gp_image **dst))
{
    GET_IMG(im, src);
    if (!isfinite(x + y + w + h))
        return GPS_INVALID;
    return clone_area(im, (int)floorf(x + 0.5f), (int)floorf(y + 0.5f), (int)floorf(w + 0.5f), (int)floorf(h + 0.5f),
                      format, dst);
}

/* where destination pixel (dx, dy) of a rotate (quarter turns clockwise) and flip-X comes from */
static void rot_src(int turns, int flipx, int w, int h, int dx, int dy, int *sx, int *sy)
{
    int dw = (turns & 1) ? h : w;
    int xr = flipx ? dw - 1 - dx : dx;
    switch (turns & 3) {
    case 0: *sx = xr; *sy = dy; break;
    case 1: *sx = dy; *sy = h - 1 - xr; break;
    case 2: *sx = w - 1 - xr; *sy = h - 1 - dy; break;
    default: *sx = w - 1 - dy; *sy = xr; break;
    }
}

API(gdiplus, int, GdipImageRotateFlip, (gp_image *image, int type))
{
    GET_IMG(im, image);
    if (type < 0 || type > 7)
        return GPS_INVALID;
    if (im->lock.active || im->gfx_refs)
        return GPS_BUSY;
    int turns = type & 3, flipx = type >> 2;
    int nw = (turns & 1) ? im->h : im->w, nh = (turns & 1) ? im->w : im->h;
    if (!turns && !flipx)
        return GPS_OK;
    GpStatus st;
    gp_image *t = img_new_raw(nw, nh, im->fmt, NULL, 0, &st);
    if (!t)
        return st;
    for (int y = 0; y < nh; y++) {
        uint8_t *drow = img_row(t, y);
        for (int x = 0; x < nw; x++) {
            int sx, sy;
            rot_src(turns, flipx, im->w, im->h, x, y, &sx, &sy);
            raw_put(im->fmt, drow, x, raw_get(im->fmt, img_row(im, sy), sx));
        }
    }
    if (im->anim) { /* every frame turns with the image, or SelectActiveFrame would switch sizes */
        gp_anim *a = im->anim;
        uint32_t **nf = calloc((size_t)a->count, sizeof *nf);
        int ok = nf != NULL;
        for (int i = 0; ok && i < a->count; i++) {
            nf[i] = malloc((size_t)nw * (size_t)nh * 4);
            if (!nf[i]) {
                ok = 0;
                break;
            }
            for (int y = 0; y < nh; y++)
                for (int x = 0; x < nw; x++) {
                    int sx, sy;
                    rot_src(turns, flipx, im->w, im->h, x, y, &sx, &sy);
                    nf[i][(size_t)y * (size_t)nw + (size_t)x] = a->frames[i][(size_t)sy * (size_t)im->w + (size_t)sx];
                }
        }
        if (!ok) {
            for (int i = 0; nf && i < a->count; i++)
                free(nf[i]);
            free(nf);
            img_free(t);
            return GPS_NOMEM;
        }
        if (a->refs > 1) { /* shared with clones: this image gets its own record */
            gp_anim *own = calloc(1, sizeof *own);
            int *dl = malloc((size_t)a->count * sizeof(int));
            if (!own || !dl) {
                free(own);
                free(dl);
                for (int i = 0; i < a->count; i++)
                    free(nf[i]);
                free(nf);
                img_free(t);
                return GPS_NOMEM;
            }
            memcpy(dl, a->delays, (size_t)a->count * sizeof(int));
            own->refs = 1;
            own->count = a->count;
            own->loop = a->loop;
            own->delays = dl;
            own->frames = nf;
            a->refs--;
            im->anim = own;
        } else {
            for (int i = 0; i < a->count; i++)
                free(a->frames[i]);
            free(a->frames);
            a->frames = nf;
            free(a->store0); /* the decoded frame 0 no longer matches the turned image */
            a->store0 = NULL;
        }
    }
    free(im->block);
    im->block = t->block;
    im->data = t->data;
    im->stride = t->stride;
    im->w = nw;
    im->h = nh;
    t->block = NULL;
    img_free(t);
    if (turns & 1) { /* a quarter turn exchanges the axes */
        double d = im->dpi_x;
        im->dpi_x = im->dpi_y;
        im->dpi_y = d;
    }
    img_touch(im);
    return GPS_OK;
}

/* ---- bitmap <-> GDI handles ---------------------------------------------------------------------------- */
typedef struct {
    DWORD biSize;
    LONG biWidth, biHeight;
    WORD biPlanes, biBitCount;
    DWORD biCompression, biSizeImage;
    LONG biXPelsPerMeter, biYPelsPerMeter;
    DWORD biClrUsed, biClrImportant;
} gp_bih;

/* a 32 bpp top-down DIB section */
static HBITMAP make_dib(int w, int h, uint32_t **bits)
{
    gp_bih bmi = {40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0};
    void *p = NULL;
    HBITMAP hb = __aw_gdi32_CreateDIBSection(NULL, &bmi, 0, &p, NULL, 0);
    *bits = p;
    return hb;
}

/* src over bg, both ARGB; the result is premultiplied (so a transparent background keeps the
 * image's alpha, and an opaque one gives the composited color with alpha 255) */
static uint32_t over_premul(uint32_t src, uint32_t bg)
{
    uint32_t sp = premul(src), bp = premul(bg), sa = src >> 24, ia = 255 - sa;
    uint32_t a = ((sp >> 24) & 255) + (((bp >> 24) & 255) * ia + 127) / 255;
    uint32_t r = ((sp >> 16) & 255) + (((bp >> 16) & 255) * ia + 127) / 255;
    uint32_t g = ((sp >> 8) & 255) + (((bp >> 8) & 255) * ia + 127) / 255;
    uint32_t b = (sp & 255) + ((bp & 255) * ia + 127) / 255;
    if (a > 255) a = 255;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return a << 24 | r << 16 | g << 8 | b;
}

API(gdiplus, int, GdipCreateHBITMAPFromBitmap, (gp_image *image, HBITMAP *hbm, ARGB background))
{
    GET_IMG(im, image);
    if (!hbm)
        return GPS_INVALID;
    *hbm = NULL;
    uint32_t *bits;
    HBITMAP h = make_dib(im->w, im->h, &bits);
    if (!h)
        return GPS_NOMEM; /* the DIB limits of the runtime GDI */
    uint32_t *tmp;
    const uint32_t *argb = img_argb(im, &tmp);
    if (!argb) {
        __aw_gdi32_DeleteObject(h);
        return GPS_NOMEM;
    }
    size_t n = (size_t)im->w * (size_t)im->h;
    for (size_t i = 0; i < n; i++)
        bits[i] = over_premul(argb[i], background);
    free(tmp);
    *hbm = h;
    return GPS_OK;
}

API(gdiplus, int, GdipCreateHICONFromBitmap, (gp_image *image, HICON *hicon))
{
    GET_IMG(im, image);
    if (!hicon)
        return GPS_INVALID;
    *hicon = NULL;
    uint32_t *cbits, *mbits;
    HBITMAP color = make_dib(im->w, im->h, &cbits), mask = make_dib(im->w, im->h, &mbits);
    uint32_t *tmp = NULL;
    const uint32_t *argb = color && mask ? img_argb(im, &tmp) : NULL;
    if (!argb) {
        if (color)
            __aw_gdi32_DeleteObject(color);
        if (mask)
            __aw_gdi32_DeleteObject(mask);
        return GPS_NOMEM;
    }
    size_t n = (size_t)im->w * (size_t)im->h;
    for (size_t i = 0; i < n; i++) {
        cbits[i] = argb[i]; /* icons carry straight (non-premultiplied) alpha */
        mbits[i] = (argb[i] >> 24) ? 0 : 0x00FFFFFFu; /* AND mask: set where the icon is transparent */
    }
    free(tmp);
    ICONINFO ii = {TRUE, 0, 0, mask, color};
    HICON ic = __aw_user32_CreateIconIndirect(&ii);
    __aw_gdi32_DeleteObject(color);
    __aw_gdi32_DeleteObject(mask);
    if (!ic)
        return GPS_GENERIC;
    *hicon = ic;
    return GPS_OK;
}

API(gdiplus, int, GdipCreateBitmapFromGraphics, (int width, int height, gp_graphics *graphics, gp_image **bitmap))
{
    NEED_INIT();
    gp_graphics *g = GFX(graphics);
    if (!g || !bitmap || width <= 0 || height <= 0)
        return GPS_INVALID;
    GpStatus st;
    gp_image *im = img_new_raw(width, height, GP_PF_32BPP_PARGB, NULL, 0, &st);
    if (!im)
        return st;
    im->dpi_x = g->dpi_x;
    im->dpi_y = g->dpi_y;
    return img_publish(im, bitmap);
}

/* ---- Graphics settings ------------------------------------------------------------------------------------ */
#define GET_GFX(var, p)                                                                                    \
    NEED_INIT();                                                                                           \
    gp_graphics *var = GFX(p);                                                                             \
    if (!var)                                                                                              \
        return GPS_INVALID

#define GFX_MODE(Name, field, maxv)                                                                        \
    API(gdiplus, int, GdipSet##Name, (gp_graphics * graphics, int mode))                                   \
    {                                                                                                      \
        GET_GFX(g, graphics);                                                                              \
        if (mode < 0 || mode > (maxv))                                                                     \
            return GPS_INVALID;                                                                            \
        g->field = mode;                                                                                   \
        return GPS_OK;                                                                                     \
    }                                                                                                      \
    API(gdiplus, int, GdipGet##Name, (gp_graphics * graphics, int *mode))                                  \
    {                                                                                                      \
        GET_GFX(g, graphics);                                                                              \
        if (!mode)                                                                                         \
            return GPS_INVALID;                                                                            \
        *mode = g->field;                                                                                  \
        return GPS_OK;                                                                                     \
    }

GFX_MODE(InterpolationMode, interp, 7)
GFX_MODE(SmoothingMode, smooth, 5)
GFX_MODE(CompositingMode, comp_mode, 1)
GFX_MODE(CompositingQuality, comp_quality, 4)
GFX_MODE(PixelOffsetMode, pixoff, 4)

API(gdiplus, int, GdipSetPageUnit, (gp_graphics *graphics, int unit))
{
    GET_GFX(g, graphics);
    if (unit <= UNIT_WORLD || unit > UNIT_MM)
        return GPS_INVALID;
    g->unit = unit;
    return GPS_OK;
}

API(gdiplus, int, GdipGetPageUnit, (gp_graphics *graphics, int *unit))
{
    GET_GFX(g, graphics);
    if (!unit)
        return GPS_INVALID;
    *unit = g->unit;
    return GPS_OK;
}

API(gdiplus, int, GdipSetPageScale, (gp_graphics *graphics, float scale))
{
    GET_GFX(g, graphics);
    if (!(scale > 0) || scale > 1000.0f)
        return GPS_INVALID;
    g->scale = scale;
    return GPS_OK;
}

API(gdiplus, int, GdipGetPageScale, (gp_graphics *graphics, float *scale))
{
    GET_GFX(g, graphics);
    if (!scale)
        return GPS_INVALID;
    *scale = g->scale;
    return GPS_OK;
}

API(gdiplus, int, GdipGetDpiX, (gp_graphics *graphics, float *dpi))
{
    GET_GFX(g, graphics);
    if (!dpi)
        return GPS_INVALID;
    *dpi = g->dpi_x;
    return GPS_OK;
}

API(gdiplus, int, GdipGetDpiY, (gp_graphics *graphics, float *dpi))
{
    GET_GFX(g, graphics);
    if (!dpi)
        return GPS_INVALID;
    *dpi = g->dpi_y;
    return GPS_OK;
}

/* ---- Graphics: the drawing target --------------------------------------------------------------------------- */
typedef struct {
    gdi_dc *dc;       /* HDC target ... */
    aw_surface *surf;
    gp_image *im;     /* ... or bitmap target */
    int ox, oy;       /* device position of the DC's logical origin */
    int w, h;         /* target size */
    RECT whole;       /* single clip rect of a bitmap target */
} tgt_t;

static int tgt_open(gp_graphics *g, tgt_t *t)
{
    memset(t, 0, sizeof *t);
    if (g->img) {
        t->im = g->img;
        t->w = g->img->w;
        t->h = g->img->h;
        t->whole = (RECT){0, 0, t->w, t->h};
        return 1;
    }
    t->dc = gdi_get_dc(g->hdc);
    if (!t->dc || !t->dc->surf)
        return 0;
    t->surf = t->dc->surf;
    t->w = t->surf->w;
    t->h = t->surf->h;
    gdi_map(t->dc, 0, 0, &t->ox, &t->oy);
    return 1;
}

static int tgt_nclip(const tgt_t *t) { return t->dc ? t->dc->clip.n : 1; }
static RECT tgt_clip(const tgt_t *t, int k)
{
    RECT r = t->dc ? t->dc->clip.r[k] : t->whole;
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > t->w) r.right = t->w;
    if (r.bottom > t->h) r.bottom = t->h;
    return r;
}

/* source over a destination pixel (non-premultiplied ARGB, destination alpha da) */
static uint32_t blend_over(uint32_t s, uint32_t d)
{
    uint32_t sa = s >> 24;
    if (sa == 255)
        return s;
    if (!sa)
        return d;
    uint32_t da = d >> 24, ia = 255 - sa;
    uint32_t oa = sa + (da * ia + 127) / 255;
    if (!oa)
        return 0;
    uint32_t wd = da * ia; /* destination weight, scale 255 * 255 */
    uint32_t den = oa * 255;
    uint32_t r = (((s >> 16) & 255) * sa * 255 + ((d >> 16) & 255) * wd + den / 2) / den;
    uint32_t g = (((s >> 8) & 255) * sa * 255 + ((d >> 8) & 255) * wd + den / 2) / den;
    uint32_t b = ((s & 255) * sa * 255 + (d & 255) * wd + den / 2) / den;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return oa << 24 | r << 16 | g << 8 | b;
}

/* a color into a target without alpha: composited over black */
static uint32_t over_dc_px(uint32_t s, uint32_t d)
{
    uint32_t a = s >> 24;
    if (a == 255)
        return s & 0xFFFFFFu;
    if (!a)
        return d & 0xFFFFFFu;
    uint32_t ia = 255 - a;
    uint32_t r = (((s >> 16) & 255) * a + ((d >> 16) & 255) * ia + 127) / 255;
    uint32_t g = (((s >> 8) & 255) * a + ((d >> 8) & 255) * ia + 127) / 255;
    uint32_t b = ((s & 255) * a + (d & 255) * ia + 127) / 255;
    return r << 16 | g << 8 | b;
}

static void tgt_put(const tgt_t *t, int x, int y, uint32_t s, int copy)
{
    if (t->dc) {
        uint32_t *p = surface_row(t->surf, y) + x;
        uint32_t rgb = copy ? premul(s) & 0xFFFFFFu : over_dc_px(s, *p);
        *p = (*p & 0xFF000000u) | rgb;
        return;
    }
    gp_image *im = t->im;
    uint8_t *row = img_row(im, y);
    uint32_t c;
    if (copy)
        c = fmt_has_alpha(im->fmt) ? s : premul(s);
    else
        c = blend_over(s, px_get(im->fmt, row, x, im->pal, im->pal_count));
    px_put(im->fmt, row, x, c, im->pal, im->pal_count);
}

static void tgt_done(const tgt_t *t, const RECT *dirty)
{
    if (t->dc)
        gdi_mark(t->dc, dirty);
    else
        img_touch(t->im);
}

API(gdiplus, int, GdipGraphicsClear, (gp_graphics *graphics, ARGB color))
{
    GET_GFX(g, graphics);
    if (g->dc_out)
        return GPS_BUSY;
    tgt_t t;
    if (!tgt_open(g, &t))
        return GPS_GENERIC;
    for (int k = 0; k < tgt_nclip(&t); k++) {
        RECT q = tgt_clip(&t, k);
        for (int y = q.top; y < q.bottom; y++)
            for (int x = q.left; x < q.right; x++)
                tgt_put(&t, x, y, color, 1);
    }
    RECT all = {0, 0, t.w, t.h};
    tgt_done(&t, &all);
    return GPS_OK;
}

API(gdiplus, int, GdipGetDC, (gp_graphics *graphics, HDC *hdc))
{
    GET_GFX(g, graphics);
    if (!hdc)
        return GPS_INVALID;
    if (g->dc_out)
        return GPS_BUSY;
    if (g->hdc) {
        if (!gdi_get_dc(g->hdc))
            return GPS_GENERIC;
        g->dc_out = 1;
        *hdc = g->hdc;
        return GPS_OK;
    }
    /* a bitmap target: GDI draws into a DIB copy of it, which GdipReleaseDC merges back */
    gp_image *im = g->img;
    uint32_t *bits;
    HBITMAP bmp = make_dib(im->w, im->h, &bits);
    HDC dc = bmp ? __aw_gdi32_CreateCompatibleDC(NULL) : NULL;
    uint32_t *orig = bmp ? malloc((size_t)im->w * (size_t)im->h * 4) : NULL;
    if (!dc || !orig) {
        free(orig);
        if (dc)
            __aw_gdi32_DeleteDC(dc);
        if (bmp)
            __aw_gdi32_DeleteObject(bmp);
        return GPS_NOMEM;
    }
    for (int y = 0; y < im->h; y++)
        for (int x = 0; x < im->w; x++) {
            uint32_t c = 0xFF000000u | (premul(img_get(im, x, y)) & 0xFFFFFFu);
            bits[(size_t)y * (size_t)im->w + (size_t)x] = orig[(size_t)y * (size_t)im->w + (size_t)x] = c;
        }
    g->tmp_dc = dc;
    g->tmp_bmp = bmp;
    g->tmp_old = __aw_gdi32_SelectObject(dc, bmp);
    g->tmp_bits = bits;
    g->tmp_orig = orig;
    g->dc_out = 1;
    *hdc = dc;
    return GPS_OK;
}

API(gdiplus, int, GdipReleaseDC, (gp_graphics *graphics, HDC hdc))
{
    GET_GFX(g, graphics);
    if (!g->dc_out || !hdc || hdc != (g->hdc ? g->hdc : g->tmp_dc))
        return GPS_INVALID;
    if (g->img) {
        gp_image *im = g->img;
        for (int y = 0; y < im->h; y++)
            for (int x = 0; x < im->w; x++) {
                size_t i = (size_t)y * (size_t)im->w + (size_t)x;
                if (g->tmp_bits[i] != g->tmp_orig[i])
                    px_put(im->fmt, img_row(im, y), x, 0xFF000000u | (g->tmp_bits[i] & 0xFFFFFFu), im->pal, im->pal_count);
            }
        img_touch(im);
        gfx_drop_tmp(g);
    }
    g->dc_out = 0;
    return GPS_OK;
}

/* ---- DrawImage ---------------------------------------------------------------------------------------------- */
/* units per inch of a drawing unit on this Graphics (pixels: the Graphics' dpi) */
static double unit_per_inch(const gp_graphics *g, int unit, int xaxis)
{
    switch (unit) {
    case UNIT_POINT: return 72.0;
    case UNIT_INCH: return 1.0;
    case UNIT_DOCUMENT: return 300.0;
    case UNIT_MM: return 25.4;
    default: return xaxis ? g->dpi_x : g->dpi_y;
    }
}

/* page units -> device pixels */
static double page_scale(const gp_graphics *g, int xaxis)
{
    double s = g->scale;
    if (g->unit == UNIT_PIXEL || g->unit == UNIT_DISPLAY)
        return s;
    return s * (xaxis ? g->dpi_x : g->dpi_y) / unit_per_inch(g, g->unit, xaxis);
}

/* source rectangle coordinates in srcUnit -> image pixels */
static double src_to_px(const gp_image *im, int unit, double v, int xaxis)
{
    static const double upi[] = {0, 0, 0, 72.0, 1.0, 300.0, 25.4};
    if (unit == UNIT_PIXEL || unit == UNIT_DISPLAY)
        return v;
    return v / upi[unit] * (xaxis ? im->dpi_x : im->dpi_y);
}

typedef struct {
    double sa, sr, sg, sb;
} acc_t;

static void acc_add(acc_t *a, uint32_t c, double w)
{
    double al = (double)(c >> 24) * w;
    a->sa += al;
    a->sr += al * (double)((c >> 16) & 255);
    a->sg += al * (double)((c >> 8) & 255);
    a->sb += al * (double)(c & 255);
}

static uint32_t clamp8(double v) { return v < 0 ? 0u : v > 255 ? 255u : (uint32_t)(v + 0.5); }

static uint32_t acc_done(const acc_t *a)
{
    if (a->sa <= 0)
        return 0;
    return clamp8(a->sa) << 24 | clamp8(a->sr / a->sa) << 16 | clamp8(a->sg / a->sa) << 8 | clamp8(a->sb / a->sa);
}

typedef struct {
    const uint32_t *px; /* image as ARGB, row stride w */
    int w;
    int x0, y0, x1, y1; /* source rectangle clipped to the image: samples never leave it */
} view_t;

/* a double as an int without overflow (coordinates far outside any surface) */
static inline int dint(double v) { return v < -1e9 ? -1000000000 : v > 1e9 ? 1000000000 : (int)v; }

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static uint32_t sample_bilinear(const view_t *v, double u, double w)
{
    double uc = u - 0.5, vc = w - 0.5;
    int xi = (int)floor(uc), yi = (int)floor(vc);
    double fx = uc - xi, fy = vc - yi;
    int xa = clampi(xi, v->x0, v->x1 - 1), xb = clampi(xi + 1, v->x0, v->x1 - 1);
    int ya = clampi(yi, v->y0, v->y1 - 1), yb = clampi(yi + 1, v->y0, v->y1 - 1);
    acc_t a = {0, 0, 0, 0};
    acc_add(&a, v->px[(size_t)ya * (size_t)v->w + (size_t)xa], (1 - fx) * (1 - fy));
    acc_add(&a, v->px[(size_t)ya * (size_t)v->w + (size_t)xb], fx * (1 - fy));
    acc_add(&a, v->px[(size_t)yb * (size_t)v->w + (size_t)xa], (1 - fx) * fy);
    acc_add(&a, v->px[(size_t)yb * (size_t)v->w + (size_t)xb], fx * fy);
    return acc_done(&a);
}

/* area average of the source footprint of one destination pixel (axis-aligned shrinking) */
static uint32_t sample_box(const view_t *v, double u, double w, double fw, double fh)
{
    double ul = u - fw / 2, ur = u + fw / 2, vl = w - fh / 2, vr = w + fh / 2;
    if (ul < v->x0) ul = v->x0;
    if (ur > v->x1) ur = v->x1;
    if (vl < v->y0) vl = v->y0;
    if (vr > v->y1) vr = v->y1;
    acc_t a = {0, 0, 0, 0};
    int xs = (int)floor(ul), xe = (int)ceil(ur), ys = (int)floor(vl), ye = (int)ceil(vr);
    for (int y = ys; y < ye; y++) {
        double wy = (y + 1 < vr ? y + 1 : vr) - (y > vl ? y : vl);
        if (wy <= 0)
            continue;
        for (int x = xs; x < xe; x++) {
            double wx = (x + 1 < ur ? x + 1 : ur) - (x > ul ? x : ul);
            if (wx > 0)
                acc_add(&a, v->px[(size_t)y * (size_t)v->w + (size_t)x], wx * wy);
        }
    }
    if (a.sa <= 0) {
        /* an all transparent footprint */
        return 0;
    }
    return acc_done(&a);
}

/* Draw source rect (sx, sy, sw, sh) of `im` (image pixels) onto the parallelogram with origin
 * (ox, oy) and edge vectors (ux, uy) for the source's top edge and (vx, vy) for its left edge,
 * all in page units.  Every destination pixel whose center falls in the parallelogram is mapped
 * back to the source, sampled and composited. */
static GpStatus draw_core(gp_graphics *g, gp_image *im, double ox, double oy, double ux, double uy, double vx,
                          double vy, double sx, double sy, double sw, double sh)
{
    if (g->dc_out)
        return GPS_BUSY;
    if (g->img == im)
        return GPS_BUSY;
    if (!isfinite(ox + oy + ux + uy + vx + vy + sx + sy + sw + sh))
        return GPS_INVALID;
    if (!(sw > 0) || !(sh > 0))
        return GPS_OK;
    tgt_t t;
    if (!tgt_open(g, &t))
        return GPS_GENERIC;
    double kx = page_scale(g, 1), ky = page_scale(g, 0);
    ox = ox * kx + t.ox;
    oy = oy * ky + t.oy;
    ux *= kx;
    vx *= kx;
    uy *= ky;
    vy *= ky;
    double det = ux * vy - uy * vx;
    if (fabs(det) < 1e-9)
        return GPS_OK;
    view_t v;
    v.x0 = clampi(dint(floor(sx)), 0, im->w);
    v.y0 = clampi(dint(floor(sy)), 0, im->h);
    v.x1 = clampi(dint(ceil(sx + sw)), 0, im->w);
    v.y1 = clampi(dint(ceil(sy + sh)), 0, im->h);
    if (v.x0 >= v.x1 || v.y0 >= v.y1)
        return GPS_OK;
    uint32_t *tmp;
    v.px = img_argb(im, &tmp);
    if (!v.px)
        return GPS_NOMEM;
    v.w = im->w;
    double minx = ox, maxx = ox, miny = oy, maxy = oy;
    double cx[3] = {ox + ux, ox + vx, ox + ux + vx}, cy[3] = {oy + uy, oy + vy, oy + uy + vy};
    for (int i = 0; i < 3; i++) {
        if (cx[i] < minx) minx = cx[i];
        if (cx[i] > maxx) maxx = cx[i];
        if (cy[i] < miny) miny = cy[i];
        if (cy[i] > maxy) maxy = cy[i];
    }
    RECT bb = {dint(floor(minx - 0.5)) - 1, dint(floor(miny - 0.5)) - 1, dint(ceil(maxx + 0.5)) + 1, dint(ceil(maxy + 0.5)) + 1};
    int nearest = g->interp == 5;
    int hq = g->interp == 2 || g->interp == 6 || g->interp == 7;
    int axis = uy == 0 && vx == 0;
    double fw = axis ? sw / fabs(ux) : 1, fh = axis ? sh / fabs(vy) : 1;
    int box = !nearest && hq && axis && (fw > 1 || fh > 1);
    if (fw < 1) fw = 1;
    if (fh < 1) fh = 1;
    int copy = g->comp_mode == 1;
    RECT dirty = {0, 0, 0, 0};
    int have_dirty = 0;
    for (int k = 0; k < tgt_nclip(&t); k++) {
        RECT q = tgt_clip(&t, k);
        if (q.left < bb.left) q.left = bb.left;
        if (q.top < bb.top) q.top = bb.top;
        if (q.right > bb.right) q.right = bb.right;
        if (q.bottom > bb.bottom) q.bottom = bb.bottom;
        if (q.left >= q.right || q.top >= q.bottom)
            continue;
        for (int y = q.top; y < q.bottom; y++) {
            double py = y + 0.5 - oy;
            for (int x = q.left; x < q.right; x++) {
                double px = x + 0.5 - ox;
                double a = (vy * px - vx * py) / det, b = (ux * py - uy * px) / det;
                if (a < 0 || a >= 1 || b < 0 || b >= 1)
                    continue;
                double u = sx + a * sw, w = sy + b * sh;
                uint32_t c;
                if (nearest) {
                    int ix = (int)floor(u), iy = (int)floor(w);
                    if (ix < v.x0 || ix >= v.x1 || iy < v.y0 || iy >= v.y1)
                        continue;
                    c = v.px[(size_t)iy * (size_t)v.w + (size_t)ix];
                } else {
                    if (u < v.x0 || u >= v.x1 || w < v.y0 || w >= v.y1)
                        continue; /* outside the image: nothing to draw */
                    c = box ? sample_box(&v, u, w, fw, fh) : sample_bilinear(&v, u, w);
                }
                if (!copy && !(c >> 24))
                    continue;
                tgt_put(&t, x, y, c, copy);
                if (!have_dirty) {
                    dirty = (RECT){x, y, x + 1, y + 1};
                    have_dirty = 1;
                } else {
                    if (x < dirty.left) dirty.left = x;
                    if (y < dirty.top) dirty.top = y;
                    if (x + 1 > dirty.right) dirty.right = x + 1;
                    if (y + 1 > dirty.bottom) dirty.bottom = y + 1;
                }
            }
        }
    }
    free(tmp);
    if (have_dirty)
        tgt_done(&t, &dirty);
    return GPS_OK;
}

#define GET_DRAW(g, im, gp, ip)                                                                            \
    NEED_INIT();                                                                                           \
    gp_graphics *g = GFX(gp);                                                                              \
    gp_image *im = IMG(ip);                                                                                \
    if (!g || !im)                                                                                         \
        return GPS_INVALID

static int src_unit_ok(int u) { return u >= UNIT_DISPLAY && u <= UNIT_MM; }

/* size in page units that `px` image pixels take at the image's own resolution */
static double natural_size(const gp_graphics *g, const gp_image *im, double px, int xaxis)
{
    return px * unit_per_inch(g, g->unit, xaxis) / (xaxis ? im->dpi_x : im->dpi_y);
}

static GpStatus draw_rect_rect(gp_graphics *g, gp_image *im, double dx, double dy, double dw, double dh, double sx,
                               double sy, double sw, double sh, int unit)
{
    if (!src_unit_ok(unit))
        return GPS_INVALID;
    double psx = src_to_px(im, unit, sx, 1), psy = src_to_px(im, unit, sy, 0);
    double psw = src_to_px(im, unit, sw, 1), psh = src_to_px(im, unit, sh, 0);
    return draw_core(g, im, dx, dy, dw, 0, 0, dh, psx, psy, psw, psh);
}

API(gdiplus, int, GdipDrawImage, (gp_graphics *graphics, gp_image *image, float x, float y))
{
    GET_DRAW(g, im, graphics, image);
    return draw_core(g, im, x, y, natural_size(g, im, im->w, 1), 0, 0, natural_size(g, im, im->h, 0), 0, 0, im->w, im->h);
}

API(gdiplus, int, GdipDrawImageI, (gp_graphics *graphics, gp_image *image, int x, int y))
{
    GET_DRAW(g, im, graphics, image);
    return draw_core(g, im, x, y, natural_size(g, im, im->w, 1), 0, 0, natural_size(g, im, im->h, 0), 0, 0, im->w, im->h);
}

API(gdiplus, int, GdipDrawImageRect, (gp_graphics *graphics, gp_image *image, float x, float y, float w, float h))
{
    GET_DRAW(g, im, graphics, image);
    return draw_core(g, im, x, y, w, 0, 0, h, 0, 0, im->w, im->h);
}

API(gdiplus, int, GdipDrawImageRectI, (gp_graphics *graphics, gp_image *image, int x, int y, int w, int h))
{
    GET_DRAW(g, im, graphics, image);
    return draw_core(g, im, x, y, w, 0, 0, h, 0, 0, im->w, im->h);
}

API(gdiplus, int, GdipDrawImageRectRect,
    (gp_graphics *graphics, gp_image *image, float dx, float dy, float dw, float dh, float sx, float sy, float sw,
     float sh, int unit, const void *attrs, void *callback, void *data))
{
    /* ImageAttributes (color matrices, color keys, wrap modes) are not implemented: no function of
     * this runtime creates one, so a non-NULL pointer can only be a foreign value */
    (void)attrs;
    (void)callback;
    (void)data;
    GET_DRAW(g, im, graphics, image);
    return draw_rect_rect(g, im, dx, dy, dw, dh, sx, sy, sw, sh, unit);
}

API(gdiplus, int, GdipDrawImageRectRectI,
    (gp_graphics *graphics, gp_image *image, int dx, int dy, int dw, int dh, int sx, int sy, int sw, int sh, int unit,
     const void *attrs, void *callback, void *data))
{
    (void)attrs;
    (void)callback;
    (void)data;
    GET_DRAW(g, im, graphics, image);
    return draw_rect_rect(g, im, dx, dy, dw, dh, sx, sy, sw, sh, unit);
}

static GpStatus draw_point_rect(gp_graphics *g, gp_image *im, double x, double y, double sx, double sy, double sw,
                                double sh, int unit)
{
    if (!src_unit_ok(unit))
        return GPS_INVALID;
    double psx = src_to_px(im, unit, sx, 1), psy = src_to_px(im, unit, sy, 0);
    double psw = src_to_px(im, unit, sw, 1), psh = src_to_px(im, unit, sh, 0);
    return draw_core(g, im, x, y, natural_size(g, im, psw, 1), 0, 0, natural_size(g, im, psh, 0), psx, psy, psw, psh);
}

API(gdiplus, int, GdipDrawImagePointRect,
    (gp_graphics *graphics, gp_image *image, float x, float y, float sx, float sy, float sw, float sh, int unit))
{
    GET_DRAW(g, im, graphics, image);
    return draw_point_rect(g, im, x, y, sx, sy, sw, sh, unit);
}

API(gdiplus, int, GdipDrawImagePointRectI,
    (gp_graphics *graphics, gp_image *image, int x, int y, int sx, int sy, int sw, int sh, int unit))
{
    GET_DRAW(g, im, graphics, image);
    return draw_point_rect(g, im, x, y, sx, sy, sw, sh, unit);
}

/* three points: upper left, upper right, lower left of the destination parallelogram */
static GpStatus draw_points_rect(gp_graphics *g, gp_image *im, const double *p, int count, double sx, double sy,
                                 double sw, double sh, int unit)
{
    if (count == 4)
        return GPS_NOTIMPL; /* a fourth point asks for a perspective warp */
    if (count != 3 || !src_unit_ok(unit))
        return GPS_INVALID;
    double psx = src_to_px(im, unit, sx, 1), psy = src_to_px(im, unit, sy, 0);
    double psw = src_to_px(im, unit, sw, 1), psh = src_to_px(im, unit, sh, 0);
    return draw_core(g, im, p[0], p[1], p[2] - p[0], p[3] - p[1], p[4] - p[0], p[5] - p[1], psx, psy, psw, psh);
}

API(gdiplus, int, GdipDrawImagePointsRect,
    (gp_graphics *graphics, gp_image *image, const float *pts, int count, float sx, float sy, float sw, float sh,
     int unit, const void *attrs, void *callback, void *data))
{
    (void)attrs;
    (void)callback;
    (void)data;
    GET_DRAW(g, im, graphics, image);
    if (!pts)
        return GPS_INVALID;
    double p[6] = {0};
    for (int i = 0; i < 6 && i < count * 2; i++)
        p[i] = pts[i];
    return draw_points_rect(g, im, p, count, sx, sy, sw, sh, unit);
}

API(gdiplus, int, GdipDrawImagePointsRectI,
    (gp_graphics *graphics, gp_image *image, const int *pts, int count, int sx, int sy, int sw, int sh, int unit,
     const void *attrs, void *callback, void *data))
{
    (void)attrs;
    (void)callback;
    (void)data;
    GET_DRAW(g, im, graphics, image);
    if (!pts)
        return GPS_INVALID;
    double p[6] = {0};
    for (int i = 0; i < 6 && i < count * 2; i++)
        p[i] = pts[i];
    return draw_points_rect(g, im, p, count, sx, sy, sw, sh, unit);
}

API(gdiplus, int, GdipDrawImagePoints, (gp_graphics *graphics, gp_image *image, const float *pts, int count))
{
    GET_DRAW(g, im, graphics, image);
    if (!pts)
        return GPS_INVALID;
    double p[6] = {0};
    for (int i = 0; i < 6 && i < count * 2; i++)
        p[i] = pts[i];
    return draw_points_rect(g, im, p, count, 0, 0, im->w, im->h, UNIT_PIXEL);
}

API(gdiplus, int, GdipDrawImagePointsI, (gp_graphics *graphics, gp_image *image, const int *pts, int count))
{
    GET_DRAW(g, im, graphics, image);
    if (!pts)
        return GPS_INVALID;
    double p[6] = {0};
    for (int i = 0; i < 6 && i < count * 2; i++)
        p[i] = pts[i];
    return draw_points_rect(g, im, p, count, 0, 0, im->w, im->h, UNIT_PIXEL);
}
