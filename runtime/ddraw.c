/* anywin DirectDraw (ddraw.dll), minimal: IDirectDraw, IDirectDraw2, IDirectDraw4 and IDirectDraw7 as a
 * query object for the display, not a surface API.
 *
 * What works: DirectDrawCreate / DirectDrawCreateEx and the class (CoCreateInstance, DllGetClassObject),
 * DirectDrawEnumerate A/W/ExA/ExW (the one display), GetCaps (a 3D-capable display adapter with video
 * memory), GetAvailableVidMem, GetDisplayMode, EnumDisplayModes and SetDisplayMode (the current screen mode,
 * which is the one EnumDisplaySettings reports), GetMonitorFrequency, GetDeviceIdentifier,
 * SetCooperativeLevel, GetFourCCCodes (none) and the methods that only reset state. Programs that use
 * DirectDraw to find out how much video memory there is before they set up Direct3D 9 (which is DXVK's
 * d3d9.dll) get their answers here.
 *
 * What does not: surfaces, palettes and clippers. CreateSurface, CreatePalette, CreateClipper,
 * DuplicateSurface and EnumSurfaces return DDERR_UNSUPPORTED, GetScanLine too, and the interfaces of those
 * objects do not exist.
 *
 * Video memory: the runtime has no GPU memory query outside a Vulkan device (which a DirectDraw program has
 * not created yet), so the adapter reports a fixed 2 GiB less 1 MiB (the most a signed 32-bit size holds,
 * which is how DirectDraw clamps), with 64 MiB of it in use.
 *
 * Every interface is a {vtable, object} record sharing the object's reference count; the versions differ
 * in method count, argument count (SetDisplayMode) and in the size of the surface description. */
#include "user32_int.h"

#define DD_OK 0
#define E_NOINTERFACE ((HRESULT)0x80004002u)
#define E_POINTER ((HRESULT)0x80004003u)
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define CLASS_E_NOAGGREGATION ((HRESULT)0x80040110u)
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111u)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154u)
#define CLSCTX_INPROC_SERVER 0x1
#define CLSCTX_INPROC_HANDLER 0x2
#define DDERR_UNSUPPORTED ((HRESULT)0x80004001u)
#define DDERR_INVALIDPARAMS E_INVALIDARG
#define DDERR_ALREADYINITIALIZED ((HRESULT)0x88760005u)
#define DDERR_INVALIDDIRECTDRAWGUID ((HRESULT)0x88760231u)
#define DDERR_NOTFOUND ((HRESULT)0x887600FFu)
#define DDERR_UNSUPPORTEDMODE ((HRESULT)0x8876024Eu)
#define DDERR_NOTINITIALIZED ((HRESULT)0x800401F0u)

#define DDCAPS_3D 0x00000001u
#define DDCAPS_BLT 0x00000040u
#define DDCAPS_GDI 0x00000400u
#define DDCAPS_CANBLTSYSMEM 0x80000000u
#define DDCAPS2_WIDESURFACES 0x00001000u
#define DDCAPS2_CANRENDERWINDOWED 0x00080000u
#define DDSCL_FULLSCREEN 0x1
#define DDSCL_NORMAL 0x8
#define DDSCL_EXCLUSIVE 0x10
#define DDSCL_SETFOCUSWINDOW 0x80
#define DDSD_HEIGHT 0x2u
#define DDSD_WIDTH 0x4u
#define DDSD_PITCH 0x8u
#define DDSD_PIXELFORMAT 0x1000u
#define DDSD_REFRESHRATE 0x400000u
#define DDPF_RGB 0x40u
#define DDEDM_REFRESHRATES 0x1
#define DDENUMRET_CANCEL 0
#define DDENUMRET_OK 1
#define ENUM_CURRENT_SETTINGS_ ((DWORD)-1)

#define VIDMEM_TOTAL 0x7FF00000u /* 2 GiB less 1 MiB */
#define VIDMEM_USED 0x04000000u

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_S;

/* DDCAPS: dwSize, dwCaps, dwCaps2, ... as DWORD indices; the structure holds nothing but DWORDs, so its
 * layout is the same on x86 and x86-64. */
#define DDCAPS_SIZE_MAX 380
#define CAP_CAPS 1
#define CAP_CAPS2 2
#define CAP_VIDMEMTOTAL 15 /* byte offset 60 */
#define CAP_VIDMEMFREE 16
#define CAP_NUMFOURCC 19   /* byte offset 76 */

typedef struct { DWORD dwSize, dwFlags, dwFourCC, dwRGBBitCount, dwRBitMask, dwGBitMask, dwBBitMask, dwRGBAlphaBitMask; } DDPIXELFORMAT_;
typedef struct { DWORD low, high; } DDCOLORKEY_;
typedef struct {
    DWORD dwSize, dwFlags, dwHeight, dwWidth, lPitch, dwDepth, dwRefreshRate, dwAlphaBitDepth, dwReserved;
    void *lpSurface;
    DDCOLORKEY_ ck[4];
    DDPIXELFORMAT_ pf;
    DWORD caps[4]; /* DDSCAPS2; DDSCAPS (the first DWORD) in the old structure */
    DWORD dwTextureStage;
} DDSURFACEDESC2_;
/* sizeof(DDSURFACEDESC): up to and including the 4-byte DDSCAPS, padded to the structure's alignment */
#define DDSURFACEDESC1_SIZE ((offsetof(DDSURFACEDESC2_, caps) + 4 + _Alignof(DDSURFACEDESC2_) - 1) & ~(_Alignof(DDSURFACEDESC2_) - 1))

typedef struct {
    char szDriver[512], szDescription[512];
    uint64_t liDriverVersion;
    DWORD dwVendorId, dwDeviceId, dwSubSysId, dwRevision;
    GUID_S guidDeviceIdentifier;
    DWORD dwWHQLLevel;
} DDDEVICEIDENTIFIER2_;

static const GUID_S IID_IUnknown_ = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_IClassFactory_ = {0x00000001, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_IDirectDraw_ = {0x6C14DB80, 0xA733, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID_S IID_IDirectDraw2_ = {0xB3A6F3E0, 0x2B43, 0x11CF, {0xA2, 0xDE, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56}};
static const GUID_S IID_IDirectDraw4_ = {0x9C59509A, 0x39BD, 0x11D1, {0x8C, 0x4A, 0x00, 0xC0, 0x4F, 0xD9, 0x30, 0xC5}};
static const GUID_S IID_IDirectDraw7_ = {0x15E65EC0, 0x3B9C, 0x11D2, {0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B}};
static const GUID_S CLSID_DirectDraw_ = {0xD7B70EE0, 0x4340, 0x11CF, {0xB0, 0x63, 0x00, 0x20, 0xAF, 0xC2, 0xCD, 0x35}};
static const GUID_S CLSID_DirectDraw7_ = {0x3C305196, 0x50DB, 0x11D3, {0x9C, 0xFE, 0x00, 0xC0, 0x4F, 0xD9, 0x30, 0xC5}};
static const GUID_S g_adapter_guid = {0x41574E49, 0x4452, 0x4157, {0x80, 0x01, 0x41, 0x4E, 0x59, 0x57, 0x49, 0x4E}};

static int guid_eq(const GUID_S *a, const GUID_S *b) { return a && b && !memcmp(a, b, sizeof *a); }
static LONG ref_inc(LONG *r) { return __atomic_add_fetch(r, 1, __ATOMIC_ACQ_REL); }
static LONG ref_dec(LONG *r) { return __atomic_sub_fetch(r, 1, __ATOMIC_ACQ_REL); }

extern BOOL WINAPI __aw_user32_EnumDisplaySettingsW(const WCHAR *dev, DWORD mode, DEVMODEW *dm);
extern HANDLE WINAPI __aw_user32_MonitorFromPoint(POINT, DWORD);

typedef struct DDO DDO;
typedef struct { const void *vtbl; DDO *o; int ver; } DDI;
struct DDO {
    DDI i1, i2, i4, i7; /* IDirectDraw, 2, 4, 7 */
    LONG refs;
    int initialized;
    DWORD coop;
    HWND hwnd;
};

static const void *const vtbl1[], *const vtbl2[], *const vtbl4[], *const vtbl7[];

static DDO *dd_new(int initialized)
{
    DDO *o = calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->i1 = (DDI){vtbl1, o, 1};
    o->i2 = (DDI){vtbl2, o, 2};
    o->i4 = (DDI){vtbl4, o, 4};
    o->i7 = (DDI){vtbl7, o, 7};
    o->refs = 1;
    o->initialized = initialized;
    return o;
}

/* the current display mode; the screen is the only mode there is */
static int current_mode(DEVMODEW *dm)
{
    memset(dm, 0, sizeof *dm);
    dm->dmSize = sizeof *dm;
    if (!__aw_user32_EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS_, dm) || !dm->dmPelsWidth || !dm->dmPelsHeight) {
        dm->dmPelsWidth = 1024;
        dm->dmPelsHeight = 768;
        dm->dmBitsPerPel = 32;
        dm->dmDisplayFrequency = 60;
    }
    return 1;
}

/* a surface description of the display mode, in the structure the interface version uses */
static void mode_desc(int ver, const DEVMODEW *m, int refresh, DDSURFACEDESC2_ *d)
{
    memset(d, 0, sizeof *d);
    d->dwSize = ver <= 2 ? (DWORD)DDSURFACEDESC1_SIZE : (DWORD)sizeof *d;
    d->dwFlags = DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | (refresh ? DDSD_REFRESHRATE : 0);
    d->dwHeight = m->dmPelsHeight;
    d->dwWidth = m->dmPelsWidth;
    d->lPitch = m->dmPelsWidth * (m->dmBitsPerPel / 8);
    d->dwRefreshRate = refresh ? m->dmDisplayFrequency : 0;
    d->pf.dwSize = sizeof d->pf;
    d->pf.dwFlags = DDPF_RGB;
    d->pf.dwRGBBitCount = m->dmBitsPerPel;
    if (m->dmBitsPerPel == 16) {
        d->pf.dwRBitMask = 0xF800;
        d->pf.dwGBitMask = 0x07E0;
        d->pf.dwBBitMask = 0x001F;
    } else {
        d->pf.dwRBitMask = 0x00FF0000;
        d->pf.dwGBitMask = 0x0000FF00;
        d->pf.dwBBitMask = 0x000000FF;
    }
}

/* ---- IDirectDraw* ---------------------------------------------------------------------------- */
static HRESULT WINAPI dd_QueryInterface(DDI *This, const GUID_S *iid, void **out)
{
    DDO *o = This->o;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid)
        return DDERR_INVALIDPARAMS;
    DDI *r = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDirectDraw_))
        r = &o->i1;
    else if (guid_eq(iid, &IID_IDirectDraw2_))
        r = &o->i2;
    else if (guid_eq(iid, &IID_IDirectDraw4_))
        r = &o->i4;
    else if (guid_eq(iid, &IID_IDirectDraw7_))
        r = &o->i7;
    if (!r)
        return E_NOINTERFACE;
    ref_inc(&o->refs);
    *out = r;
    return DD_OK;
}
static ULONG WINAPI dd_AddRef(DDI *This) { return (ULONG)ref_inc(&This->o->refs); }
static ULONG WINAPI dd_Release(DDI *This)
{
    LONG r = ref_dec(&This->o->refs);
    if (!r)
        free(This->o);
    return (ULONG)r;
}

#define NEEDINIT(This)                                                                                     \
    do {                                                                                                   \
        if (!(This)->o->initialized)                                                                       \
            return DDERR_NOTINITIALIZED;                                                                   \
    } while (0)

static HRESULT WINAPI dd_Compact(DDI *This)
{
    NEEDINIT(This);
    return DD_OK;
}
static HRESULT WINAPI dd_CreateClipper(DDI *This, DWORD flags, void **out, void *outer)
{
    NEEDINIT(This);
    if (out)
        *out = NULL;
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_CreatePalette(DDI *This, DWORD flags, void *entries, void **out, void *outer)
{
    NEEDINIT(This);
    if (out)
        *out = NULL;
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_CreateSurface(DDI *This, void *desc, void **out, void *outer)
{
    NEEDINIT(This);
    TRACE("ddraw: CreateSurface unsupported\n");
    if (out)
        *out = NULL;
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_DuplicateSurface(DDI *This, void *src, void **out)
{
    NEEDINIT(This);
    if (out)
        *out = NULL;
    return DDERR_UNSUPPORTED;
}

typedef HRESULT(WINAPI *ddenummodes_cb)(DDSURFACEDESC2_ *desc, void *ctx);

static HRESULT WINAPI dd_EnumDisplayModes(DDI *This, DWORD flags, DDSURFACEDESC2_ *filter, void *ctx, ddenummodes_cb cb)
{
    NEEDINIT(This);
    if (!cb)
        return DDERR_INVALIDPARAMS;
    int refresh = (flags & DDEDM_REFRESHRATES) != 0;
    DEVMODEW seen[64];
    int nseen = 0;
    for (DWORD i = 0; i < 256; i++) {
        DEVMODEW m;
        memset(&m, 0, sizeof m);
        m.dmSize = sizeof m;
        if (!__aw_user32_EnumDisplaySettingsW(NULL, i, &m))
            break;
        if (filter) {
            if ((filter->dwFlags & DDSD_WIDTH) && filter->dwWidth != m.dmPelsWidth)
                continue;
            if ((filter->dwFlags & DDSD_HEIGHT) && filter->dwHeight != m.dmPelsHeight)
                continue;
            if ((filter->dwFlags & DDSD_PIXELFORMAT) && filter->pf.dwRGBBitCount != m.dmBitsPerPel)
                continue;
            if ((filter->dwFlags & DDSD_REFRESHRATE) && filter->dwRefreshRate != m.dmDisplayFrequency)
                continue;
        }
        int dup = 0;
        for (int k = 0; k < nseen; k++)
            if (seen[k].dmPelsWidth == m.dmPelsWidth && seen[k].dmPelsHeight == m.dmPelsHeight &&
                seen[k].dmBitsPerPel == m.dmBitsPerPel && (!refresh || seen[k].dmDisplayFrequency == m.dmDisplayFrequency))
                dup = 1;
        if (dup)
            continue;
        if (nseen < 64)
            seen[nseen++] = m;
        DDSURFACEDESC2_ d;
        mode_desc(This->ver, &m, refresh, &d);
        if (cb(&d, ctx) == DDENUMRET_CANCEL)
            break;
    }
    return DD_OK;
}
static HRESULT WINAPI dd_EnumSurfaces(DDI *This, DWORD flags, void *desc, void *ctx, void *cb)
{
    NEEDINIT(This);
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_FlipToGDISurface(DDI *This)
{
    NEEDINIT(This);
    return DD_OK;
}

static HRESULT WINAPI dd_GetCaps(DDI *This, DWORD *hal, DWORD *hel)
{
    NEEDINIT(This);
    if (!hal && !hel)
        return DDERR_INVALIDPARAMS;
    for (int k = 0; k < 2; k++) {
        DWORD *c = k ? hel : hal;
        if (!c)
            continue;
        DWORD size = c[0];
        if (size < 64 || size > 4096)
            return DDERR_INVALIDPARAMS;
        memset(c, 0, size);
        c[0] = size;
        c[CAP_CAPS] = DDCAPS_3D | DDCAPS_BLT | DDCAPS_GDI | DDCAPS_CANBLTSYSMEM;
        c[CAP_CAPS2] = DDCAPS2_WIDESURFACES | DDCAPS2_CANRENDERWINDOWED;
        if (k == 0) { /* the driver (HAL) has the video memory, the emulation layer (HEL) has none */
            c[CAP_VIDMEMTOTAL] = VIDMEM_TOTAL;
            c[CAP_VIDMEMFREE] = VIDMEM_TOTAL - VIDMEM_USED;
        }
    }
    return DD_OK;
}

static HRESULT WINAPI dd_GetDisplayMode(DDI *This, DDSURFACEDESC2_ *desc)
{
    NEEDINIT(This);
    if (!desc)
        return DDERR_INVALIDPARAMS;
    DWORD want = This->ver <= 2 ? (DWORD)DDSURFACEDESC1_SIZE : (DWORD)sizeof *desc;
    if (desc->dwSize < want)
        return DDERR_INVALIDPARAMS;
    DEVMODEW m;
    current_mode(&m);
    DDSURFACEDESC2_ d;
    mode_desc(This->ver, &m, 1, &d);
    DWORD size = desc->dwSize;
    memset(desc, 0, size);
    memcpy(desc, &d, want);
    desc->dwSize = size;
    return DD_OK;
}

static HRESULT WINAPI dd_GetFourCCCodes(DDI *This, DWORD *num, DWORD *codes)
{
    NEEDINIT(This);
    if (!num)
        return DDERR_INVALIDPARAMS;
    *num = 0;
    return DD_OK;
}
static HRESULT WINAPI dd_GetGDISurface(DDI *This, void **out)
{
    NEEDINIT(This);
    if (out)
        *out = NULL;
    return DDERR_NOTFOUND;
}
static HRESULT WINAPI dd_GetMonitorFrequency(DDI *This, DWORD *hz)
{
    NEEDINIT(This);
    if (!hz)
        return DDERR_INVALIDPARAMS;
    DEVMODEW m;
    current_mode(&m);
    *hz = m.dmDisplayFrequency ? m.dmDisplayFrequency : 60;
    return DD_OK;
}
static HRESULT WINAPI dd_GetScanLine(DDI *This, DWORD *line)
{
    NEEDINIT(This);
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_GetVerticalBlankStatus(DDI *This, BOOL *vb)
{
    NEEDINIT(This);
    if (!vb)
        return DDERR_INVALIDPARAMS;
    *vb = FALSE;
    return DD_OK;
}
static HRESULT WINAPI dd_Initialize(DDI *This, const GUID_S *guid)
{
    if (This->o->initialized)
        return DDERR_ALREADYINITIALIZED;
    if (guid)
        return DDERR_INVALIDDIRECTDRAWGUID;
    This->o->initialized = 1;
    return DD_OK;
}
static HRESULT WINAPI dd_RestoreDisplayMode(DDI *This)
{
    NEEDINIT(This);
    return DD_OK;
}
static HRESULT WINAPI dd_SetCooperativeLevel(DDI *This, HWND hwnd, DWORD flags)
{
    NEEDINIT(This);
    if (!(flags & (DDSCL_NORMAL | DDSCL_EXCLUSIVE | DDSCL_SETFOCUSWINDOW)))
        return DDERR_INVALIDPARAMS;
    This->o->coop = flags;
    This->o->hwnd = hwnd;
    TRACE("ddraw: SetCooperativeLevel %#x\n", flags);
    return DD_OK;
}

/* the screen cannot be reconfigured: the current mode is accepted, others are not available */
static HRESULT set_mode(DDI *This, DWORD w, DWORD h, DWORD bpp)
{
    NEEDINIT(This);
    DEVMODEW m;
    current_mode(&m);
    if (w == m.dmPelsWidth && h == m.dmPelsHeight && bpp == m.dmBitsPerPel)
        return DD_OK;
    TRACE("ddraw: SetDisplayMode %ux%ux%u refused (the screen is %ux%ux%u)\n", w, h, bpp, m.dmPelsWidth, m.dmPelsHeight,
          m.dmBitsPerPel);
    return DDERR_UNSUPPORTEDMODE;
}
static HRESULT WINAPI dd_SetDisplayMode1(DDI *This, DWORD w, DWORD h, DWORD bpp) { return set_mode(This, w, h, bpp); }
static HRESULT WINAPI dd_SetDisplayMode2(DDI *This, DWORD w, DWORD h, DWORD bpp, DWORD hz, DWORD flags)
{
    return set_mode(This, w, h, bpp);
}
static HRESULT WINAPI dd_WaitForVerticalBlank(DDI *This, DWORD flags, HANDLE ev)
{
    NEEDINIT(This);
    return DD_OK;
}

/* IDirectDraw2 and later */
static HRESULT WINAPI dd_GetAvailableVidMem(DDI *This, void *caps, DWORD *total, DWORD *free_)
{
    NEEDINIT(This);
    if (!total && !free_)
        return DDERR_INVALIDPARAMS;
    if (total)
        *total = VIDMEM_TOTAL;
    if (free_)
        *free_ = VIDMEM_TOTAL - VIDMEM_USED;
    TRACE("ddraw: GetAvailableVidMem -> %u / %u\n", VIDMEM_TOTAL - VIDMEM_USED, VIDMEM_TOTAL);
    return DD_OK;
}

/* IDirectDraw4 and later */
static HRESULT WINAPI dd_GetSurfaceFromDC(DDI *This, HDC dc, void **out)
{
    NEEDINIT(This);
    if (out)
        *out = NULL;
    return DDERR_NOTFOUND;
}
static HRESULT WINAPI dd_RestoreAllSurfaces(DDI *This)
{
    NEEDINIT(This);
    return DD_OK;
}
static HRESULT WINAPI dd_TestCooperativeLevel(DDI *This)
{
    NEEDINIT(This);
    return DD_OK;
}
static HRESULT WINAPI dd_GetDeviceIdentifier(DDI *This, DDDEVICEIDENTIFIER2_ *id, DWORD flags)
{
    NEEDINIT(This);
    if (!id)
        return DDERR_INVALIDPARAMS;
    memset(id, 0, sizeof *id);
    snprintf(id->szDriver, sizeof id->szDriver, "anywin");
    snprintf(id->szDescription, sizeof id->szDescription, "anywin display adapter");
    id->liDriverVersion = 0x0006000E00000000ull; /* 6.14: a Windows XP-era driver version, as DirectDraw reports */
    id->guidDeviceIdentifier = g_adapter_guid;
    return DD_OK;
}

/* IDirectDraw7 */
static HRESULT WINAPI dd_StartModeTest(DDI *This, SIZE *modes, DWORD n, DWORD flags)
{
    NEEDINIT(This);
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI dd_EvaluateMode(DDI *This, DWORD flags, DWORD *timeout)
{
    NEEDINIT(This);
    return DDERR_UNSUPPORTED;
}

#define COMMON_HEAD                                                                                        \
    (void *)dd_QueryInterface, (void *)dd_AddRef, (void *)dd_Release, (void *)dd_Compact,                  \
    (void *)dd_CreateClipper, (void *)dd_CreatePalette, (void *)dd_CreateSurface,                          \
    (void *)dd_DuplicateSurface, (void *)dd_EnumDisplayModes, (void *)dd_EnumSurfaces,                     \
    (void *)dd_FlipToGDISurface, (void *)dd_GetCaps, (void *)dd_GetDisplayMode,                            \
    (void *)dd_GetFourCCCodes, (void *)dd_GetGDISurface, (void *)dd_GetMonitorFrequency,                   \
    (void *)dd_GetScanLine, (void *)dd_GetVerticalBlankStatus, (void *)dd_Initialize,                      \
    (void *)dd_RestoreDisplayMode, (void *)dd_SetCooperativeLevel
#define COMMON_TAIL (void *)dd_WaitForVerticalBlank

static const void *const vtbl1[] = {COMMON_HEAD, (void *)dd_SetDisplayMode1, COMMON_TAIL};
static const void *const vtbl2[] = {COMMON_HEAD, (void *)dd_SetDisplayMode2, COMMON_TAIL, (void *)dd_GetAvailableVidMem};
static const void *const vtbl4[] = {COMMON_HEAD,
                                    (void *)dd_SetDisplayMode2,
                                    COMMON_TAIL,
                                    (void *)dd_GetAvailableVidMem,
                                    (void *)dd_GetSurfaceFromDC,
                                    (void *)dd_RestoreAllSurfaces,
                                    (void *)dd_TestCooperativeLevel,
                                    (void *)dd_GetDeviceIdentifier};
static const void *const vtbl7[] = {COMMON_HEAD,
                                    (void *)dd_SetDisplayMode2,
                                    COMMON_TAIL,
                                    (void *)dd_GetAvailableVidMem,
                                    (void *)dd_GetSurfaceFromDC,
                                    (void *)dd_RestoreAllSurfaces,
                                    (void *)dd_TestCooperativeLevel,
                                    (void *)dd_GetDeviceIdentifier,
                                    (void *)dd_StartModeTest,
                                    (void *)dd_EvaluateMode};

/* ======================================================================
 * exports
 * ====================================================================== */
/* lpGUID of DirectDrawCreate*: NULL (the active display) or DDCREATE_HARDWAREONLY / DDCREATE_EMULATIONONLY (1, 2) */
static int create_guid_ok(const GUID_S *g) { return !g || (uintptr_t)g == 1 || (uintptr_t)g == 2 || guid_eq(g, &g_adapter_guid); }

static HRESULT create_with(const GUID_S *guid, const GUID_S *iid, void **out, void *outer)
{
    if (!out)
        return DDERR_INVALIDPARAMS;
    *out = NULL;
    if (!create_guid_ok(guid))
        return DDERR_INVALIDDIRECTDRAWGUID;
    if (outer)
        return CLASS_E_NOAGGREGATION;
    DDO *o = dd_new(1);
    if (!o)
        return E_OUTOFMEMORY;
    HRESULT hr = dd_QueryInterface(&o->i1, iid, out);
    dd_Release(&o->i1);
    return hr;
}

API(ddraw, HRESULT, DirectDrawCreate, (const GUID_S *guid, void **out, void *outer))
{
    return create_with(guid, &IID_IDirectDraw_, out, outer);
}

API(ddraw, HRESULT, DirectDrawCreateEx, (const GUID_S *guid, void **out, const GUID_S *iid, void *outer))
{
    if (!out)
        return DDERR_INVALIDPARAMS;
    *out = NULL;
    if (!guid_eq(iid, &IID_IDirectDraw7_))
        return DDERR_INVALIDPARAMS; /* DirectDrawCreateEx makes IDirectDraw7 and nothing else */
    return create_with(guid, iid, out, outer);
}

API(ddraw, HRESULT, DirectDrawCreateClipper, (DWORD flags, void **out, void *outer))
{
    if (out)
        *out = NULL;
    return DDERR_UNSUPPORTED;
}

typedef BOOL(WINAPI *ddenum_a)(GUID_S *guid, const char *desc, const char *name, void *ctx);
typedef BOOL(WINAPI *ddenum_w)(GUID_S *guid, const WCHAR *desc, const WCHAR *name, void *ctx);
typedef BOOL(WINAPI *ddenumex_a)(GUID_S *guid, const char *desc, const char *name, void *ctx, HMONITOR mon);
typedef BOOL(WINAPI *ddenumex_w)(GUID_S *guid, const WCHAR *desc, const WCHAR *name, void *ctx, HMONITOR mon);

static void widen(WCHAR *dst, const char *s)
{
    while ((*dst++ = (WCHAR)(unsigned char)*s++))
        ;
}

/* the one display: the active driver (GUID NULL), as DirectDraw lists the primary display */
API(ddraw, HRESULT, DirectDrawEnumerateA, (ddenum_a cb, void *ctx))
{
    if (!cb)
        return DDERR_INVALIDPARAMS;
    cb(NULL, "anywin display adapter", "display", ctx);
    return DD_OK;
}
API(ddraw, HRESULT, DirectDrawEnumerateW, (ddenum_w cb, void *ctx))
{
    if (!cb)
        return DDERR_INVALIDPARAMS;
    WCHAR d[32], n[16];
    widen(d, "anywin display adapter");
    widen(n, "display");
    cb(NULL, d, n, ctx);
    return DD_OK;
}
API(ddraw, HRESULT, DirectDrawEnumerateExA, (ddenumex_a cb, void *ctx, DWORD flags))
{
    if (!cb || (flags & ~0x7u))
        return DDERR_INVALIDPARAMS;
    cb(NULL, "anywin display adapter", "display", ctx, __aw_user32_MonitorFromPoint((POINT){0, 0}, 1));
    return DD_OK;
}
API(ddraw, HRESULT, DirectDrawEnumerateExW, (ddenumex_w cb, void *ctx, DWORD flags))
{
    if (!cb || (flags & ~0x7u))
        return DDERR_INVALIDPARAMS;
    WCHAR d[32], n[16];
    widen(d, "anywin display adapter");
    widen(n, "display");
    cb(NULL, d, n, ctx, __aw_user32_MonitorFromPoint((POINT){0, 0}, 1));
    return DD_OK;
}

/* ---- COM class --------------------------------------------------------------------------------- */
static int is_ddraw_clsid(const GUID_S *c) { return guid_eq(c, &CLSID_DirectDraw_) || guid_eq(c, &CLSID_DirectDraw7_); }

static HRESULT create_uninitialized(void *outer, const GUID_S *iid, void **out)
{
    if (outer)
        return CLASS_E_NOAGGREGATION;
    DDO *o = dd_new(0); /* the program calls IDirectDraw::Initialize */
    if (!o)
        return E_OUTOFMEMORY;
    HRESULT hr = dd_QueryInterface(&o->i1, iid, out);
    dd_Release(&o->i1);
    return hr;
}

/* ole32!CoCreateInstance for CLSID_DirectDraw and CLSID_DirectDraw7 (called by com.c) */
HRESULT aw_ddraw_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out)
{
    if (out)
        *out = NULL;
    if (!is_ddraw_clsid(clsid) || !(ctx & (CLSCTX_INPROC_SERVER | CLSCTX_INPROC_HANDLER)))
        return REGDB_E_CLASSNOTREG;
    if (!out || !iid)
        return E_POINTER;
    return create_uninitialized(outer, iid, out);
}

typedef struct { const void *vtbl; } CF;
static HRESULT WINAPI cf_QueryInterface(CF *This, const GUID_S *iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) {
        *out = This;
        return DD_OK;
    }
    return E_NOINTERFACE;
}
static ULONG WINAPI cf_AddRef(CF *This) { return 2; }
static ULONG WINAPI cf_Release(CF *This) { return 1; }
static HRESULT WINAPI cf_CreateInstance(CF *This, void *outer, const GUID_S *iid, void **out)
{
    if (!out || !iid)
        return E_POINTER;
    return create_uninitialized(outer, iid, out);
}
static HRESULT WINAPI cf_LockServer(CF *This, BOOL lock) { return DD_OK; }
static const void *const cf_vtbl[] = {(void *)cf_QueryInterface, (void *)cf_AddRef, (void *)cf_Release,
                                      (void *)cf_CreateInstance, (void *)cf_LockServer};
static CF g_cf = {cf_vtbl};

API(ddraw, HRESULT, DllGetClassObject, (const GUID_S *clsid, const GUID_S *iid, void **out))
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!is_ddraw_clsid(clsid))
        return CLASS_E_CLASSNOTAVAILABLE;
    return cf_QueryInterface(&g_cf, iid, out);
}

API(ddraw, HRESULT, DllCanUnloadNow, (void)) { return 1; /* S_FALSE */ }
