/* opengl32 namespace: the wgl* exports, the GDI32 pixel-format functions and SwapBuffers, on top of GLX.
 *
 * Win32 side only: pixel formats, contexts, HWND <-> GL drawable bookkeeping.  The Xlib / GLX calls are in
 * gl_glue.c (dlopen of libX11 / libGL, own Xlib connection).  The OpenGL functions themselves are the
 * generated ms_abi thunks in opengl32_thunks.c (tools/gen_gl_thunks.py).
 *
 * Every HWND that gets a pixel format owns an X child window (created with the GLX visual of the chosen
 * FBConfig) covering its client area inside the top-level window's X window; aw_gl_sync() keeps it in step
 * with moves, resizes and show / hide, aw_gl_window_free() removes it.  With no libGL, no Xlib or in a static
 * executable every entry point fails cleanly (NULL / FALSE / 0 plus a last error). */
#include "user32_int.h"
#include "gl_glue.h"
#include <pthread.h>

typedef void *HGLRC;

#define AW_ERR_INVALID_PARAMETER_ 87
#define AW_ERR_INVALID_HANDLE_ 6
#define GLERR_BUSY 170
#define GLERR_NOT_SUPPORTED 50
#define GLERR_CALL_NOT_IMPL 120
#define GLERR_INVALID_PIXEL_FORMAT 2000
#define GLERR_NO_SYSTEM_RESOURCES 1450
#define GLERR_INVALID_VERSION_ARB 0x2095
#define GLERR_INVALID_PROFILE_ARB 0x2096

/* ------------------------------------------------------------------ per-HWND GL drawables */
struct glwin {
    struct glwin *next;
    HWND hwnd;
    int pf;
    glue_win *gw;
};
static struct glwin *g_wins;
static int g_nwins;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static struct glwin *win_find_l(HWND h)
{
    for (struct glwin *g = g_wins; g; g = g->next)
        if (g->hwnd == h)
            return g;
    return NULL;
}

static HWND dc_hwnd(HDC hdc)
{
    if (!hdc || !gdi_is_window_dc(hdc))
        return NULL;
    return gdi_dc_window(hdc);
}

/* GLX draws into an X child window of an X parent, so a GL drawable exists only where there is an X
 * display.  plat_root_visual() is 0 exactly when the active backend has none (gui.h): on Wayland
 * `aw_win.xwin` is an opaque index into the backend's surface table, not an X id, so handing it to
 * Xlib would address whatever X resource owns that number -- an unrelated client's window, or nothing.
 * Both the drawable and the context are refused in that case, which is the same clean refusal
 * plat_child_create() gives Vulkan; a program that needs GL runs with ANYWIN_BACKEND=x11. */
static int gl_have_x(void)
{
    return plat_root_visual() != 0;
}

/* X geometry of a window's GL child: parent X window, position inside it, size, visibility */
static int win_geom(HWND h, unsigned long *parent, int *x, int *y, int *w, int *hh, int *vis)
{
    aw_win *aw = aw_win_from_hwnd(h);
    if (!aw || aw->destroyed || aw->is_message)
        return 0;
    if (!gl_have_x())
        return 0;
    aw_win *top = aw_top_ancestor(aw);
    if (!top || !top->xwin)
        return 0;
    aw_win_client_origin(aw, x, y);
    *w = aw->client.right - aw->client.left;
    *hh = aw->client.bottom - aw->client.top;
    *parent = top->xwin;
    /* a minimized window keeps its GL surface mapped: the window manager hides the top-level X
     * window, and the surface is in place again as soon as the window is restored */
    *vis = aw_is_visible(aw);
    return 1;
}

/* creates the GL child window for g if possible (nothing is held while talking to X) */
static glue_win *ensure_gw(HWND h)
{
    pthread_mutex_lock(&g_mu);
    struct glwin *g = win_find_l(h);
    if (!g || !g->pf) {
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    glue_win *gw = g->gw;
    int pf = g->pf;
    pthread_mutex_unlock(&g_mu);
    if (gw)
        return gw;
    unsigned long parent;
    int x, y, w, hh, vis;
    if (!win_geom(h, &parent, &x, &y, &w, &hh, &vis))
        return NULL;
    /* the runtime's wire connection created the parent: make sure the server has processed it before
     * the Xlib connection refers to it */
    int px, py;
    plat_window_get_pos((uint32_t)parent, &px, &py);
    gw = glue_win_create(parent, pf, x, y, w, hh, vis);
    if (!gw)
        return NULL;
    pthread_mutex_lock(&g_mu);
    g = win_find_l(h);
    if (!g || g->gw) {
        glue_win *cur = g ? g->gw : NULL;
        pthread_mutex_unlock(&g_mu);
        glue_win_destroy(gw);
        return cur;
    }
    g->gw = gw;
    pthread_mutex_unlock(&g_mu);
    return gw;
}

/* hooks called by user32 (geometry changes, show/hide, window destruction) */
void aw_gl_sync(HWND any)
{
    (void)any;
    if (!g_nwins)
        return;
    pthread_mutex_lock(&g_mu);
    for (struct glwin *g = g_wins; g; g = g->next) {
        unsigned long parent;
        int x, y, w, hh, vis;
        if (g->gw && win_geom(g->hwnd, &parent, &x, &y, &w, &hh, &vis))
            glue_win_move(g->gw, x, y, w, hh, vis);
    }
    pthread_mutex_unlock(&g_mu);
}

void aw_gl_window_free(HWND h)
{
    if (!g_nwins)
        return;
    pthread_mutex_lock(&g_mu);
    struct glwin **pp = &g_wins;
    while (*pp && (*pp)->hwnd != h)
        pp = &(*pp)->next;
    struct glwin *g = *pp;
    if (g) {
        *pp = g->next;
        g_nwins--;
    }
    pthread_mutex_unlock(&g_mu);
    if (g) {
        glue_win_destroy(g->gw);
        free(g);
    }
}

/* ------------------------------------------------------------------ pixel formats */
typedef struct {
    WORD nSize, nVersion;
    DWORD dwFlags;
    BYTE iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift, cAlphaBits,
        cAlphaShift, cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits, cDepthBits,
        cStencilBits, cAuxBuffers, iLayerType, bReserved;
    DWORD dwLayerMask, dwVisibleMask, dwDamageMask;
} PFD;

#define PFD_DOUBLEBUFFER 0x1
#define PFD_STEREO 0x2
#define PFD_DRAW_TO_WINDOW 0x4
#define PFD_SUPPORT_OPENGL 0x20
#define PFD_DOUBLEBUFFER_DONTCARE 0x40000000
#define PFD_STEREO_DONTCARE 0x80000000u
#define PFD_DEPTH_DONTCARE 0x20000000

static int color_bits(const glue_pf *p)
{
    int b = p->r + p->g + p->b;
    return b == 24 ? 32 : b; /* as Windows drivers report a 32-bit surface */
}

static void pf_describe(const glue_pf *p, PFD *d)
{
    memset(d, 0, sizeof *d);
    d->nSize = sizeof *d;
    d->nVersion = 1;
    d->dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | (p->dbl ? PFD_DOUBLEBUFFER : 0) | (p->stereo ? PFD_STEREO : 0);
    d->iPixelType = 0; /* PFD_TYPE_RGBA */
    d->cColorBits = (BYTE)color_bits(p);
    d->cRedBits = (BYTE)p->r; d->cRedShift = 16;
    d->cGreenBits = (BYTE)p->g; d->cGreenShift = 8;
    d->cBlueBits = (BYTE)p->b; d->cBlueShift = 0;
    d->cAlphaBits = (BYTE)p->a; d->cAlphaShift = p->a ? 24 : 0;
    d->cAccumBits = (BYTE)p->accum;
    d->cAccumRedBits = (BYTE)p->accum_r; d->cAccumGreenBits = (BYTE)p->accum_g;
    d->cAccumBlueBits = (BYTE)p->accum_b; d->cAccumAlphaBits = (BYTE)p->accum_a;
    d->cDepthBits = (BYTE)p->depth;
    d->cStencilBits = (BYTE)p->stencil;
    d->cAuxBuffers = (BYTE)p->aux;
    d->iLayerType = 0; /* PFD_MAIN_PLANE */
}

API(gdi32, int, DescribePixelFormat, (HDC hdc, int fmt, UINT bytes, PFD *pfd))
{
    int n = glue_npf();
    if (!n) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return 0;
    }
    (void)hdc;
    if (!pfd)
        return n;
    if (fmt < 1 || fmt > n || bytes < sizeof(PFD)) {
        aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
        return 0;
    }
    pf_describe(glue_pf_get(fmt), pfd);
    return n;
}

/* the format whose properties are closest to the request (ChoosePixelFormat semantics) */
API(gdi32, int, ChoosePixelFormat, (HDC hdc, const PFD *want))
{
    (void)hdc;
    int n = glue_npf();
    if (!n || !want) {
        aw_set_last_error(n ? AW_ERR_INVALID_PARAMETER_ : GLERR_NOT_SUPPORTED);
        return 0;
    }
    int best = 0;
    long best_cost = 0;
    for (int i = 1; i <= n; i++) {
        PFD d;
        pf_describe(glue_pf_get(i), &d);
        long cost = 0;
        if (!(want->dwFlags & PFD_DOUBLEBUFFER_DONTCARE) && !!(want->dwFlags & PFD_DOUBLEBUFFER) != !!(d.dwFlags & PFD_DOUBLEBUFFER))
            cost += 1000000;
        if (!(want->dwFlags & PFD_STEREO_DONTCARE) && !!(want->dwFlags & PFD_STEREO) != !!(d.dwFlags & PFD_STEREO))
            cost += 1000000;
        if (want->iPixelType != d.iPixelType)
            cost += 10000000;
        if (want->cColorBits > d.cColorBits)
            cost += 100000 * (want->cColorBits - d.cColorBits);
        else if (want->cColorBits)
            cost += 10 * (d.cColorBits - want->cColorBits);
        if (want->cAlphaBits > d.cAlphaBits)
            cost += 10000 * (want->cAlphaBits - d.cAlphaBits);
        else
            cost += 2 * (d.cAlphaBits - want->cAlphaBits);
        if (!(want->dwFlags & PFD_DEPTH_DONTCARE)) {
            if (want->cDepthBits > d.cDepthBits)
                cost += 50000 * (want->cDepthBits - d.cDepthBits);
            else
                cost += 3 * (d.cDepthBits - want->cDepthBits);
        }
        if (want->cStencilBits > d.cStencilBits)
            cost += 50000 * (want->cStencilBits - d.cStencilBits);
        else
            cost += 3 * (d.cStencilBits - want->cStencilBits);
        if (want->cAccumBits > d.cAccumBits)
            cost += 20000 * (want->cAccumBits - d.cAccumBits);
        else
            cost += d.cAccumBits - want->cAccumBits;
        if (want->cAuxBuffers > d.cAuxBuffers)
            cost += 20000 * (want->cAuxBuffers - d.cAuxBuffers);
        if (!best || cost < best_cost) {
            best = i;
            best_cost = cost;
        }
    }
    return best;
}

API(gdi32, BOOL, SetPixelFormat, (HDC hdc, int fmt, const PFD *pfd))
{
    (void)pfd;
    if (!gl_have_x()) {
        /* A pixel format is a promise that this window can be drawn through GL, which needs an X
         * drawable.  On Wayland there is none, so refuse here as well: a program that ignores the
         * context failure must not be left believing the window is set up for GL. */
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return FALSE;
    }
    int n = glue_npf();
    if (!n) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return FALSE;
    }
    HWND h = dc_hwnd(hdc);
    if (!h) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return FALSE;
    }
    if (fmt < 1 || fmt > n) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    pthread_mutex_lock(&g_mu);
    struct glwin *g = win_find_l(h);
    if (g && g->pf) {
        int same = g->pf == fmt; /* a window takes one pixel format; repeating it is harmless */
        pthread_mutex_unlock(&g_mu);
        if (!same)
            aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return same ? TRUE : FALSE;
    }
    if (!g) {
        g = calloc(1, sizeof *g);
        g->hwnd = h;
        g->next = g_wins;
        g_wins = g;
        g_nwins++;
    }
    g->pf = fmt;
    pthread_mutex_unlock(&g_mu);
    ensure_gw(h); /* may fail now (no X window yet); retried when the drawable is first used */
    return TRUE;
}

API(gdi32, int, GetPixelFormat, (HDC hdc))
{
    HWND h = dc_hwnd(hdc);
    int pf = 0;
    if (h) {
        pthread_mutex_lock(&g_mu);
        struct glwin *g = win_find_l(h);
        pf = g ? g->pf : 0;
        pthread_mutex_unlock(&g_mu);
    }
    if (!pf)
        aw_set_last_error(h ? 0 : AW_ERR_INVALID_HANDLE_);
    return pf;
}

API(gdi32, BOOL, SwapBuffers, (HDC hdc))
{
    HWND h = dc_hwnd(hdc);
    if (!h) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return FALSE;
    }
    glue_win *gw = ensure_gw(h);
    if (!gw) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    glue_swap(gw);
    return TRUE;
}

ALIAS(opengl32, wglChoosePixelFormat, __aw_gdi32_ChoosePixelFormat);
ALIAS(opengl32, wglDescribePixelFormat, __aw_gdi32_DescribePixelFormat);
ALIAS(opengl32, wglGetPixelFormat, __aw_gdi32_GetPixelFormat);
ALIAS(opengl32, wglSetPixelFormat, __aw_gdi32_SetPixelFormat);
ALIAS(opengl32, wglSwapBuffers, __aw_gdi32_SwapBuffers);

/* ---- WGL_ARB_pixel_format attributes ---- */
#define WGL_NUMBER_PIXEL_FORMATS_ARB 0x2000
#define WGL_DRAW_TO_WINDOW_ARB 0x2001
#define WGL_DRAW_TO_BITMAP_ARB 0x2002
#define WGL_ACCELERATION_ARB 0x2003
#define WGL_NEED_PALETTE_ARB 0x2004
#define WGL_NEED_SYSTEM_PALETTE_ARB 0x2005
#define WGL_SWAP_LAYER_BUFFERS_ARB 0x2006
#define WGL_SWAP_METHOD_ARB 0x2007
#define WGL_NUMBER_OVERLAYS_ARB 0x2008
#define WGL_NUMBER_UNDERLAYS_ARB 0x2009
#define WGL_TRANSPARENT_ARB 0x200A
#define WGL_SHARE_DEPTH_ARB 0x200C
#define WGL_SHARE_STENCIL_ARB 0x200D
#define WGL_SHARE_ACCUM_ARB 0x200E
#define WGL_SUPPORT_GDI_ARB 0x200F
#define WGL_SUPPORT_OPENGL_ARB 0x2010
#define WGL_DOUBLE_BUFFER_ARB 0x2011
#define WGL_STEREO_ARB 0x2012
#define WGL_PIXEL_TYPE_ARB 0x2013
#define WGL_COLOR_BITS_ARB 0x2014
#define WGL_RED_BITS_ARB 0x2015
#define WGL_RED_SHIFT_ARB 0x2016
#define WGL_GREEN_BITS_ARB 0x2017
#define WGL_GREEN_SHIFT_ARB 0x2018
#define WGL_BLUE_BITS_ARB 0x2019
#define WGL_BLUE_SHIFT_ARB 0x201A
#define WGL_ALPHA_BITS_ARB 0x201B
#define WGL_ALPHA_SHIFT_ARB 0x201C
#define WGL_ACCUM_BITS_ARB 0x201D
#define WGL_ACCUM_RED_BITS_ARB 0x201E
#define WGL_ACCUM_GREEN_BITS_ARB 0x201F
#define WGL_ACCUM_BLUE_BITS_ARB 0x2020
#define WGL_ACCUM_ALPHA_BITS_ARB 0x2021
#define WGL_DEPTH_BITS_ARB 0x2022
#define WGL_STENCIL_BITS_ARB 0x2023
#define WGL_AUX_BUFFERS_ARB 0x2024
#define WGL_FULL_ACCELERATION_ARB 0x2027
#define WGL_SWAP_UNDEFINED_ARB 0x202A
#define WGL_TYPE_RGBA_ARB 0x202B
#define WGL_DRAW_TO_PBUFFER_ARB 0x202D
#define WGL_MAX_PBUFFER_PIXELS_ARB 0x202E
#define WGL_MAX_PBUFFER_WIDTH_ARB 0x202F
#define WGL_MAX_PBUFFER_HEIGHT_ARB 0x2030
#define WGL_TRANSPARENT_RED_VALUE_ARB 0x2037
#define WGL_TRANSPARENT_GREEN_VALUE_ARB 0x2038
#define WGL_TRANSPARENT_BLUE_VALUE_ARB 0x2039
#define WGL_TRANSPARENT_ALPHA_VALUE_ARB 0x203A
#define WGL_TRANSPARENT_INDEX_VALUE_ARB 0x203B
#define WGL_SAMPLE_BUFFERS_ARB 0x2041
#define WGL_SAMPLES_ARB 0x2042
#define WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB 0x20A9

enum { M_EXACT, M_MIN };

/* value of an attribute for a format; *kind tells how a request for it is matched; returns 0 if unknown */
static int pf_attr(int fmt, int attr, int *val, int *kind)
{
    const glue_pf *p = glue_pf_get(fmt);
    int v = 0, k = M_EXACT;
    switch (attr) {
    case WGL_NUMBER_PIXEL_FORMATS_ARB: v = glue_npf(); break;
    case WGL_DRAW_TO_WINDOW_ARB: v = 1; break;
    case WGL_SUPPORT_OPENGL_ARB: v = 1; break;
    case WGL_ACCELERATION_ARB: v = WGL_FULL_ACCELERATION_ARB; break;
    case WGL_SWAP_METHOD_ARB: v = WGL_SWAP_UNDEFINED_ARB; break;
    case WGL_PIXEL_TYPE_ARB: v = WGL_TYPE_RGBA_ARB; break;
    case WGL_DRAW_TO_BITMAP_ARB: case WGL_NEED_PALETTE_ARB: case WGL_NEED_SYSTEM_PALETTE_ARB:
    case WGL_SWAP_LAYER_BUFFERS_ARB: case WGL_NUMBER_OVERLAYS_ARB: case WGL_NUMBER_UNDERLAYS_ARB:
    case WGL_TRANSPARENT_ARB: case WGL_SHARE_DEPTH_ARB: case WGL_SHARE_STENCIL_ARB: case WGL_SHARE_ACCUM_ARB:
    case WGL_SUPPORT_GDI_ARB: case WGL_DRAW_TO_PBUFFER_ARB: case WGL_MAX_PBUFFER_PIXELS_ARB:
    case WGL_MAX_PBUFFER_WIDTH_ARB: case WGL_MAX_PBUFFER_HEIGHT_ARB: case WGL_TRANSPARENT_RED_VALUE_ARB:
    case WGL_TRANSPARENT_GREEN_VALUE_ARB: case WGL_TRANSPARENT_BLUE_VALUE_ARB:
    case WGL_TRANSPARENT_ALPHA_VALUE_ARB: case WGL_TRANSPARENT_INDEX_VALUE_ARB:
        v = 0;
        break;
    case WGL_DOUBLE_BUFFER_ARB: v = p ? p->dbl : 0; break;
    case WGL_STEREO_ARB: v = p ? p->stereo : 0; break;
    case WGL_FRAMEBUFFER_SRGB_CAPABLE_ARB: v = p ? p->srgb : 0; break;
    case WGL_COLOR_BITS_ARB: v = p ? color_bits(p) : 0; k = M_MIN; break;
    case WGL_RED_BITS_ARB: v = p ? p->r : 0; k = M_MIN; break;
    case WGL_GREEN_BITS_ARB: v = p ? p->g : 0; k = M_MIN; break;
    case WGL_BLUE_BITS_ARB: v = p ? p->b : 0; k = M_MIN; break;
    case WGL_ALPHA_BITS_ARB: v = p ? p->a : 0; k = M_MIN; break;
    case WGL_RED_SHIFT_ARB: v = 16; break;
    case WGL_GREEN_SHIFT_ARB: v = 8; break;
    case WGL_BLUE_SHIFT_ARB: v = 0; break;
    case WGL_ALPHA_SHIFT_ARB: v = p && p->a ? 24 : 0; break;
    case WGL_ACCUM_BITS_ARB: v = p ? p->accum : 0; k = M_MIN; break;
    case WGL_ACCUM_RED_BITS_ARB: v = p ? p->accum_r : 0; k = M_MIN; break;
    case WGL_ACCUM_GREEN_BITS_ARB: v = p ? p->accum_g : 0; k = M_MIN; break;
    case WGL_ACCUM_BLUE_BITS_ARB: v = p ? p->accum_b : 0; k = M_MIN; break;
    case WGL_ACCUM_ALPHA_BITS_ARB: v = p ? p->accum_a : 0; k = M_MIN; break;
    case WGL_DEPTH_BITS_ARB: v = p ? p->depth : 0; k = M_MIN; break;
    case WGL_STENCIL_BITS_ARB: v = p ? p->stencil : 0; k = M_MIN; break;
    case WGL_AUX_BUFFERS_ARB: v = p ? p->aux : 0; k = M_MIN; break;
    case WGL_SAMPLE_BUFFERS_ARB: v = p ? p->sbufs : 0; k = M_MIN; break;
    case WGL_SAMPLES_ARB: v = p ? p->samples : 0; k = M_MIN; break;
    default: return 0;
    }
    *val = v;
    *kind = k;
    return 1;
}

static BOOL attrib_query(int fmt, int layer, UINT n, const int *attrs, int *out)
{
    int total = glue_npf();
    if (!total) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return FALSE;
    }
    if (layer != 0 || !attrs || !out) {
        aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
        return FALSE;
    }
    for (UINT i = 0; i < n; i++) {
        int v, k;
        if (attrs[i] != WGL_NUMBER_PIXEL_FORMATS_ARB && (fmt < 1 || fmt > total)) {
            aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
            return FALSE;
        }
        if (!pf_attr(fmt, attrs[i], &v, &k)) {
            aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
            return FALSE;
        }
        out[i] = v;
    }
    return TRUE;
}

API(opengl32, BOOL, wglGetPixelFormatAttribivARB, (HDC hdc, int fmt, int layer, UINT n, const int *attrs, int *vals))
{
    (void)hdc;
    return attrib_query(fmt, layer, n, attrs, vals);
}

API(opengl32, BOOL, wglGetPixelFormatAttribfvARB, (HDC hdc, int fmt, int layer, UINT n, const int *attrs, float *vals))
{
    (void)hdc;
    int tmp[64];
    if (n > 64) {
        aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
        return FALSE;
    }
    if (!attrib_query(fmt, layer, n, attrs, tmp))
        return FALSE;
    for (UINT i = 0; i < n; i++)
        vals[i] = (float)tmp[i];
    return TRUE;
}

struct choose_req {
    int attr, want, kind;
};

static int choose_cmp_nreq;
static const struct choose_req *choose_cmp_req;
static int choose_cmp(const void *pa, const void *pb)
{
    int a = *(const int *)pa, b = *(const int *)pb;
    const glue_pf *x = glue_pf_get(a), *y = glue_pf_get(b);
    int cb[2] = {0, 0}, dp[2] = {0, 0}, st[2] = {0, 0}, sm[2] = {0, 0};
    int want_color = 0;
    for (int i = 0; i < choose_cmp_nreq; i++) {
        int at = choose_cmp_req[i].attr, w = choose_cmp_req[i].want;
        if (w > 0 && (at == WGL_RED_BITS_ARB || at == WGL_GREEN_BITS_ARB || at == WGL_BLUE_BITS_ARB ||
                      at == WGL_ALPHA_BITS_ARB || at == WGL_COLOR_BITS_ARB))
            want_color = 1;
    }
    const glue_pf *pp[2] = {x, y};
    for (int k = 0; k < 2; k++) {
        cb[k] = want_color ? pp[k]->r + pp[k]->g + pp[k]->b + pp[k]->a : 0;
        dp[k] = pp[k]->depth;
        st[k] = pp[k]->stencil;
        sm[k] = pp[k]->samples;
    }
    if (cb[0] != cb[1]) return cb[0] > cb[1] ? -1 : 1;
    if (dp[0] != dp[1]) return dp[0] < dp[1] ? -1 : 1;
    if (st[0] != st[1]) return st[0] < st[1] ? -1 : 1;
    if (sm[0] != sm[1]) return sm[0] < sm[1] ? -1 : 1;
    return a - b;
}

API(opengl32, BOOL, wglChoosePixelFormatARB,
    (HDC hdc, const int *iattr, const float *fattr, UINT maxfmt, int *fmts, UINT *nfmts))
{
    (void)hdc;
    int total = glue_npf();
    if (!total) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return FALSE;
    }
    if (!fmts || !nfmts) {
        aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
        return FALSE;
    }
    struct choose_req req[128];
    int nreq = 0;
    for (int pass = 0; pass < 2; pass++) {
        const int *ia = pass == 0 ? iattr : NULL;
        const float *fa = pass == 1 ? fattr : NULL;
        for (int i = 0; (ia && ia[i]) || (fa && fa[i] != 0.0f); i += 2) {
            int at = ia ? ia[i] : (int)fa[i];
            int want = ia ? ia[i + 1] : (int)fa[i + 1];
            int v, k;
            if (!pf_attr(1, at, &v, &k) || at == WGL_NUMBER_PIXEL_FORMATS_ARB || nreq >= 128) {
                aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
                *nfmts = 0;
                return FALSE;
            }
            req[nreq].attr = at;
            req[nreq].want = want;
            req[nreq].kind = k;
            nreq++;
        }
    }
    int *match = malloc((size_t)total * sizeof(int));
    int nm = 0;
    for (int f = 1; f <= total; f++) {
        int ok = 1;
        for (int i = 0; i < nreq && ok; i++) {
            int v, k;
            pf_attr(f, req[i].attr, &v, &k);
            ok = req[i].kind == M_EXACT ? v == req[i].want : v >= req[i].want;
        }
        if (ok)
            match[nm++] = f;
    }
    choose_cmp_req = req;
    choose_cmp_nreq = nreq;
    qsort(match, (size_t)nm, sizeof(int), choose_cmp); /* single-threaded use per call is the norm; req is static data */
    UINT out = 0;
    for (int i = 0; i < nm && out < maxfmt; i++)
        fmts[out++] = match[i];
    *nfmts = out;
    free(match);
    return TRUE;
}

/* ------------------------------------------------------------------ contexts */
struct dbgslot {
    void *cb, *param;
    void *amd_cb, *amd_param;
};

struct wglctx {
    struct wglctx *next;
    glue_ctx *g;
    int pf;
    struct dbgslot dbg;
};
static struct wglctx *g_ctxs;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static __thread struct wglctx *tl_ctx;
static __thread HDC tl_dc;
static struct dbgslot g_dbg_noctx;

static struct wglctx *ctx_valid(HGLRC c)
{
    pthread_mutex_lock(&g_cmu);
    struct wglctx *x = g_ctxs;
    while (x && x != c)
        x = x->next;
    pthread_mutex_unlock(&g_cmu);
    return x;
}

static void ctx_register(struct wglctx *x)
{
    pthread_mutex_lock(&g_cmu);
    x->next = g_ctxs;
    g_ctxs = x;
    pthread_mutex_unlock(&g_cmu);
}

static int hdc_pixel_format(HDC hdc, HWND *hout)
{
    HWND h = dc_hwnd(hdc);
    int pf = 0;
    if (h) {
        pthread_mutex_lock(&g_mu);
        struct glwin *g = win_find_l(h);
        pf = g ? g->pf : 0;
        pthread_mutex_unlock(&g_mu);
    }
    if (hout)
        *hout = h;
    return pf;
}

static HGLRC create_context(HDC hdc, struct wglctx *share, const int *glx_attribs)
{
    if (!gl_have_x()) {
        /* No X display: there is no GLX drawable to bind the context to. */
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return NULL;
    }
    if (!glue_init()) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return NULL;
    }
    HWND h;
    int pf = hdc_pixel_format(hdc, &h);
    if (!h) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return NULL;
    }
    if (!pf) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return NULL;
    }
    glue_ctx *g = glue_ctx_create(pf, share ? share->g : NULL, glx_attribs);
    if (!g) {
        aw_set_last_error(glx_attribs ? GLERR_INVALID_VERSION_ARB : GLERR_NO_SYSTEM_RESOURCES);
        return NULL;
    }
    struct wglctx *x = calloc(1, sizeof *x);
    x->g = g;
    x->pf = pf;
    ctx_register(x);
    return x;
}

API(opengl32, HGLRC, wglCreateContext, (HDC hdc)) { return create_context(hdc, NULL, NULL); }

API(opengl32, HGLRC, wglCreateLayerContext, (HDC hdc, int layer))
{
    if (layer != 0) {
        aw_set_last_error(GLERR_CALL_NOT_IMPL);
        return NULL;
    }
    return create_context(hdc, NULL, NULL);
}

#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_LAYER_PLANE_ARB 0x2093
#define WGL_CONTEXT_FLAGS_ARB 0x2094
#define WGL_CONTEXT_RELEASE_BEHAVIOR_ARB 0x2097
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_OPENGL_NO_ERROR_ARB 0x31B3
#define WGL_CONTEXT_RESET_NOTIFICATION_STRATEGY_ARB 0x8256

API(opengl32, HGLRC, wglCreateContextAttribsARB, (HDC hdc, HGLRC hshare, const int *attribs))
{
    if (!glue_init() || !glue_can_create_attribs()) {
        aw_set_last_error(GLERR_NOT_SUPPORTED);
        return NULL;
    }
    struct wglctx *share = NULL;
    if (hshare && !(share = ctx_valid(hshare))) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return NULL;
    }
    int out[64];
    int n = 0;
    for (int i = 0; attribs && attribs[i]; i += 2) {
        int a = attribs[i], v = attribs[i + 1];
        if (n > 56) {
            aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
            return NULL;
        }
        switch (a) {
        case WGL_CONTEXT_LAYER_PLANE_ARB:
            if (v != 0) {
                aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
                return NULL;
            }
            continue;
        case WGL_CONTEXT_MAJOR_VERSION_ARB: case WGL_CONTEXT_MINOR_VERSION_ARB: case WGL_CONTEXT_FLAGS_ARB:
        case WGL_CONTEXT_RESET_NOTIFICATION_STRATEGY_ARB: case WGL_CONTEXT_RELEASE_BEHAVIOR_ARB:
        case WGL_CONTEXT_OPENGL_NO_ERROR_ARB:
            break; /* same numeric values as the GLX_CONTEXT_* tokens */
        case WGL_CONTEXT_PROFILE_MASK_ARB:
            if (v & ~7) {
                aw_set_last_error(GLERR_INVALID_PROFILE_ARB);
                return NULL;
            }
            break;
        default:
            aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
            return NULL;
        }
        out[n++] = a;
        out[n++] = v;
    }
    out[n] = 0;
    out[n + 1] = 0;
    return create_context(hdc, share, out);
}

API(opengl32, BOOL, wglDeleteContext, (HGLRC c))
{
    struct wglctx *x = ctx_valid(c);
    if (!x) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return FALSE;
    }
    if (tl_ctx == x) {
        glue_make_current(NULL, NULL, x->g);
        tl_ctx = NULL;
        tl_dc = NULL;
    }
    if (glue_ctx_busy(x->g)) {
        aw_set_last_error(GLERR_BUSY);
        return FALSE;
    }
    pthread_mutex_lock(&g_cmu);
    struct wglctx **pp = &g_ctxs;
    while (*pp && *pp != x)
        pp = &(*pp)->next;
    if (*pp)
        *pp = x->next;
    pthread_mutex_unlock(&g_cmu);
    glue_ctx_destroy(x->g);
    free(x);
    return TRUE;
}

API(opengl32, BOOL, wglMakeCurrent, (HDC hdc, HGLRC c))
{
    if (!c) {
        if (tl_ctx) {
            glue_make_current(NULL, NULL, tl_ctx->g);
            tl_ctx = NULL;
            tl_dc = NULL;
        }
        return TRUE;
    }
    struct wglctx *x = ctx_valid(c);
    HWND h;
    int pf = hdc_pixel_format(hdc, &h);
    if (!x || !h) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return FALSE;
    }
    if (!pf) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    glue_win *gw = ensure_gw(h);
    if (!gw) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    if (!glue_make_current(gw, x->g, tl_ctx ? tl_ctx->g : NULL)) {
        aw_set_last_error(glue_ctx_busy(x->g) && tl_ctx != x ? GLERR_BUSY : GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    tl_ctx = x;
    tl_dc = hdc;
    return TRUE;
}

API(opengl32, HGLRC, wglGetCurrentContext, (void)) { return tl_ctx; }
API(opengl32, HDC, wglGetCurrentDC, (void)) { return tl_ctx ? tl_dc : NULL; }

API(opengl32, BOOL, wglShareLists, (HGLRC a, HGLRC b))
{
    struct wglctx *xa = ctx_valid(a), *xb = ctx_valid(b);
    if (!xa || !xb) {
        aw_set_last_error(AW_ERR_INVALID_HANDLE_);
        return FALSE;
    }
    if (!glue_ctx_reshare(xb->g, xa->g)) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    return TRUE;
}

API(opengl32, BOOL, wglCopyContext, (HGLRC a, HGLRC b, UINT mask))
{
    (void)a; (void)b; (void)mask;
    aw_set_last_error(GLERR_CALL_NOT_IMPL);
    return FALSE;
}

API(opengl32, BOOL, wglDescribeLayerPlane, (HDC hdc, int fmt, int layer, UINT n, void *lpd))
{
    (void)hdc; (void)fmt; (void)layer; (void)n; (void)lpd;
    aw_set_last_error(GLERR_CALL_NOT_IMPL);
    return FALSE;
}
API(opengl32, int, wglSetLayerPaletteEntries, (HDC hdc, int layer, int start, int n, const COLORREF *c))
{
    (void)hdc; (void)layer; (void)start; (void)n; (void)c;
    return 0;
}
API(opengl32, int, wglGetLayerPaletteEntries, (HDC hdc, int layer, int start, int n, COLORREF *c))
{
    (void)hdc; (void)layer; (void)start; (void)n; (void)c;
    return 0;
}
API(opengl32, BOOL, wglRealizeLayerPalette, (HDC hdc, int layer, BOOL realize))
{
    (void)hdc; (void)layer; (void)realize;
    return FALSE;
}
API(opengl32, BOOL, wglSwapLayerBuffers, (HDC hdc, UINT planes))
{
    if (planes & ~1u) { /* WGL_SWAP_MAIN_PLANE only */
        aw_set_last_error(GLERR_CALL_NOT_IMPL);
        return FALSE;
    }
    return __aw_gdi32_SwapBuffers(hdc);
}
API(opengl32, DWORD, wglSwapMultipleBuffers, (UINT n, const void *wglswap))
{
    (void)n; (void)wglswap;
    return 0;
}
API(opengl32, BOOL, wglUseFontBitmapsA, (HDC hdc, DWORD first, DWORD count, DWORD base))
{
    (void)hdc; (void)first; (void)count; (void)base;
    aw_set_last_error(GLERR_CALL_NOT_IMPL);
    return FALSE;
}
ALIAS(opengl32, wglUseFontBitmapsW, __aw_opengl32_wglUseFontBitmapsA);
API(opengl32, BOOL, wglUseFontOutlinesA, (HDC hdc, DWORD first, DWORD count, DWORD base, float dev, float ext, int fmt, void *gmf))
{
    (void)hdc; (void)first; (void)count; (void)base; (void)dev; (void)ext; (void)fmt; (void)gmf;
    aw_set_last_error(GLERR_CALL_NOT_IMPL);
    return FALSE;
}
ALIAS(opengl32, wglUseFontOutlinesW, __aw_opengl32_wglUseFontOutlinesA);

/* ------------------------------------------------------------------ swap control, extensions string */
API(opengl32, BOOL, wglSwapIntervalEXT, (int interval))
{
    if (!tl_ctx) {
        aw_set_last_error(GLERR_INVALID_PIXEL_FORMAT);
        return FALSE;
    }
    if (!glue_swap_interval(interval)) {
        aw_set_last_error(AW_ERR_INVALID_PARAMETER_);
        return FALSE;
    }
    return TRUE;
}

API(opengl32, int, wglGetSwapIntervalEXT, (void))
{
    return tl_ctx ? glue_get_swap_interval() : 0;
}

static const char *wgl_extensions(void)
{
    static char buf[1024];
    if (!buf[0]) {
        if (!glue_init())
            return "";
        char *p = buf;
        p += sprintf(p, "WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_ARB_pixel_format WGL_ARB_multisample "
                        "WGL_ARB_framebuffer_sRGB WGL_EXT_framebuffer_sRGB WGL_EXT_swap_control");
        if (glue_can_create_attribs()) {
            p += sprintf(p, " WGL_ARB_create_context WGL_ARB_create_context_profile");
            if (glue_has_glx_ext("GLX_EXT_create_context_es2_profile"))
                p += sprintf(p, " WGL_EXT_create_context_es2_profile WGL_EXT_create_context_es_profile");
            if (glue_has_glx_ext("GLX_ARB_create_context_robustness"))
                p += sprintf(p, " WGL_ARB_create_context_robustness");
            if (glue_has_glx_ext("GLX_ARB_create_context_no_error"))
                p += sprintf(p, " WGL_ARB_create_context_no_error");
            if (glue_has_glx_ext("GLX_ARB_context_flush_control"))
                p += sprintf(p, " WGL_ARB_context_flush_control");
        }
        if (glue_has_glx_ext("GLX_EXT_swap_control_tear"))
            p += sprintf(p, " WGL_EXT_swap_control_tear");
    }
    return buf;
}

API(opengl32, const char *, wglGetExtensionsStringARB, (HDC hdc))
{
    (void)hdc;
    return wgl_extensions();
}
API(opengl32, const char *, wglGetExtensionsStringEXT, (void)) { return wgl_extensions(); }

/* ------------------------------------------------------------------ wglGetProcAddress */
typedef struct {
    const char *name;
    void *thunk;
} gl_ent;
extern const gl_ent gl_table[];
extern const int gl_nents;
extern void *gl_ptr[];

void *gl_resolve(int idx)
{
    void *p = glue_get_proc(gl_table[idx].name);
    if (p)
        gl_ptr[idx] = p;
    return p;
}

static const struct {
    const char *name;
    void *fn;
} wgl_ext_fns[] = {
    {"wglChoosePixelFormatARB", __aw_opengl32_wglChoosePixelFormatARB},
    {"wglCreateContextAttribsARB", __aw_opengl32_wglCreateContextAttribsARB},
    {"wglGetExtensionsStringARB", __aw_opengl32_wglGetExtensionsStringARB},
    {"wglGetExtensionsStringEXT", __aw_opengl32_wglGetExtensionsStringEXT},
    {"wglGetPixelFormatAttribfvARB", __aw_opengl32_wglGetPixelFormatAttribfvARB},
    {"wglGetPixelFormatAttribivARB", __aw_opengl32_wglGetPixelFormatAttribivARB},
    {"wglGetSwapIntervalEXT", __aw_opengl32_wglGetSwapIntervalEXT},
    {"wglSwapIntervalEXT", __aw_opengl32_wglSwapIntervalEXT},
};

static void *proc_lookup(const char *name)
{
    if (!name)
        return NULL;
    if (name[0] == 'w' && name[1] == 'g' && name[2] == 'l') {
        for (size_t i = 0; i < sizeof wgl_ext_fns / sizeof *wgl_ext_fns; i++)
            if (!strcmp(name, wgl_ext_fns[i].name))
                return wgl_ext_fns[i].fn;
        return NULL;
    }
    if (name[0] != 'g' || name[1] != 'l')
        return NULL;
    int lo = 0, hi = gl_nents - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = strcmp(name, gl_table[mid].name);
        if (!c) {
            if (!gl_ptr[mid] && !gl_resolve(mid))
                return NULL; /* libGL does not have it (or is unavailable) */
            return gl_table[mid].thunk;
        }
        if (c < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return NULL;
}

API(opengl32, void *, wglGetProcAddress, (LPCSTR name))
{
    void *p = proc_lookup(name);
    if (!p)
        aw_set_last_error(127); /* ERROR_PROC_NOT_FOUND */
    return p;
}
API(opengl32, void *, wglGetDefaultProcAddress, (LPCSTR name)) { return proc_lookup(name); }

/* ------------------------------------------------------------------ callbacks into PE code */
/* GL calls these on the SysV ABI; the application's callback is ms_abi */
typedef void(WINAPI *pe_debugproc)(unsigned, unsigned, unsigned, unsigned, int, const char *, const void *);
typedef void(WINAPI *pe_debugproc_amd)(unsigned, unsigned, unsigned, int, const char *, void *);

static void dbg_tramp(unsigned src, unsigned type, unsigned id, unsigned sev, int len, const char *msg, const void *up)
{
    const struct dbgslot *s = up;
    if (s->cb)
        ((pe_debugproc)s->cb)(src, type, id, sev, len, msg, s->param);
}

static void dbg_tramp_amd(unsigned id, unsigned cat, unsigned sev, int len, const char *msg, void *up)
{
    const struct dbgslot *s = up;
    if (s->amd_cb)
        ((pe_debugproc_amd)s->amd_cb)(id, cat, sev, len, msg, s->amd_param);
}

static struct dbgslot *dbg_cur(void) { return tl_ctx ? &tl_ctx->dbg : &g_dbg_noctx; }

static void *real_fn(const char *a, const char *b, const char *c)
{
    void *p = glue_get_proc(a);
    if (!p && b)
        p = glue_get_proc(b);
    if (!p && c)
        p = glue_get_proc(c);
    return p;
}

static void debug_callback(void *cb, const void *param)
{
    void (*f)(void *, const void *) = real_fn("glDebugMessageCallback", "glDebugMessageCallbackARB", "glDebugMessageCallbackKHR");
    if (!f)
        return;
    struct dbgslot *s = dbg_cur();
    s->cb = cb;
    s->param = (void *)param;
    f(cb ? (void *)dbg_tramp : NULL, cb ? (void *)s : NULL);
}

void WINAPI c_glDebugMessageCallback(void *cb, const void *param) { debug_callback(cb, param); }
void WINAPI c_glDebugMessageCallbackARB(void *cb, const void *param) { debug_callback(cb, param); }
void WINAPI c_glDebugMessageCallbackKHR(void *cb, const void *param) { debug_callback(cb, param); }

void WINAPI c_glDebugMessageCallbackAMD(void *cb, void *param)
{
    void (*f)(void *, void *) = real_fn("glDebugMessageCallbackAMD", NULL, NULL);
    if (!f)
        return;
    struct dbgslot *s = dbg_cur();
    s->amd_cb = cb;
    s->amd_param = param;
    f(cb ? (void *)dbg_tramp_amd : NULL, cb ? (void *)s : NULL);
}

/* glGetPointerv(GL_DEBUG_CALLBACK_FUNCTION / USER_PARAM) must report the application's values */
API(opengl32, void, glGetPointerv, (unsigned pname, void **params))
{
    if (!params)
        return;
    if (pname == 0x8244 || pname == 0x8245) {
        struct dbgslot *s = dbg_cur();
        *params = pname == 0x8244 ? s->cb : s->param;
        return;
    }
    void (*f)(unsigned, void **) = real_fn("glGetPointerv", "glGetPointervEXT", "glGetPointervKHR");
    if (f)
        f(pname, params);
}
extern __typeof(__aw_opengl32_glGetPointerv) c_glGetPointerv __attribute__((alias("__aw_opengl32_glGetPointerv")));
extern __typeof(__aw_opengl32_glGetPointerv) c_glGetPointervEXT __attribute__((alias("__aw_opengl32_glGetPointerv")));
extern __typeof(__aw_opengl32_glGetPointerv) c_glGetPointervKHR __attribute__((alias("__aw_opengl32_glGetPointerv")));
