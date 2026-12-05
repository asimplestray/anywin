/* DirectDraw probe (x86-64 and x86): what a game asks of DirectDraw before it sets up Direct3D 9.
 * DirectDrawCreateEx(IID_IDirectDraw7), GetCaps, GetAvailableVidMem, GetDisplayMode, EnumDisplayModes,
 * SetCooperativeLevel, GetDeviceIdentifier, the older interfaces by QueryInterface, DirectDrawCreate,
 * enumeration, the COM class, and the surface calls that are not supported.
 * Prints "ok NAME" / "FAIL NAME" lines and "done fails=N"; exit status 0 when nothing failed. */
#include <windows.h>
#include <ddraw.h>
#include <stdio.h>
#include <string.h>

static const GUID IID_IDirect3D7_ = {0xf5049e77, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};
static int fails;
#define CHECK(name, cond)                                                                                  \
    do {                                                                                                   \
        if (cond)                                                                                          \
            printf("ok %s\n", name);                                                                       \
        else {                                                                                             \
            printf("FAIL %s\n", name);                                                                     \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)
#define CHECKHR(name, hr, want)                                                                            \
    do {                                                                                                   \
        HRESULT h_ = (hr);                                                                                 \
        if (h_ == (want))                                                                                  \
            printf("ok %s\n", name);                                                                       \
        else {                                                                                             \
            printf("FAIL %s (hr=%08lx, want %08lx)\n", name, (unsigned long)h_, (unsigned long)(HRESULT)(want)); \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

static int mode_count, mode_has_current;
static int g_w, g_h;
static HRESULT WINAPI mode_cb(LPDDSURFACEDESC2 d, LPVOID ctx)
{
    mode_count++;
    if (d->dwSize == sizeof *d && (int)d->dwWidth == g_w && (int)d->dwHeight == g_h && d->ddpfPixelFormat.dwRGBBitCount == 32)
        mode_has_current = 1;
    return DDENUMRET_OK;
}
static int mode1_count;
static HRESULT WINAPI mode1_cb(LPDDSURFACEDESC d, LPVOID ctx)
{
    if (d->dwSize == sizeof *d)
        mode1_count++;
    return DDENUMRET_OK;
}

static int enum_count, enumex_count;
static BOOL WINAPI enum_cb(GUID *g, LPSTR desc, LPSTR name, LPVOID ctx)
{
    enum_count++;
    return TRUE;
}
static BOOL WINAPI enumex_cb(GUID *g, LPSTR desc, LPSTR name, LPVOID ctx, HMONITOR mon)
{
    enumex_count++;
    return TRUE;
}

int main(void)
{
    g_w = GetSystemMetrics(SM_CXSCREEN);
    g_h = GetSystemMetrics(SM_CYSCREEN);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    LPDIRECTDRAW7 dd = NULL;
    HRESULT hr = DirectDrawCreateEx(NULL, (void **)&dd, &IID_IDirectDraw7, NULL);
    CHECKHR("DirectDrawCreateEx", hr, DD_OK);
    if (hr != DD_OK || !dd) {
        printf("done fails=%d\n", fails + 1);
        return 1;
    }
    LPDIRECTDRAW7 bad = (LPDIRECTDRAW7)1;
    CHECKHR("DirectDrawCreateEx_wrong_iid", DirectDrawCreateEx(NULL, (void **)&bad, &IID_IDirectDraw4, NULL), DDERR_INVALIDPARAMS);
    CHECK("DirectDrawCreateEx_wrong_iid_null_out", bad == NULL);

    CHECKHR("SetCooperativeLevel", IDirectDraw7_SetCooperativeLevel(dd, GetDesktopWindow(), DDSCL_NORMAL), DD_OK);
    CHECKHR("SetCooperativeLevel_zero_flags", IDirectDraw7_SetCooperativeLevel(dd, NULL, 0), DDERR_INVALIDPARAMS);
    CHECKHR("TestCooperativeLevel", IDirectDraw7_TestCooperativeLevel(dd), DD_OK);

    /* caps: the driver caps carry the video memory */
    DDCAPS hal, hel;
    memset(&hal, 0, sizeof hal);
    memset(&hel, 0, sizeof hel);
    hal.dwSize = sizeof hal;
    hel.dwSize = sizeof hel;
    CHECKHR("GetCaps", IDirectDraw7_GetCaps(dd, &hal, &hel), DD_OK);
    CHECK("caps_size_kept", hal.dwSize == sizeof hal && hel.dwSize == sizeof hel);
    CHECK("caps_3d", (hal.dwCaps & DDCAPS_3D) != 0);
    CHECK("caps_video_memory", hal.dwVidMemTotal >= 0x10000000u && hal.dwVidMemTotal < 0x80000000u && hal.dwVidMemFree > 0 &&
                                   hal.dwVidMemFree <= hal.dwVidMemTotal);
    DDCAPS only;
    memset(&only, 0, sizeof only);
    only.dwSize = sizeof only;
    CHECKHR("GetCaps_hal_only", IDirectDraw7_GetCaps(dd, &only, NULL), DD_OK);
    memset(&only, 0, sizeof only);
    CHECKHR("GetCaps_no_size", IDirectDraw7_GetCaps(dd, &only, NULL), DDERR_INVALIDPARAMS);

    /* video memory: what games read to size their texture budget */
    DWORD total = 0, free_ = 0;
    DDSCAPS2 sc;
    memset(&sc, 0, sizeof sc);
    sc.dwCaps = DDSCAPS_VIDEOMEMORY;
    CHECKHR("GetAvailableVidMem", IDirectDraw7_GetAvailableVidMem(dd, &sc, &total, &free_), DD_OK);
    printf("# video memory total %lu free %lu\n", (unsigned long)total, (unsigned long)free_);
    CHECK("vidmem_values", total >= 0x10000000u && total < 0x80000000u && free_ > 0 && free_ <= total);
    CHECK("vidmem_consistent_with_caps", total == hal.dwVidMemTotal && free_ == hal.dwVidMemFree);
    CHECKHR("GetAvailableVidMem_free_only", IDirectDraw7_GetAvailableVidMem(dd, &sc, NULL, &free_), DD_OK);
    CHECKHR("GetAvailableVidMem_nothing", IDirectDraw7_GetAvailableVidMem(dd, &sc, NULL, NULL), DDERR_INVALIDPARAMS);

    /* display mode: the screen, 32 bpp */
    DDSURFACEDESC2 sd;
    memset(&sd, 0, sizeof sd);
    sd.dwSize = sizeof sd;
    CHECKHR("GetDisplayMode", IDirectDraw7_GetDisplayMode(dd, &sd), DD_OK);
    printf("# display mode %lux%lu, %lu bpp, %lu Hz\n", (unsigned long)sd.dwWidth, (unsigned long)sd.dwHeight,
           (unsigned long)sd.ddpfPixelFormat.dwRGBBitCount, (unsigned long)sd.dwRefreshRate);
    CHECK("display_size_is_screen", (int)sd.dwWidth == g_w && (int)sd.dwHeight == g_h);
    CHECK("display_32bpp", sd.ddpfPixelFormat.dwRGBBitCount == 32 && (sd.ddpfPixelFormat.dwFlags & DDPF_RGB) &&
                               sd.ddpfPixelFormat.dwRBitMask == 0x00FF0000 && sd.ddpfPixelFormat.dwBBitMask == 0x000000FF);
    CHECK("display_pitch", sd.lPitch == sd.dwWidth * 4 && sd.dwSize == sizeof sd);
    memset(&sd, 0, sizeof sd);
    sd.dwSize = 8;
    CHECKHR("GetDisplayMode_small_struct", IDirectDraw7_GetDisplayMode(dd, &sd), DDERR_INVALIDPARAMS);
    DWORD hz = 0;
    CHECKHR("GetMonitorFrequency", IDirectDraw7_GetMonitorFrequency(dd, &hz), DD_OK);
    CHECK("monitor_frequency", hz >= 24 && hz <= 480);
    CHECKHR("SetDisplayMode_current", IDirectDraw7_SetDisplayMode(dd, g_w, g_h, 32, 0, 0), DD_OK);
    CHECKHR("SetDisplayMode_other", IDirectDraw7_SetDisplayMode(dd, 3, 3, 8, 0, 0), DDERR_UNSUPPORTEDMODE);
    CHECKHR("RestoreDisplayMode", IDirectDraw7_RestoreDisplayMode(dd), DD_OK);
    CHECKHR("EnumDisplayModes", IDirectDraw7_EnumDisplayModes(dd, 0, NULL, NULL, mode_cb), DD_OK);
    CHECK("enum_modes_has_current", mode_count >= 1 && mode_has_current);

    /* the device */
    DDDEVICEIDENTIFIER2 id;
    memset(&id, 0xAA, sizeof id);
    CHECKHR("GetDeviceIdentifier", IDirectDraw7_GetDeviceIdentifier(dd, &id, 0), DD_OK);
    CHECK("device_identifier_text", id.szDriver[0] && id.szDescription[0]);
    DWORD ncodes = 7;
    CHECKHR("GetFourCCCodes", IDirectDraw7_GetFourCCCodes(dd, &ncodes, NULL), DD_OK);
    CHECK("no_fourcc_codes", ncodes == 0);
    BOOL vb = TRUE;
    CHECKHR("GetVerticalBlankStatus", IDirectDraw7_GetVerticalBlankStatus(dd, &vb), DD_OK);

    /* surfaces are not supported: the call fails cleanly */
    DDSURFACEDESC2 want;
    memset(&want, 0, sizeof want);
    want.dwSize = sizeof want;
    want.dwFlags = DDSD_CAPS;
    want.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    LPDIRECTDRAWSURFACE7 surf = (LPDIRECTDRAWSURFACE7)1;
    CHECKHR("CreateSurface_unsupported", IDirectDraw7_CreateSurface(dd, &want, &surf, NULL), DDERR_UNSUPPORTED);
    CHECK("CreateSurface_null_out", surf == NULL);
    LPDIRECTDRAWCLIPPER clip = (LPDIRECTDRAWCLIPPER)1;
    CHECKHR("CreateClipper_unsupported", IDirectDraw7_CreateClipper(dd, 0, &clip, NULL), DDERR_UNSUPPORTED);
    DWORD line = 0;
    CHECKHR("GetScanLine_unsupported", IDirectDraw7_GetScanLine(dd, &line), DDERR_UNSUPPORTED);

    /* the older interfaces of the same object, each with its own structure sizes */
    LPDIRECTDRAW dd1 = NULL;
    CHECKHR("QI_IDirectDraw", IDirectDraw7_QueryInterface(dd, &IID_IDirectDraw, (void **)&dd1), DD_OK);
    if (dd1) {
        DDSURFACEDESC sd1;
        memset(&sd1, 0, sizeof sd1);
        sd1.dwSize = sizeof sd1;
        CHECKHR("v1_GetDisplayMode", IDirectDraw_GetDisplayMode(dd1, &sd1), DD_OK);
        CHECK("v1_display_size", (int)sd1.dwWidth == g_w && (int)sd1.dwHeight == g_h && sd1.ddpfPixelFormat.dwRGBBitCount == 32);
        CHECKHR("v1_SetDisplayMode_current", IDirectDraw_SetDisplayMode(dd1, g_w, g_h, 32), DD_OK);
        CHECKHR("v1_EnumDisplayModes", IDirectDraw_EnumDisplayModes(dd1, 0, NULL, NULL, mode1_cb), DD_OK);
        CHECK("v1_enum_modes", mode1_count >= 1);
        DDCAPS c1;
        memset(&c1, 0, sizeof c1);
        c1.dwSize = sizeof c1;
        CHECKHR("v1_GetCaps", IDirectDraw_GetCaps(dd1, &c1, NULL), DD_OK);
        IDirectDraw_Release(dd1);
    }
    LPDIRECTDRAW2 dd2 = NULL;
    CHECKHR("QI_IDirectDraw2", IDirectDraw7_QueryInterface(dd, &IID_IDirectDraw2, (void **)&dd2), DD_OK);
    if (dd2) {
        DWORD t2 = 0, f2 = 0;
        DDSCAPS c2 = {DDSCAPS_VIDEOMEMORY};
        CHECKHR("v2_GetAvailableVidMem", IDirectDraw2_GetAvailableVidMem(dd2, &c2, &t2, &f2), DD_OK);
        CHECK("v2_vidmem", t2 == total && f2 > 0);
        CHECKHR("v2_SetDisplayMode_current", IDirectDraw2_SetDisplayMode(dd2, g_w, g_h, 32, 0, 0), DD_OK);
        IDirectDraw2_Release(dd2);
    }
    LPDIRECTDRAW4 dd4 = NULL;
    CHECKHR("QI_IDirectDraw4", IDirectDraw7_QueryInterface(dd, &IID_IDirectDraw4, (void **)&dd4), DD_OK);
    if (dd4) {
        DWORD t4 = 0, f4 = 0;
        DDSCAPS2 c4;
        memset(&c4, 0, sizeof c4);
        CHECKHR("v4_GetAvailableVidMem", IDirectDraw4_GetAvailableVidMem(dd4, &c4, &t4, &f4), DD_OK);
        CHECK("v4_vidmem", t4 == total && f4 > 0);
        IDirectDraw4_Release(dd4);
    }
    void *no = (void *)1;
    CHECKHR("QI_unknown_refused", IDirectDraw7_QueryInterface(dd, &IID_IDirect3D7_, &no), E_NOINTERFACE);
    CHECK("QI_unknown_null_out", no == NULL);

    /* reference counting: the interfaces share one count */
    ULONG r1 = IDirectDraw7_AddRef(dd);
    ULONG r2 = IDirectDraw7_Release(dd);
    CHECK("addref_release", r2 + 1 == r1);

    /* DirectDrawCreate returns IDirectDraw, convertible to IDirectDraw7 */
    LPDIRECTDRAW c1p = NULL;
    CHECKHR("DirectDrawCreate", DirectDrawCreate(NULL, &c1p, NULL), DD_OK);
    if (c1p) {
        LPDIRECTDRAW7 up = NULL;
        CHECKHR("DirectDrawCreate_QI_7", IDirectDraw_QueryInterface(c1p, &IID_IDirectDraw7, (void **)&up), DD_OK);
        if (up) {
            DWORD t = 0, f = 0;
            CHECKHR("created_v1_gives_vidmem", IDirectDraw7_GetAvailableVidMem(up, &sc, &t, &f), DD_OK);
            IDirectDraw7_Release(up);
        }
        CHECK("DirectDrawCreate_release", IDirectDraw_Release(c1p) == 0);
    }
    CHECKHR("DirectDrawCreate_bad_guid", DirectDrawCreate((GUID *)&IID_IDirectDraw, &c1p, NULL), DDERR_INVALIDDIRECTDRAWGUID);

    /* enumeration */
    CHECKHR("DirectDrawEnumerateA", DirectDrawEnumerateA(enum_cb, NULL), DD_OK);
    CHECK("enumerate_one_display", enum_count == 1);
    CHECKHR("DirectDrawEnumerateExA", DirectDrawEnumerateExA(enumex_cb, NULL, DDENUM_ATTACHEDSECONDARYDEVICES), DD_OK);
    CHECK("enumerate_ex_one_display", enumex_count == 1);

    /* the class through COM: uninitialized until Initialize */
    LPDIRECTDRAW7 com = NULL;
    hr = CoCreateInstance(&CLSID_DirectDraw7, NULL, CLSCTX_INPROC_SERVER, &IID_IDirectDraw7, (void **)&com);
    CHECKHR("CoCreateInstance_DirectDraw7", hr, S_OK);
    if (com) {
        DWORD t = 0, f = 0;
        CHECK("com_uninitialized", IDirectDraw7_GetAvailableVidMem(com, &sc, &t, &f) == DDERR_NOTINITIALIZED);
        CHECKHR("com_Initialize", IDirectDraw7_Initialize(com, NULL), DD_OK);
        CHECKHR("com_Initialize_again", IDirectDraw7_Initialize(com, NULL), DDERR_ALREADYINITIALIZED);
        CHECKHR("com_works_after_Initialize", IDirectDraw7_GetAvailableVidMem(com, &sc, &t, &f), DD_OK);
        IDirectDraw7_Release(com);
    }

    CHECK("Release", IDirectDraw7_Release(dd) == 0);
    printf("done fails=%d\n", fails);
    return fails != 0;
}
