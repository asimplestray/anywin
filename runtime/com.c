/* anywin runtime - COM and OLE Automation basics (ole32, combase, oleaut32, comctl32).
 * The registered classes are Core Audio's MMDeviceEnumerator (mmdevapi.c), DirectSound and DirectSound8
 * (dsound.c) and DirectDraw (ddraw.c); creating any other object fails with REGDB_E_CLASSNOTREG, and
 * initialization succeeds. BSTRs use the standard layout: a 32-bit byte count followed by the UTF-16
 * characters and a terminator, so SysStringLen reads the length back. */
#include "aw.h"
#include <stdlib.h>

#define S_OK 0
#define S_FALSE 1
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_INVALIDARG ((HRESULT)0x80070057u)

API(ole32, HRESULT, CoInitializeEx, (void *reserved, DWORD coinit))
{
    (void)reserved;
    (void)coinit;
    return S_OK;
}

API(ole32, void, CoUninitialize, (void)) { }

/* Windows Runtime initialization (combase; api-ms-win-core-winrt-l1-1-0 maps to kernel32). It sets up the
 * thread's COM apartment like CoInitializeEx; no WinRT class is activatable here. */
API(combase, HRESULT, RoInitialize, (DWORD type))
{
    (void)type;
    return S_OK;
}
API(combase, void, RoUninitialize, (void)) { }
ALIAS(kernel32, RoInitialize, __aw_combase_RoInitialize);
ALIAS(kernel32, RoUninitialize, __aw_combase_RoUninitialize);

HRESULT aw_mmdevapi_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out);
HRESULT aw_dsound_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out);
HRESULT aw_ddraw_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out);

API(ole32, HRESULT, CoCreateInstance, (const void *clsid, void *outer, DWORD ctx, const void *iid, void **out))
{
    HRESULT hr = aw_mmdevapi_create(clsid, outer, ctx, iid, out);
    if (hr == REGDB_E_CLASSNOTREG)
        hr = aw_dsound_create(clsid, outer, ctx, iid, out);
    if (hr == REGDB_E_CLASSNOTREG)
        hr = aw_ddraw_create(clsid, outer, ctx, iid, out);
    return hr; /* REGDB_E_CLASSNOTREG for other classes */
}

API(combase, void, CoTaskMemFree, (void *p)) { free(p); }
API(ole32, void, CoTaskMemFree, (void *p)) { free(p); }

/* A version-4 UUID from the kernel RNG. */
API(ole32, HRESULT, CoCreateGuid, (void *out))
{
    if (!out)
        return E_INVALIDARG;
    uint8_t b[16];
    FILE *f = fopen("/dev/urandom", "rb");
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    if (f)
        fclose(f);
    if (n != sizeof b)
        return ((HRESULT)0x80004005u); /* E_FAIL */
    b[7] = (uint8_t)((b[7] & 0x0F) | 0x40); /* Data3 is little-endian: its version nibble is in byte 7 */
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    memcpy(out, b, sizeof b);
    return S_OK;
}

API(ole32, void *, CoTaskMemAlloc, (SIZE_T n)) { return malloc(n ? n : 1); }
API(combase, void *, CoTaskMemRealloc, (void *p, SIZE_T n)) { return realloc(p, n ? n : 1); }
API(ole32, void *, CoTaskMemRealloc, (void *p, SIZE_T n)) { return realloc(p, n ? n : 1); }

/* One apartment exists (ole32_marshal.c): every caller is on it, and its type is the multi-threaded
 * one, since the runtime's threads are plain pthreads with no message filter between them. */
#define APTTYPE_CURRENT 0xffffffffu
#define APTTYPE_STA 0
#define APTTYPE_MTA 1
#define APTTYPE_NA 2
#define APTTYPE_MAINSTA 3

API(combase, HRESULT, CoGetApartmentType, (DWORD *type, DWORD *qualifier))
{
    if (!type || !qualifier)
        return E_INVALIDARG;
    *type = APTTYPE_MTA;
    *qualifier = 0; /* APTTYPEQUALIFIER_NONE */
    return S_OK;
}
API(ole32, HRESULT, CoGetApartmentType, (DWORD *type, DWORD *qualifier))
{
    return __aw_combase_CoGetApartmentType(type, qualifier);
}

/* IComThreadingInfo on the one apartment: a static object whose vtable answers the apartment type
 * and fails the calls that would need a real per-thread context (thread id, context token). */
static int32_t WINAPI ctx_qi(void *self, const void *iid, void **out)
{
    (void)self;
    (void)iid;
    if (out)
        *out = NULL;
    return (HRESULT)0x80004002u; /* E_NOINTERFACE */
}
static uint32_t WINAPI ctx_addrel(void *self)
{
    (void)self;
    return 1;
}
static int32_t WINAPI ctx_apttype(void *self, DWORD *type)
{
    (void)self;
    if (!type)
        return E_INVALIDARG;
    *type = APTTYPE_MTA;
    return S_OK;
}
static int32_t WINAPI ctx_notimpl(void *self, void *a, void *b)
{
    (void)self;
    (void)a;
    (void)b;
    return (HRESULT)0x80004001u; /* E_NOTIMPL */
}
static int32_t WINAPI ctx_notimpl1(void *self, void *a)
{
    (void)self;
    (void)a;
    return (HRESULT)0x80004001u;
}
/* IID_IComThreadingInfo {0000017E-0000-0000-C000-000000000046} */
static const uint8_t ctx_iid[16] = {0x7e, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                    0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
static void *ctx_vt[7] = {(void *)ctx_qi, (void *)ctx_addrel, (void *)ctx_addrel, (void *)ctx_apttype,
                          (void *)ctx_notimpl1, (void *)ctx_notimpl, (void *)ctx_notimpl1};
static struct { void **vt; } ctx_obj = {ctx_vt};

API(combase, HRESULT, CoGetObjectContext, (const void *iid, void **out))
{
    if (!iid || !out)
        return E_INVALIDARG;
    *out = NULL;
    if (memcmp(iid, ctx_iid, sizeof ctx_iid) != 0)
        return (HRESULT)0x80004002u; /* E_NOINTERFACE */
    *out = &ctx_obj;
    return S_OK;
}
API(ole32, HRESULT, CoGetObjectContext, (const void *iid, void **out))
{
    return __aw_combase_CoGetObjectContext(iid, out);
}

API(oleaut32, WCHAR *, SysAllocStringLen, (const WCHAR *s, UINT n))
{
    uint32_t *p = malloc(sizeof(uint32_t) + ((size_t)n + 1) * sizeof(WCHAR));
    if (!p)
        return NULL;
    *p = n * sizeof(WCHAR);
    WCHAR *chars = (WCHAR *)(p + 1);
    if (s && n)
        memcpy(chars, s, n * sizeof(WCHAR));
    else
        memset(chars, 0, n * sizeof(WCHAR));
    chars[n] = 0;
    return chars;
}

API(oleaut32, WCHAR *, SysAllocString, (const WCHAR *s))
{
    return __aw_oleaut32_SysAllocStringLen(s, s ? (UINT)aw_wcslen(s) : 0);
}

API(oleaut32, void, SysFreeString, (WCHAR *bstr))
{
    if (bstr)
        free((uint32_t *)bstr - 1);
}

API(oleaut32, UINT, SysStringLen, (WCHAR *bstr))
{
    return bstr ? *((uint32_t *)bstr - 1) / sizeof(WCHAR) : 0;
}

/* ---- error info objects (GetErrorInfo, SetErrorInfo, CreateErrorInfo) ---------------------
 * One object implements IUnknown, IErrorInfo and ICreateErrorInfo, each interface with its own vtable
 * in the object (so `this` of an ICreateErrorInfo call is the second interface pointer). Each thread
 * has at most one current error object: SetErrorInfo takes a reference on the new one and releases
 * the old one, GetErrorInfo hands the thread's reference to the caller and clears the slot. The
 * strings are BSTRs owned by the object; the getters return copies. */
typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} EI_GUID;

static const EI_GUID EI_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const EI_GUID EI_IID_IErrorInfo = {0x1CF2B120, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};
static const EI_GUID EI_IID_ICreateErrorInfo = {0x22F03340, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};

typedef struct err_info err_info;
struct err_info {
    const void *const *vt_ei;  /* IErrorInfo */
    const void *const *vt_cei; /* ICreateErrorInfo */
    LONG ref;
    EI_GUID guid;
    WCHAR *source, *description, *help_file;
    DWORD help_context;
};

static inline err_info *ei_of_ei(void *p) { return (err_info *)p; }
static inline err_info *ei_of_cei(void *p) { return (err_info *)((char *)p - offsetof(err_info, vt_cei)); }

static HRESULT ei_query(err_info *e, const void *riid, void **out)
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    if (!riid)
        return E_INVALIDARG;
    if (!memcmp(riid, &EI_IID_IUnknown, 16) || !memcmp(riid, &EI_IID_IErrorInfo, 16))
        *out = &e->vt_ei;
    else if (!memcmp(riid, &EI_IID_ICreateErrorInfo, 16))
        *out = &e->vt_cei;
    else
        return E_NOINTERFACE;
    __atomic_add_fetch(&e->ref, 1, __ATOMIC_ACQ_REL);
    return S_OK;
}

static ULONG ei_addref(err_info *e) { return (ULONG)__atomic_add_fetch(&e->ref, 1, __ATOMIC_ACQ_REL); }

static ULONG ei_release(err_info *e)
{
    LONG r = __atomic_sub_fetch(&e->ref, 1, __ATOMIC_ACQ_REL);
    if (r == 0) {
        __aw_oleaut32_SysFreeString(e->source);
        __aw_oleaut32_SysFreeString(e->description);
        __aw_oleaut32_SysFreeString(e->help_file);
        free(e);
    }
    return (ULONG)r;
}

static HRESULT WINAPI ei_QueryInterface(void *t, const void *riid, void **out) { return ei_query(ei_of_ei(t), riid, out); }
static ULONG WINAPI ei_AddRef(void *t) { return ei_addref(ei_of_ei(t)); }
static ULONG WINAPI ei_Release(void *t) { return ei_release(ei_of_ei(t)); }

static HRESULT WINAPI ei_GetGUID(void *t, EI_GUID *g)
{
    if (!g)
        return E_INVALIDARG;
    *g = ei_of_ei(t)->guid;
    return S_OK;
}

static HRESULT ei_get_str(const WCHAR *s, WCHAR **out)
{
    if (!out)
        return E_INVALIDARG;
    *out = s ? __aw_oleaut32_SysAllocString(s) : NULL; /* NULL for a string that was never set */
    return S_OK;
}

static HRESULT WINAPI ei_GetSource(void *t, WCHAR **out) { return ei_get_str(ei_of_ei(t)->source, out); }
static HRESULT WINAPI ei_GetDescription(void *t, WCHAR **out) { return ei_get_str(ei_of_ei(t)->description, out); }
static HRESULT WINAPI ei_GetHelpFile(void *t, WCHAR **out) { return ei_get_str(ei_of_ei(t)->help_file, out); }

static HRESULT WINAPI ei_GetHelpContext(void *t, DWORD *out)
{
    if (!out)
        return E_INVALIDARG;
    *out = ei_of_ei(t)->help_context;
    return S_OK;
}

static const void *const ei_vtbl[] = {ei_QueryInterface, ei_AddRef,         ei_Release,        ei_GetGUID,
                                      ei_GetSource,      ei_GetDescription, ei_GetHelpFile,    ei_GetHelpContext};

static HRESULT WINAPI cei_QueryInterface(void *t, const void *riid, void **out) { return ei_query(ei_of_cei(t), riid, out); }
static ULONG WINAPI cei_AddRef(void *t) { return ei_addref(ei_of_cei(t)); }
static ULONG WINAPI cei_Release(void *t) { return ei_release(ei_of_cei(t)); }

static HRESULT WINAPI cei_SetGUID(void *t, const EI_GUID *g)
{
    if (!g)
        return E_INVALIDARG;
    ei_of_cei(t)->guid = *g;
    return S_OK;
}

static HRESULT cei_set_str(WCHAR **slot, const WCHAR *s)
{
    WCHAR *copy = NULL;
    if (s) {
        copy = __aw_oleaut32_SysAllocString(s);
        if (!copy)
            return ((HRESULT)0x8007000Eu); /* E_OUTOFMEMORY */
    }
    __aw_oleaut32_SysFreeString(*slot);
    *slot = copy;
    return S_OK;
}

static HRESULT WINAPI cei_SetSource(void *t, const WCHAR *s) { return cei_set_str(&ei_of_cei(t)->source, s); }
static HRESULT WINAPI cei_SetDescription(void *t, const WCHAR *s) { return cei_set_str(&ei_of_cei(t)->description, s); }
static HRESULT WINAPI cei_SetHelpFile(void *t, const WCHAR *s) { return cei_set_str(&ei_of_cei(t)->help_file, s); }

static HRESULT WINAPI cei_SetHelpContext(void *t, DWORD ctx)
{
    ei_of_cei(t)->help_context = ctx;
    return S_OK;
}

static const void *const cei_vtbl[] = {cei_QueryInterface, cei_AddRef,     cei_Release,        cei_SetGUID,
                                       cei_SetSource,      cei_SetDescription, cei_SetHelpFile, cei_SetHelpContext};

/* the calling thread's current error object (one reference owned by the slot) */
static __thread void *thread_error_info; /* IErrorInfo * */

/* CreateErrorInfo(ICreateErrorInfo **): a new object with one reference, empty GUID and strings */
API(oleaut32, HRESULT, CreateErrorInfo, (void **out))
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    err_info *e = calloc(1, sizeof *e);
    if (!e)
        return ((HRESULT)0x8007000Eu);
    e->vt_ei = ei_vtbl;
    e->vt_cei = cei_vtbl;
    e->ref = 1;
    *out = &e->vt_cei;
    return S_OK;
}

typedef ULONG(WINAPI *ei_release_fn)(void *);
typedef ULONG(WINAPI *ei_addref_fn)(void *);

/* SetErrorInfo(0, pei): pei becomes the thread's error object (AddRef'd), the previous one is
 * released; NULL clears it */
API(oleaut32, HRESULT, SetErrorInfo, (ULONG reserved, void *info))
{
    if (reserved)
        return E_INVALIDARG;
    void *old = thread_error_info;
    if (info)
        (*(ei_addref_fn *)((*(const void *const **)info) + 1))(info); /* IUnknown::AddRef */
    thread_error_info = info;
    if (old)
        (*(ei_release_fn *)((*(const void *const **)old) + 2))(old); /* IUnknown::Release */
    return S_OK;
}

/* GetErrorInfo(0, &pei): hands over the thread's error object and its reference, and clears it;
 * S_FALSE with NULL when there is none */
API(oleaut32, HRESULT, GetErrorInfo, (ULONG reserved, void **info))
{
    (void)reserved;
    if (!info)
        return E_INVALIDARG;
    *info = thread_error_info;
    thread_error_info = NULL;
    return *info ? S_OK : S_FALSE;
}

API(comctl32, BOOL, InitCommonControlsEx, (const void *icc))
{
    (void)icc;
    return TRUE;
}

API(comctl32, void, InitCommonControls, (void)) { }

/* ole32 and oleaut32 names kept for callers that import them by their home DLL. */
API(ole32, HRESULT, CoInitialize, (void *reserved))
{
    (void)reserved;
    return S_OK;
}
