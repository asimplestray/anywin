/* ole32: CoMarshalInterThreadInterfaceInStream / CoGetInterfaceAndReleaseStream.
 *
 * Objects of this runtime live in one address space (there is no apartment or proxy manager), so a
 * cross-apartment marshal is the interface pointer itself: the stream keeps the pointer and holds a
 * reference, and unmarshaling asks the object for the requested interface and releases the stream.
 * The stream is a real COM object with the IStream vtable, so a caller that only passes it around
 * and releases it sees the Windows lifetime rules; its Read/Write/Seek slots are not data storage
 * and fail with STG_E_INVALIDFUNCTION. */
#include "aw.h"

#define S_OK 0
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define STG_E_INVALIDFUNCTION ((HRESULT)0x80030001)
#define MARSHAL_MAGIC 0x4D415253u

typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} GUID_M;

typedef HRESULT(WINAPI *QI_FN)(void *, const GUID_M *, void **);
typedef ULONG(WINAPI *REF_FN)(void *);

typedef struct marshal_stream {
    const void *vtbl;
    LONG refs;
    DWORD magic;
    void *object;
    GUID_M iid;
} marshal_stream;

static ULONG WINAPI ms_addref(void *This);
static ULONG WINAPI ms_release(void *This);

static HRESULT WINAPI ms_qi(void *This, const GUID_M *iid, void **out)
{
    marshal_stream *s = This;
    if (!out)
        return E_INVALIDARG;
    if (!iid || (iid->d1 == 0 && iid->d2 == 0 && iid->d3 == 0 && !memcmp(iid->d4, "\xC0\0\0\0\0\0\0\x46", 8))) {
        ms_addref(This);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI ms_addref(void *This)
{
    marshal_stream *s = This;
    return (ULONG)__atomic_add_fetch(&s->refs, 1, __ATOMIC_SEQ_CST);
}

static ULONG WINAPI ms_release(void *This)
{
    marshal_stream *s = This;
    LONG r = __atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST);
    if (r > 0)
        return (ULONG)r;
    void *object = s->object;
    s->magic = 0;
    free(s);
    if (object) { /* the reference taken by CoMarshalInterThreadInterfaceInStream */
        REF_FN release = (REF_FN)(*(const void *const *const *)object)[2];
        if (release)
            release(object);
    }
    return 0;
}

static HRESULT WINAPI ms_read(void *This, void *pv, ULONG cb, ULONG *read)
{
    (void)This;
    (void)pv;
    (void)cb;
    if (read)
        *read = 0;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_write(void *This, const void *pv, ULONG cb, ULONG *written)
{
    (void)This;
    (void)pv;
    (void)cb;
    if (written)
        *written = 0;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_seek(void *This, int64_t move, DWORD origin, uint64_t *newpos)
{
    (void)This;
    (void)move;
    (void)origin;
    if (newpos)
        *newpos = 0;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_setsize(void *This, uint64_t size)
{
    (void)This;
    (void)size;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_copyto(void *This, void *stm, uint64_t cb, uint64_t *read, uint64_t *written)
{
    (void)This;
    (void)stm;
    (void)cb;
    if (read)
        *read = 0;
    if (written)
        *written = 0;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_commit(void *This, DWORD flags)
{
    (void)This;
    (void)flags;
    return S_OK;
}

static HRESULT WINAPI ms_revert(void *This) { (void)This; return S_OK; }

static HRESULT WINAPI ms_lockregion(void *This, uint64_t off, uint64_t cb, DWORD type)
{
    (void)This;
    (void)off;
    (void)cb;
    (void)type;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_unlockregion(void *This, uint64_t off, uint64_t cb, DWORD type)
{
    (void)This;
    (void)off;
    (void)cb;
    (void)type;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_stat(void *This, void *statstg, DWORD flags)
{
    (void)This;
    (void)statstg;
    (void)flags;
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI ms_clone(void *This, void **out)
{
    (void)This;
    if (out)
        *out = NULL;
    return STG_E_INVALIDFUNCTION;
}

static const void *const marshal_vtbl[14] = {
    ms_qi, ms_addref, ms_release, ms_read, ms_write, ms_seek, ms_setsize, ms_copyto,
    ms_commit, ms_revert, ms_lockregion, ms_unlockregion, ms_stat, ms_clone,
};

API(ole32, HRESULT, CoMarshalInterThreadInterfaceInStream, (const GUID_M *iid, void *object, void **stream))
{
    if (!object || !stream)
        return E_INVALIDARG;
    marshal_stream *s = calloc(1, sizeof *s);
    if (!s)
        return E_OUTOFMEMORY;
    s->vtbl = marshal_vtbl;
    s->refs = 1;
    s->magic = MARSHAL_MAGIC;
    s->object = object;
    if (iid)
        s->iid = *iid;
    REF_FN addref = (REF_FN)(*(const void *const *const *)object)[1];
    if (addref)
        addref(object);
    *stream = s;
    return S_OK;
}

API(ole32, HRESULT, CoGetInterfaceAndReleaseStream, (void *stream, const GUID_M *iid, void **out))
{
    if (!stream || !out)
        return E_INVALIDARG;
    marshal_stream *s = stream;
    *out = NULL;
    if (s->magic != MARSHAL_MAGIC)
        return E_INVALIDARG;
    QI_FN qi = (QI_FN)(*(const void *const *const *)s->object)[0];
    HRESULT hr = qi ? qi(s->object, iid, out) : E_NOINTERFACE;
    ms_release(stream);
    return hr;
}

/* ======================================================================== */
/* PROPVARIANT and the free-threaded marshaler                              */
/* ======================================================================== */
#define E_POINTER ((HRESULT)0x80004003)
#define E_NOTIMPL ((HRESULT)0x80004001)
#define DISP_E_BADVARTYPE ((HRESULT)0x80020008)

enum { PVT_EMPTY = 0, PVT_NULL = 1, PVT_I2 = 2, PVT_I4 = 3, PVT_R4 = 4, PVT_R8 = 5, PVT_CY = 6, PVT_DATE = 7,
       PVT_BSTR = 8, PVT_DISPATCH = 9, PVT_ERROR = 10, PVT_BOOL = 11, PVT_VARIANT = 12, PVT_UNKNOWN = 13,
       PVT_DECIMAL = 14, PVT_I1 = 16, PVT_UI1 = 17, PVT_UI2 = 18, PVT_UI4 = 19, PVT_I8 = 20, PVT_UI8 = 21,
       PVT_INT = 22, PVT_UINT = 23, PVT_LPSTR = 30, PVT_LPWSTR = 31, PVT_BLOB = 65, PVT_BLOB_OBJECT = 70,
       PVT_CLSID = 72 };

extern WCHAR *WINAPI __aw_oleaut32_SysAllocStringLen(const WCHAR *s, UINT n);

/* PROPVARIANT has the VARIANT layout: vt, reserved words, then the union (AW_VARIANT_SIZE).  Owning members
 * are copied; scalar members are bit copies. */
API(ole32, HRESULT, PropVariantCopy, (void *dest, const void *src))
{
    if (!dest || !src)
        return E_INVALIDARG;
    uint8_t *d = dest;
    const uint8_t *s = src;
    uint16_t vt = *(const uint16_t *)s;
    memcpy(d, s, 8);
    memset(d + 8, 0, AW_VARIANT_SIZE - 8);
    const void *const *sp = (const void *const *)(s + 8);
    void **dp = (void **)(d + 8);
    switch (vt) {
    case PVT_EMPTY:
    case PVT_NULL:
    case PVT_I1: case PVT_UI1: case PVT_I2: case PVT_UI2: case PVT_I4: case PVT_UI4:
    case PVT_I8: case PVT_UI8: case PVT_INT: case PVT_UINT: case PVT_R4: case PVT_R8:
    case PVT_BOOL: case PVT_DATE: case PVT_CY: case PVT_ERROR: case PVT_DECIMAL:
        memcpy(d + 8, s + 8, AW_VARIANT_SIZE - 8);
        return S_OK;
    case PVT_BSTR: {
        const WCHAR *str = *sp;
        WCHAR *copy = str ? __aw_oleaut32_SysAllocStringLen(str, (UINT)aw_wcslen(str)) : NULL;
        if (str && !copy)
            return E_OUTOFMEMORY;
        *dp = copy;
        return S_OK;
    }
    case PVT_LPWSTR: {
        const WCHAR *str = *sp;
        if (!str)
            return S_OK;
        size_t n = (aw_wcslen(str) + 1) * sizeof(WCHAR);
        WCHAR *copy = malloc(n);
        if (!copy)
            return E_OUTOFMEMORY;
        memcpy(copy, str, n);
        *dp = copy;
        return S_OK;
    }
    case PVT_LPSTR: {
        const char *str = *sp;
        if (!str)
            return S_OK;
        char *copy = strdup(str);
        if (!copy)
            return E_OUTOFMEMORY;
        *dp = copy;
        return S_OK;
    }
    case PVT_CLSID: {
        const GUID_M *g = *sp;
        if (!g)
            return S_OK;
        GUID_M *copy = malloc(sizeof *copy);
        if (!copy)
            return E_OUTOFMEMORY;
        *copy = *g;
        *dp = copy;
        return S_OK;
    }
    case PVT_BLOB:
    case PVT_BLOB_OBJECT: { /* {ULONG cb; BYTE *pBlobData} */
        uint32_t cb = *(const uint32_t *)(s + 8);
        uint8_t *data = NULL;
        if (cb) {
            data = malloc(cb);
            if (!data)
                return E_OUTOFMEMORY;
            const uint8_t *from = *(const uint8_t *const *)(s + 8 + sizeof(void *)); /* x64 16, x86 12 */
            if (from)
                memcpy(data, from, cb);
            else
                memset(data, 0, cb);
        }
        *(uint32_t *)(d + 8) = cb;
        *(uint8_t **)(d + 8 + sizeof(void *)) = data;
        return S_OK;
    }
    case PVT_UNKNOWN:
    case PVT_DISPATCH: {
        uintptr_t unk = (uintptr_t)*sp;
        if (unk) {
            void **vtbl = *(void ***)unk;
            ((ULONG(WINAPI *)(void *))vtbl[1])((void *)unk); /* IUnknown::AddRef */
        }
        *(void **)(d + 8) = (void *)unk;
        return S_OK;
    }
    default:
        return DISP_E_BADVARTYPE;
    }
}

/* One apartment exists here, so no interface ever needs marshalling.  The object still has to
 * behave like the one callers aggregate with: IUnknown and IMarshal, with the marshal methods
 * reporting that no marshalling is available instead of pretending to have sent anything. */
typedef struct {
    const void **vtbl;
    LONG refs;
} ftm;

#define IID_UNKNOWN {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}}
#define IID_IMARSHAL {0x3, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}}

static HRESULT WINAPI ftm_qi(void *self, const GUID_M *iid, void **out)
{
    static const GUID_M iid_unknown = IID_UNKNOWN;
    static const GUID_M iid_marshal = IID_IMARSHAL;
    if (!out)
        return E_POINTER;
    if (iid && (!memcmp(iid, &iid_unknown, sizeof *iid) || !memcmp(iid, &iid_marshal, sizeof *iid))) {
        *out = self;
        ((ftm *)self)->refs++;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI ftm_addref(void *self) { return (ULONG)++((ftm *)self)->refs; }

static ULONG WINAPI ftm_release(void *self)
{
    LONG n = --((ftm *)self)->refs;
    if (!n)
        free(self);
    return (ULONG)n;
}

static HRESULT WINAPI ftm_unavailable(void) { return E_NOTIMPL; }

static const void *ftm_vtbl[] = {
    (const void *)ftm_qi,
    (const void *)ftm_addref,
    (const void *)ftm_release,
    (const void *)ftm_unavailable, /* IMarshal::GetUnmarshalClass */
    (const void *)ftm_unavailable, /* GetMarshalSizeMax */
    (const void *)ftm_unavailable, /* MarshalInterface */
    (const void *)ftm_unavailable, /* UnmarshalInterface */
    (const void *)ftm_unavailable, /* ReleaseMarshalData */
    (const void *)ftm_unavailable, /* DisconnectObject */
};

API(ole32, HRESULT, CoCreateFreeThreadedMarshaler, (void *outer, void **out))
{
    if (!out)
        return E_POINTER;
    if (outer) { /* the documented answer for an aggregating caller */
        *out = NULL;
        return E_INVALIDARG;
    }
    ftm *m = calloc(1, sizeof *m);
    if (!m)
        return E_OUTOFMEMORY;
    m->vtbl = ftm_vtbl;
    m->refs = 1;
    *out = m;
    return S_OK;
}
