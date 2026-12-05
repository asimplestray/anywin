/* D3D9 probe for DXVK: a Win32 window, a windowed Direct3D 9 device, a Gouraud triangle of pre-transformed
 * vertices, a textured quad (fixed function, point sampling of a 2x2 texture: sampled-image descriptors), each
 * read back from the render target (GetRenderTargetData) and checked, and Present.  The 32-bit D3D9 games are
 * the main use of DXVK on x86: the test (tests/d3d9_dxvk.sh) puts DXVK's unmodified d3d9.dll next to the exe
 * (bundled by anywin) so that the device is DXVK on the host's Vulkan driver, for x86-64 and for x86.
 *
 * D3D9_PROBE_NO_PRESENT=1: the display cannot present (a private Xvfb without DRI3): the Present results are not
 * checked, the rendering and read-back still are.  Prints "ok" / "FAIL" lines and a summary; exit 0 when every
 * check passes. */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int checks, failures;
#define CHECK(cond, ...)                                                                              \
    do {                                                                                              \
        checks++;                                                                                     \
        if (cond)                                                                                     \
            printf("ok   ");                                                                          \
        else {                                                                                        \
            failures++;                                                                               \
            printf("FAIL (line %d) ", __LINE__);                                                      \
        }                                                                                             \
        printf(__VA_ARGS__);                                                                          \
        printf("\n");                                                                                 \
    } while (0)

#define W 320
#define H 240

static IDirect3DDevice9 *dev;
static IDirect3DSurface9 *sysmem;
static const unsigned char *rb_bits;
static int rb_pitch;

typedef struct { float x, y, z, rhw; DWORD color; } VERT;
typedef struct { float x, y, z, rhw; float u, v; } TVERT;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }

static void pump(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
        DispatchMessageA(&msg);
}

/* the render target as 0xAARRGGBB words */
static int readback(void)
{
    IDirect3DSurface9 *rt = NULL;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(dev, 0, &rt)))
        return 0;
    HRESULT hr = IDirect3DDevice9_GetRenderTargetData(dev, rt, sysmem);
    IDirect3DSurface9_Release(rt);
    if (FAILED(hr))
        return 0;
    D3DLOCKED_RECT lr;
    if (FAILED(IDirect3DSurface9_LockRect(sysmem, &lr, NULL, D3DLOCK_READONLY)))
        return 0;
    rb_bits = lr.pBits;
    rb_pitch = lr.Pitch;
    return 1;
}
static DWORD px(int x, int y) { return *(const DWORD *)(rb_bits + y * rb_pitch + x * 4) & 0xffffff; }
static void done_readback(void) { IDirect3DSurface9_UnlockRect(sysmem); }
static int near_c(DWORD c, int r, int g, int b, int t)
{
    return abs((int)(c >> 16 & 0xff) - r) <= t && abs((int)(c >> 8 & 0xff) - g) <= t && abs((int)(c & 0xff) - b) <= t;
}

static void present_check(const char *what)
{
    HRESULT hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
    if (getenv("D3D9_PROBE_NO_PRESENT") && *getenv("D3D9_PROBE_NO_PRESENT") == '1')
        printf("skip %s: Present -> 0x%08lx (this display cannot present)\n", what, (unsigned long)hr);
    else
        CHECK(SUCCEEDED(hr), "%s: Present -> 0x%08lx", what, (unsigned long)hr);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "anywin_d3d9";
    RegisterClassA(&wc);
    RECT r = {0, 0, W, H};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowA("anywin_d3d9", "anywin d3d9 probe", WS_OVERLAPPEDWINDOW, 40, 40, r.right - r.left,
                              r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    ShowWindow(hwnd, SW_SHOW);
    pump();
    CHECK(hwnd != NULL, "CreateWindow");

    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    CHECK(d3d != NULL, "Direct3DCreate9");
    if (!d3d) {
        printf("d3d9_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    D3DADAPTER_IDENTIFIER9 id;
    memset(&id, 0, sizeof id);
    HRESULT hr = IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id);
    CHECK(SUCCEEDED(hr) && id.Description[0], "adapter: %s", id.Description);
    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof pp);
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = W;
    pp.BackBufferHeight = H;
    pp.BackBufferCount = 1;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp,
                                 &dev);
    CHECK(SUCCEEDED(hr) && dev, "CreateDevice -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr)) {
        printf("d3d9_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sysmem, NULL);
    CHECK(SUCCEEDED(hr), "system-memory surface for the read-back");

    /* ----- a Gouraud triangle of pre-transformed vertices */
    VERT tri[3] = {{160, 40, 0.5f, 1, 0xffff0000}, {260, 200, 0.5f, 1, 0xff00ff00}, {60, 200, 0.5f, 1, 0xff0000ff}};
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    hr = IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff000040, 1.0f, 0);
    CHECK(SUCCEEDED(hr), "Clear");
    hr = IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    hr |= IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(VERT));
    hr |= IDirect3DDevice9_EndScene(dev);
    CHECK(SUCCEEDED(hr), "BeginScene / DrawPrimitiveUP / EndScene");
    if (readback()) {
        printf("     pixels: corner %06lx top %06lx right %06lx left %06lx middle %06lx\n", (unsigned long)px(3, 3),
               (unsigned long)px(160, 56), (unsigned long)px(244, 192), (unsigned long)px(76, 192), (unsigned long)px(160, 150));
        CHECK(near_c(px(3, 3), 0, 0, 64, 2), "corner has the clear colour");
        CHECK((px(160, 56) >> 16 & 0xff) > 200 && (px(160, 56) >> 8 & 0xff) < 60, "top of the triangle is red");
        CHECK((px(244, 192) >> 8 & 0xff) > 150 && (px(244, 192) >> 16 & 0xff) < 100, "bottom right is green");
        CHECK((px(76, 192) & 0xff) > 150 && (px(76, 192) >> 16 & 0xff) < 100, "bottom left is blue");
        DWORD m = px(160, 150);
        CHECK((m >> 16 & 0xff) > 30 && (m >> 8 & 0xff) > 30 && (m & 0xff) > 30, "middle is a mix of the three");
        done_readback();
    } else
        CHECK(0, "read-back of the render target");
    present_check("triangle");

    /* ----- a textured quad: a 2x2 texture, point sampling, fixed function */
    IDirect3DTexture9 *tex = NULL;
    hr = IDirect3DDevice9_CreateTexture(dev, 2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, NULL);
    CHECK(SUCCEEDED(hr) && tex, "CreateTexture 2x2 -> 0x%08lx", (unsigned long)hr);
    if (tex) {
        D3DLOCKED_RECT lr;
        hr = IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0);
        if (SUCCEEDED(hr)) {
            DWORD *t0 = (DWORD *)lr.pBits, *t1 = (DWORD *)((char *)lr.pBits + lr.Pitch);
            t0[0] = 0xffff0000; /* red   green */
            t0[1] = 0xff00ff00; /* blue  white */
            t1[0] = 0xff0000ff;
            t1[1] = 0xffffffff;
            IDirect3DTexture9_UnlockRect(tex, 0);
        }
        CHECK(SUCCEEDED(hr), "LockRect / fill the texture");
        TVERT quad[4] = {{40, 40, 0.5f, 1, 0, 0}, {200, 40, 0.5f, 1, 1, 0}, {40, 200, 0.5f, 1, 0, 1}, {200, 200, 0.5f, 1, 1, 1}};
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
        IDirect3DDevice9_BeginScene(dev);
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TVERT));
        IDirect3DDevice9_EndScene(dev);
        CHECK(SUCCEEDED(hr), "textured quad drawn");
        if (readback()) {
            printf("     pixels: outside %06lx red %06lx green %06lx blue %06lx white %06lx\n", (unsigned long)px(10, 10),
                   (unsigned long)px(80, 80), (unsigned long)px(160, 80), (unsigned long)px(80, 160), (unsigned long)px(160, 160));
            CHECK(near_c(px(10, 10), 0, 0, 0, 2), "outside the quad is black");
            CHECK(near_c(px(80, 80), 255, 0, 0, 3), "texel (0,0) is red");
            CHECK(near_c(px(160, 80), 0, 255, 0, 3), "texel (1,0) is green");
            CHECK(near_c(px(80, 160), 0, 0, 255, 3), "texel (0,1) is blue");
            CHECK(near_c(px(160, 160), 255, 255, 255, 3), "texel (1,1) is white");
            done_readback();
        } else
            CHECK(0, "read-back of the render target");
        present_check("textured quad");
        IDirect3DDevice9_SetTexture(dev, 0, NULL);
        IDirect3DTexture9_Release(tex);
    }

    /* a few more frames, so the presenter and the worker threads run */
    for (int i = 0; i < 20; i++) {
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff102030, 1.0f, 0);
        IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
        pump();
    }
    printf("d3d9_probe: %d checks, %d failures\n", checks, failures);
    /* keep the window showing the last frame until the test has looked at it (d3d9_stop, or 20 s) */
    printf("presenting\n");
    for (DWORD t = GetTickCount(); GetTickCount() - t < 20000;) {
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff102030, 1.0f, 0);
        IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
        pump();
        if (GetFileAttributesA("d3d9_stop") != INVALID_FILE_ATTRIBUTES)
            break;
        Sleep(10);
    }
    IDirect3DSurface9_Release(sysmem);
    IDirect3DDevice9_Release(dev);
    IDirect3D9_Release(d3d);
    DestroyWindow(hwnd);
    return failures ? 1 : 0;
}
