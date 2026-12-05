/* anywin runtime - ole32: IStream over global memory (CreateStreamOnHGlobal, GetHGlobalFromStream)
 * and StringFromGUID2.
 *
 * The stream is a real COM object (ms_abi vtable): IUnknown, ISequentialStream (Read, Write) and
 * IStream (Seek, SetSize, CopyTo, Commit, Revert, LockRegion, UnlockRegion, Stat, Clone).  Its
 * bytes live in an HGLOBAL from the kernel32 Global* family; Clone shares them with its own seek
 * pointer.  The stream size is tracked separately from the block size (SetSize / Stat report the
 * logical size).  Growing uses GlobalReAlloc: a moveable block keeps its handle; a fixed block
 * may move, so GetHGlobalFromStream may then return a different handle (as on Windows).  With fDeleteOnRelease the block is freed with the last reference. */
#include "aw.h"
#include <pthread.h>

#define S_OK 0
#define S_FALSE 1
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_POINTER ((HRESULT)0x80004003)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define STG_E_INVALIDFUNCTION ((HRESULT)0x80030001)
#define STG_E_MEDIUMFULL ((HRESULT)0x80030070)
#define STG_E_INVALIDPOINTER ((HRESULT)0x80030009)
#define STG_E_INVALIDFLAG ((HRESULT)0x800300FF)
#define GMEM_MOVEABLE 0x2u
#define GMEM_ZEROINIT 0x40u

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_S;

static const GUID_S IID_IUnknown_ = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_ISeq_ = {0x0C733A30, 0x2A1C, 0x11CE, {0xAD, 0xE5, 0x00, 0xAA, 0x00, 0x44, 0x77, 0x3D}};
static const GUID_S IID_IStream_ = {0x0000000C, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

HGLOBAL WINAPI __aw_kernel32_GlobalAlloc(DWORD flags, SIZE_T bytes);
HGLOBAL WINAPI __aw_kernel32_GlobalFree(HGLOBAL h);
LPVOID WINAPI __aw_kernel32_GlobalLock(HGLOBAL h);
BOOL WINAPI __aw_kernel32_GlobalUnlock(HGLOBAL h);
SIZE_T WINAPI __aw_kernel32_GlobalSize(HGLOBAL h);
HGLOBAL WINAPI __aw_kernel32_GlobalReAlloc(HGLOBAL h, SIZE_T bytes, DWORD flags);

/* the memory shared by a stream and its clones */
typedef struct {
    pthread_mutex_t m;
    LONG refs; /* streams using it */
    HGLOBAL h;
    uint64_t size; /* logical stream size */
    int del;
} mem_t;

typedef struct stream {
    const void *vtbl; /* first member: the COM interface pointer */
    LONG refs;
    mem_t *mem;
    uint64_t pos;
} stream;

typedef struct { uint64_t lo; } ULI; /* ULARGE_INTEGER / LARGE_INTEGER by value are 8-byte scalars */

static const void *const stream_vtbl[14];

static int guid_eq(const GUID_S *a, const GUID_S *b) { return !memcmp(a, b, sizeof *a); }

static stream *self(void *p) { return p; }

/* makes the block hold at least `need` bytes; mem->m held */
static int mem_reserve(mem_t *m, uint64_t need)
{
    SIZE_T have = m->h ? __aw_kernel32_GlobalSize(m->h) : 0;
    if (need <= have)
        return 1;
    if (need > ((uint64_t)1 << 40))
        return 0;
    SIZE_T want = (SIZE_T)need;
    HGLOBAL n = m->h ? __aw_kernel32_GlobalReAlloc(m->h, want, GMEM_MOVEABLE | GMEM_ZEROINIT)
                     : __aw_kernel32_GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, want);
    if (!n)
        return 0;
    m->h = n;
    return 1;
}

static HRESULT WINAPI st_qi(void *This, const GUID_S *iid, void **out)
{
    if (!iid || !out)
        return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_ISeq_) || guid_eq(iid, &IID_IStream_)) {
        __atomic_add_fetch(&self(This)->refs, 1, __ATOMIC_SEQ_CST);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI st_addref(void *This) { return (ULONG)__atomic_add_fetch(&self(This)->refs, 1, __ATOMIC_SEQ_CST); }

static ULONG WINAPI st_release(void *This)
{
    stream *s = self(This);
    LONG r = __atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST);
    if (r > 0)
        return (ULONG)r;
    mem_t *m = s->mem;
    free(s);
    if (__atomic_sub_fetch(&m->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        if (m->del && m->h)
            __aw_kernel32_GlobalFree(m->h);
        pthread_mutex_destroy(&m->m);
        free(m);
    }
    return 0;
}

static HRESULT WINAPI st_read(void *This, void *pv, ULONG cb, ULONG *pread)
{
    stream *s = self(This);
    if (pread)
        *pread = 0;
    if (!pv && cb)
        return STG_E_INVALIDPOINTER;
    mem_t *m = s->mem;
    pthread_mutex_lock(&m->m);
    uint64_t n = 0;
    if (s->pos < m->size) {
        n = m->size - s->pos;
        if (n > cb)
            n = cb;
        uint8_t *p = n ? __aw_kernel32_GlobalLock(m->h) : NULL;
        if (n && !p) {
            pthread_mutex_unlock(&m->m);
            return STG_E_INVALIDPOINTER;
        }
        if (n) {
            memcpy(pv, p + s->pos, (size_t)n);
            __aw_kernel32_GlobalUnlock(m->h);
        }
    }
    s->pos += n;
    pthread_mutex_unlock(&m->m);
    if (pread)
        *pread = (ULONG)n;
    return S_OK; /* a short read at the end still succeeds, as for the native memory stream */
}

static HRESULT write_locked(stream *s, const void *pv, ULONG cb, ULONG *pwritten)
{
    mem_t *m = s->mem;
    if (pwritten)
        *pwritten = 0;
    if (!cb)
        return S_OK;
    if (s->pos + cb < s->pos)
        return STG_E_MEDIUMFULL;
    uint64_t end = s->pos + cb;
    if (!mem_reserve(m, end))
        return STG_E_MEDIUMFULL;
    uint8_t *p = __aw_kernel32_GlobalLock(m->h);
    if (!p)
        return STG_E_MEDIUMFULL;
    if (s->pos > m->size) /* a gap left by seeking past the end reads as zeros */
        memset(p + m->size, 0, (size_t)(s->pos - m->size));
    memcpy(p + s->pos, pv, cb);
    __aw_kernel32_GlobalUnlock(m->h);
    s->pos = end;
    if (end > m->size)
        m->size = end;
    if (pwritten)
        *pwritten = cb;
    return S_OK;
}

static HRESULT WINAPI st_write(void *This, const void *pv, ULONG cb, ULONG *pwritten)
{
    stream *s = self(This);
    if (!pv && cb) {
        if (pwritten)
            *pwritten = 0;
        return STG_E_INVALIDPOINTER;
    }
    pthread_mutex_lock(&s->mem->m);
    HRESULT hr = write_locked(s, pv, cb, pwritten);
    pthread_mutex_unlock(&s->mem->m);
    return hr;
}

static HRESULT WINAPI st_seek(void *This, int64_t move, DWORD origin, uint64_t *newpos)
{
    stream *s = self(This);
    pthread_mutex_lock(&s->mem->m);
    int64_t base;
    switch (origin) {
    case 0: base = 0; break;
    case 1: base = (int64_t)s->pos; break;
    case 2: base = (int64_t)s->mem->size; break;
    default:
        pthread_mutex_unlock(&s->mem->m);
        return STG_E_INVALIDFUNCTION;
    }
    int64_t np = base + move;
    if (np < 0) {
        pthread_mutex_unlock(&s->mem->m);
        return STG_E_INVALIDFUNCTION;
    }
    s->pos = (uint64_t)np;
    pthread_mutex_unlock(&s->mem->m);
    if (newpos)
        *newpos = (uint64_t)np;
    return S_OK;
}

static HRESULT WINAPI st_setsize(void *This, uint64_t size)
{
    stream *s = self(This);
    mem_t *m = s->mem;
    pthread_mutex_lock(&m->m);
    HRESULT hr = S_OK;
    if (size > m->size) {
        if (!mem_reserve(m, size))
            hr = STG_E_MEDIUMFULL;
        else {
            uint8_t *p = __aw_kernel32_GlobalLock(m->h);
            if (p) {
                memset(p + m->size, 0, (size_t)(size - m->size));
                __aw_kernel32_GlobalUnlock(m->h);
            }
            m->size = size;
        }
    } else {
        m->size = size;
    }
    pthread_mutex_unlock(&m->m);
    return hr;
}

static HRESULT WINAPI st_copyto(void *This, void *dst, uint64_t cb, uint64_t *pread, uint64_t *pwritten)
{
    if (pread)
        *pread = 0;
    if (pwritten)
        *pwritten = 0;
    if (!dst)
        return STG_E_INVALIDPOINTER;
    void **dvt = *(void ***)dst;
    HRESULT(WINAPI * dwrite)(void *, const void *, ULONG, ULONG *) = dvt[4];
    uint8_t buf[4096];
    uint64_t rd = 0, wr = 0;
    HRESULT hr = S_OK;
    while (cb) {
        ULONG want = cb > sizeof buf ? (ULONG)sizeof buf : (ULONG)cb, got = 0, put = 0;
        st_read(This, buf, want, &got);
        if (!got)
            break;
        rd += got;
        hr = dwrite(dst, buf, got, &put);
        wr += put;
        if (hr < 0 || put != got)
            break;
        cb -= got;
    }
    if (pread)
        *pread = rd;
    if (pwritten)
        *pwritten = wr;
    return hr;
}

static HRESULT WINAPI st_commit(void *This, DWORD flags)
{
    (void)This;
    (void)flags;
    return S_OK;
}

static HRESULT WINAPI st_revert(void *This)
{
    (void)This;
    return S_OK;
}

static HRESULT WINAPI st_lock(void *This, uint64_t off, uint64_t cb, DWORD type)
{
    (void)This;
    (void)off;
    (void)cb;
    (void)type;
    return STG_E_INVALIDFUNCTION; /* memory streams cannot lock regions */
}

/* STATSTG: pwcsName, type, cbSize, mtime, ctime, atime, grfMode, grfLocksSupported, clsid,
 * grfStateBits, reserved: 80 bytes on x64, 72 on x86 */
typedef struct {
    WCHAR *pwcsName;
    DWORD type;
    ULONGLONG cbSize, mtime, ctime, atime;
    DWORD grfMode, grfLocksSupported;
    BYTE clsid[16];
    DWORD grfStateBits, reserved;
} aw_statstg;
_Static_assert(sizeof(aw_statstg) == (AW_X86 ? 72 : 80), "STATSTG");

static HRESULT WINAPI st_stat(void *This, aw_statstg *st, DWORD flags)
{
    stream *s = self(This);
    if (!st)
        return STG_E_INVALIDPOINTER;
    if (flags > 1)
        return STG_E_INVALIDFLAG;
    memset(st, 0, sizeof *st);
    st->type = 2; /* STGTY_STREAM */
    pthread_mutex_lock(&s->mem->m);
    st->cbSize = s->mem->size;
    pthread_mutex_unlock(&s->mem->m);
    st->grfMode = 2; /* STGM_READWRITE */
    return S_OK;
}

static HRESULT WINAPI st_clone(void *This, void **out)
{
    stream *s = self(This);
    if (!out)
        return STG_E_INVALIDPOINTER;
    stream *c = calloc(1, sizeof *c);
    if (!c) {
        *out = NULL;
        return E_OUTOFMEMORY;
    }
    c->vtbl = stream_vtbl;
    c->refs = 1;
    c->mem = s->mem;
    c->pos = s->pos;
    __atomic_add_fetch(&s->mem->refs, 1, __ATOMIC_SEQ_CST);
    *out = c;
    return S_OK;
}

static const void *const stream_vtbl[] = {
    st_qi,     st_addref, st_release, st_read,   st_write,  st_seek,
    st_setsize, st_copyto, st_commit,  st_revert, st_lock,   st_lock /* UnlockRegion */,
    st_stat,   st_clone,
};

API(ole32, HRESULT, CreateStreamOnHGlobal, (HGLOBAL h, BOOL del, void **out))
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    mem_t *m = calloc(1, sizeof *m);
    stream *s = calloc(1, sizeof *s);
    if (!m || !s) {
        free(m);
        free(s);
        return E_OUTOFMEMORY;
    }
    if (!h) {
        h = __aw_kernel32_GlobalAlloc(GMEM_MOVEABLE, 0);
        if (!h) {
            free(m);
            free(s);
            return E_OUTOFMEMORY;
        }
        m->size = 0;
    } else {
        m->size = __aw_kernel32_GlobalSize(h); /* the stream is as large as the block */
    }
    pthread_mutex_init(&m->m, NULL);
    m->refs = 1;
    m->h = h;
    m->del = del ? 1 : 0;
    s->vtbl = stream_vtbl;
    s->refs = 1;
    s->mem = m;
    *out = s;
    return S_OK;
}

API(ole32, HRESULT, GetHGlobalFromStream, (void *pstm, HGLOBAL *ph))
{
    if (!pstm || !ph)
        return E_INVALIDARG;
    if (*(const void *const **)pstm != stream_vtbl)
        return E_INVALIDARG; /* only streams made by CreateStreamOnHGlobal have an HGLOBAL */
    stream *s = pstm;
    pthread_mutex_lock(&s->mem->m);
    *ph = s->mem->h;
    pthread_mutex_unlock(&s->mem->m);
    return S_OK;
}

/* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" with upper-case hex: 38 characters and the terminator.
 * Returns the number of characters written including the terminator, or 0 if the buffer is smaller. */
API(ole32, int, StringFromGUID2, (const GUID_S *g, WCHAR *out, int cch))
{
    if (!g || !out || cch < 39)
        return 0;
    char t[40];
    snprintf(t, sizeof t, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g->d1, g->d2, g->d3, g->d4[0],
             g->d4[1], g->d4[2], g->d4[3], g->d4[4], g->d4[5], g->d4[6], g->d4[7]);
    for (int i = 0; i < 39; i++)
        out[i] = (WCHAR)(unsigned char)t[i];
    return 39;
}
