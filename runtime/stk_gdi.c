/* anywin: GDI32 pieces needed by SDL2's Windows video layer (SuperTuxKart bring-up, worker wC):
 * CreateDIBSection (32 bpp, memory shared with the caller), CreateDCW for the display, gamma ramp
 * and ICM profile queries.  The pixel-format / SwapBuffers calls belong to opengl32.c. */
#include "gdi_int.h"
#include "user32_int.h"
#include "aw_api.h"

#define E_INVALID_PARAMETER 87
#define E_FILE_NOT_FOUND 2
#define E_NOT_SUPPORTED 50

/* BITMAPINFOHEADER (the V4 / V5 headers start with the same 40 bytes) */
typedef struct {
    DWORD biSize;
    LONG biWidth, biHeight;
    WORD biPlanes, biBitCount;
    DWORD biCompression, biSizeImage;
    LONG biXPelsPerMeter, biYPelsPerMeter;
    DWORD biClrUsed, biClrImportant;
} dib_header;

#define BI_RGB 0
#define BI_BITFIELDS 3

/* A DIB section is a bitmap whose pixels live in memory the caller can read and write directly:
 * 32 bpp, B G R x in memory = the runtime's 0x00RRGGBB surface format.  A negative height is a
 * top-down DIB (first row in memory is the top row); otherwise the first row in memory is the
 * bottom row, which the surface expresses with a negative stride. */
API(gdi32, HBITMAP, CreateDIBSection, (HDC hdc, const void *bmi, UINT usage, void **bits_out, HANDLE section, DWORD offset))
{
    (void)hdc;
    (void)usage;
    (void)offset;
    if (bits_out)
        *bits_out = NULL;
    const dib_header *hd = bmi;
    if (hd)
        TRACE("CreateDIBSection(size=%u %dx%d planes=%u bpp=%u comp=%u section=%p)\n", hd->biSize, hd->biWidth, hd->biHeight,
              hd->biPlanes, hd->biBitCount, hd->biCompression, section);
    if (!hd || hd->biSize < sizeof(dib_header) || section) {
        /* file-mapping backed sections would need a shared view of the mapping: not supported */
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    int w = hd->biWidth, h = hd->biHeight, top_down = 0;
    if (h < 0) {
        h = -h;
        top_down = 1;
    }
    if (w <= 0 || h <= 0 || w > 32768 || h > 32768 || hd->biPlanes != 1) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    if (hd->biBitCount != 32 ||
        !(hd->biCompression == BI_RGB ||
          (hd->biCompression == BI_BITFIELDS &&
           ((const DWORD *)((const uint8_t *)hd + 40))[0] == 0x00FF0000u &&
           ((const DWORD *)((const uint8_t *)hd + 40))[1] == 0x0000FF00u &&
           ((const DWORD *)((const uint8_t *)hd + 40))[2] == 0x000000FFu))) {
        /* the GDI backend only has one pixel format */
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    uint32_t *mem = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (!mem) {
        aw_set_last_error(8 /* ERROR_NOT_ENOUGH_MEMORY */);
        return NULL;
    }
    aw_surface *s = top_down ? surface_wrap(mem, w, h, w) : surface_wrap(mem + (size_t)(h - 1) * (size_t)w, w, h, -w);
    s->mem = mem;
    gdi_obj *o = gdi_alloc_obj(GDI_OBJ_BITMAP);
    o->u.bmp = s;
    gdi_dibinfo *di = calloc(1, sizeof *di); /* what GetObject reports in DIBSECTION */
    if (!di)
        aw_fatal("gdi: out of memory");
    di->height = hd->biHeight;
    di->compression = hd->biCompression;
    if (hd->biCompression == BI_BITFIELDS)
        memcpy(di->masks, (const uint8_t *)hd + 40, sizeof di->masks);
    di->section = section;
    di->offset = offset;
    o->ext = di;
    if (bits_out)
        *bits_out = mem;
    return (HBITMAP)gdi_obj_handle(o);
}

/* DCs for a device name: only the display exists.  A memory DC stands in for it; it answers the
 * capability queries (GetDeviceCaps) and takes gamma ramp calls, but is not a window onto the screen. */
static int wieq(const WCHAR *w, const char *ascii)
{
    for (; *ascii; w++, ascii++) {
        WCHAR a = *w, b = (WCHAR)(unsigned char)*ascii;
        if (a >= 'a' && a <= 'z') a = (WCHAR)(a - 32);
        if (b >= 'a' && b <= 'z') b = (WCHAR)(b - 32);
        if (a != b) return 0;
    }
    return *w == 0;
}

API(gdi32, HDC, CreateDCW, (LPCWSTR driver, LPCWSTR device, LPCWSTR port, const void *devmode))
{
    (void)port;
    (void)devmode;
    int ok = (driver && (wieq(driver, "DISPLAY") || wieq(driver, "\\\\.\\DISPLAY1"))) ||
             (!driver && device && wieq(device, "\\\\.\\DISPLAY1"));
    if (!ok) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    HDC dc = __aw_gdi32_CreateCompatibleDC(NULL);
    gdi_dc *d = gdi_get_dc(dc);
    if (d)
        d->is_display = 1;
    return dc;
}

/* ---- gamma: a stored ramp, the real screen is never touched ----------------------------- */
static WORD g_ramp[3][256];
static int g_ramp_init;

static void ramp_linear(WORD r[3][256])
{
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++)
            r[c][i] = (WORD)(i * 257);
}

API(gdi32, BOOL, GetDeviceGammaRamp, (HDC hdc, void *ramp))
{
    if (!ramp || !gdi_get_dc(hdc)) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!g_ramp_init) {
        ramp_linear(g_ramp);
        g_ramp_init = 1;
    }
    memcpy(ramp, g_ramp, sizeof g_ramp);
    return TRUE;
}

API(gdi32, BOOL, SetDeviceGammaRamp, (HDC hdc, void *ramp))
{
    if (!ramp || !gdi_get_dc(hdc)) {
        aw_set_last_error(AW_ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    WORD(*r)[256] = ramp;
    /* Nothing can reprogram the X display's gamma from here.  A ramp that is (nearly) the
     * identity is accepted and stored (SDL restores the original ramp on exit); any other is
     * refused, as the call would not do what the application wants. */
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++) {
            int d = (int)r[c][i] - i * 257;
            if (d < -1024 || d > 1024) {
                aw_set_last_error(E_NOT_SUPPORTED);
                return FALSE;
            }
        }
    memcpy(g_ramp, ramp, sizeof g_ramp);
    g_ramp_init = 1;
    return TRUE;
}

API(gdi32, BOOL, GetICMProfileW, (HDC hdc, DWORD *size, LPWSTR name))
{
    (void)hdc;
    (void)name;
    if (!size) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return FALSE;
    }
    aw_set_last_error(E_FILE_NOT_FOUND); /* no colour profile is associated with the display */
    return FALSE;
}
