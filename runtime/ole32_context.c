/* anywin runtime - ole32 object contexts, COM waits and initialization spies.
 *
 * There is one apartment here (CoInitializeEx accepts every model and changes nothing, com.c), so
 * there is one object context: the default context of the process. CoGetContextToken gives its
 * address and CoGetObjectContext hands out its interfaces, IUnknown and IContextCallback, whose
 * ContextCallback calls the function directly, as COM does when the caller already is in the
 * target context, and IComThreadingInfo, which reports that multi-threaded apartment (as does
 * CoGetApartmentType). The object is static: AddRef and Release only count.
 *
 * CoWaitForMultipleHandles waits like WaitForMultipleObjectsEx (no messages to pump in this
 * apartment); a timeout is RPC_S_CALLPENDING. CoRegisterInitializeSpy keeps a reference to the
 * spy until CoRevokeInitializeSpy; a spy is never called, since CoInitializeEx and CoUninitialize
 * change no apartment state that it could observe. */
#include "aw.h"
#include <pthread.h>

#define S_OK 0
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_NOINTERFACE ((HRESULT)0x80004002u)
#define E_POINTER ((HRESULT)0x80004003u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define RPC_S_CALLPENDING ((HRESULT)0x80010115u)
#define RPC_E_NO_SYNC ((HRESULT)0x80010120u)
#define WAIT_TIMEOUT 0x102u
#define WAIT_FAILED 0xFFFFFFFFu
#define COWAIT_WAITALL 1u
#define COWAIT_ALERTABLE 2u

typedef struct {
    uint32_t Data1;
    uint16_t Data2, Data3;
    uint8_t Data4[8];
} GUID_C;

static const GUID_C iid_unknown = {0x00000000, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_C iid_context_callback = {0x000001DA, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_C iid_threading_info = {0x0000017E, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

/* The one apartment is a multi-threaded one: the runtime's threads are plain threads with no message
 * filter between them, whatever model CoInitializeEx was given. */
#define APTTYPE_MTA 1
#define APTTYPEQUALIFIER_NONE 0
#define THDTYPE_BLOCKMESSAGES 0

DWORD WINAPI __aw_kernel32_WaitForMultipleObjectsEx(DWORD n, const HANDLE *h, BOOL all, DWORD ms, BOOL alertable);

/* ---- the default object context ---- */
typedef HRESULT(WINAPI *PFNCONTEXTCALL)(void *data);

/* The context object: IUnknown and IContextCallback on the first vtable, IComThreadingInfo on the
 * second; both share one reference count, and IUnknown is always the first. */
static struct {
    const void *const *vtbl;
    const void *const *threading_vtbl;
    LONG refs;
} context;

static HRESULT WINAPI ctx_qi(void *self, const GUID_C *iid, void **out)
{
    (void)self;
    if (!out)
        return E_POINTER;
    void *itf = NULL;
    if (iid && (!memcmp(iid, &iid_unknown, sizeof *iid) || !memcmp(iid, &iid_context_callback, sizeof *iid)))
        itf = &context.vtbl;
    else if (iid && !memcmp(iid, &iid_threading_info, sizeof *iid))
        itf = &context.threading_vtbl;
    if (itf) {
        __atomic_add_fetch(&context.refs, 1, __ATOMIC_RELAXED);
        *out = itf;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI ctx_addref(void *self)
{
    (void)self;
    return (ULONG)__atomic_add_fetch(&context.refs, 1, __ATOMIC_RELAXED);
}

static ULONG WINAPI ctx_release(void *self)
{
    (void)self;
    LONG n = __atomic_sub_fetch(&context.refs, 1, __ATOMIC_RELAXED);
    return (ULONG)(n > 1 ? n : 1); /* static: never reaches 0 */
}

/* IContextCallback::ContextCallback(fn, ComCallData *data, REFIID, int method, IUnknown *) */
static HRESULT WINAPI ctx_callback(void *self, PFNCONTEXTCALL fn, void *data, const GUID_C *iid, int method,
                                   void *unk)
{
    (void)self;
    (void)iid;
    (void)method;
    (void)unk;
    if (!fn)
        return E_INVALIDARG;
    return fn(data);
}

static const void *const ctx_vtbl[] = {(const void *)ctx_qi, (const void *)ctx_addref, (const void *)ctx_release,
                                       (const void *)ctx_callback};

/* IComThreadingInfo: the apartment and thread types, and the logical thread id, which COM gives
 * each thread on first request and SetCurrentLogicalThreadId replaces */
static HRESULT WINAPI thr_apartment_type(void *self, DWORD *type)
{
    (void)self;
    if (!type)
        return E_INVALIDARG;
    *type = APTTYPE_MTA;
    return S_OK;
}

static HRESULT WINAPI thr_thread_type(void *self, DWORD *type)
{
    (void)self;
    if (!type)
        return E_INVALIDARG;
    *type = THDTYPE_BLOCKMESSAGES;
    return S_OK;
}

static __thread GUID_C logical_tid;
static __thread int logical_tid_set;
HRESULT WINAPI __aw_ole32_CoCreateGuid(void *out);

static HRESULT WINAPI thr_get_logical_id(void *self, GUID_C *id)
{
    (void)self;
    if (!id)
        return E_INVALIDARG;
    if (!logical_tid_set) {
        HRESULT hr = __aw_ole32_CoCreateGuid(&logical_tid);
        if (hr != S_OK)
            return hr;
        logical_tid_set = 1;
    }
    *id = logical_tid;
    return S_OK;
}

static HRESULT WINAPI thr_set_logical_id(void *self, const GUID_C *id)
{
    (void)self;
    if (!id)
        return E_INVALIDARG;
    logical_tid = *id;
    logical_tid_set = 1;
    return S_OK;
}

static const void *const thr_vtbl[] = {(const void *)ctx_qi,           (const void *)ctx_addref,
                                       (const void *)ctx_release,      (const void *)thr_apartment_type,
                                       (const void *)thr_thread_type,  (const void *)thr_get_logical_id,
                                       (const void *)thr_set_logical_id};

static void *default_context(void)
{
    if (!__atomic_load_n(&context.vtbl, __ATOMIC_ACQUIRE)) {
        context.refs = 1;
        context.threading_vtbl = thr_vtbl;
        __atomic_store_n(&context.vtbl, ctx_vtbl, __ATOMIC_RELEASE);
    }
    return &context;
}

/* the token is the context object's address; it holds no reference */
API(ole32, HRESULT, CoGetContextToken, (ULONG_PTR *token))
{
    if (!token)
        return E_POINTER;
    *token = (ULONG_PTR)default_context();
    return S_OK;
}
ALIAS(combase, CoGetContextToken, __aw_ole32_CoGetContextToken);

API(ole32, HRESULT, CoGetObjectContext, (const GUID_C *iid, void **out))
{
    if (!out)
        return E_POINTER;
    return ctx_qi(default_context(), iid, out);
}
ALIAS(combase, CoGetObjectContext, __aw_ole32_CoGetObjectContext);

API(ole32, HRESULT, CoGetApartmentType, (DWORD *type, DWORD *qualifier))
{
    if (!type || !qualifier)
        return E_INVALIDARG;
    *type = APTTYPE_MTA;
    *qualifier = APTTYPEQUALIFIER_NONE;
    return S_OK;
}
ALIAS(combase, CoGetApartmentType, __aw_ole32_CoGetApartmentType);

/* ---- CoWaitForMultipleHandles ---- */
API(ole32, HRESULT, CoWaitForMultipleHandles, (DWORD flags, DWORD ms, ULONG n, HANDLE *handles, DWORD *index))
{
    if (!index)
        return E_INVALIDARG;
    *index = 0;
    if (!handles)
        return E_INVALIDARG;
    if (!n)
        return RPC_E_NO_SYNC;
    DWORD r = __aw_kernel32_WaitForMultipleObjectsEx(n, handles, (flags & COWAIT_WAITALL) != 0, ms,
                                                     (flags & COWAIT_ALERTABLE) != 0);
    if (r == WAIT_FAILED) {
        DWORD e = aw_get_last_error();
        return e ? (HRESULT)(0x80070000u | (e & 0xFFFFu)) : E_INVALIDARG;
    }
    if (r == WAIT_TIMEOUT)
        return RPC_S_CALLPENDING;
    *index = r; /* the index, or WAIT_ABANDONED_0 + index, or WAIT_IO_COMPLETION */
    return S_OK;
}
ALIAS(combase, CoWaitForMultipleHandles, __aw_ole32_CoWaitForMultipleHandles);

/* ---- initialization spies ---- */
#define MAX_SPIES 64
static pthread_mutex_t spy_lock = PTHREAD_MUTEX_INITIALIZER;
static void *spies[MAX_SPIES];

static void unk_call(void *unk, int slot)
{
    void **vtbl = *(void ***)unk;
    ((ULONG(WINAPI *)(void *))vtbl[slot])(unk); /* 1: AddRef, 2: Release */
}

API(ole32, HRESULT, CoRegisterInitializeSpy, (void *spy, uint64_t *cookie))
{
    if (!spy || !cookie)
        return E_INVALIDARG;
    pthread_mutex_lock(&spy_lock);
    int i = 0;
    while (i < MAX_SPIES && spies[i])
        i++;
    if (i < MAX_SPIES)
        spies[i] = spy;
    pthread_mutex_unlock(&spy_lock);
    if (i == MAX_SPIES)
        return E_OUTOFMEMORY;
    unk_call(spy, 1);
    *cookie = (uint64_t)i + 1;
    return S_OK;
}
ALIAS(combase, CoRegisterInitializeSpy, __aw_ole32_CoRegisterInitializeSpy);

API(ole32, HRESULT, CoRevokeInitializeSpy, (uint64_t cookie))
{
    void *spy = NULL;
    pthread_mutex_lock(&spy_lock);
    if (cookie >= 1 && cookie <= MAX_SPIES) {
        spy = spies[cookie - 1];
        spies[cookie - 1] = NULL;
    }
    pthread_mutex_unlock(&spy_lock);
    if (!spy)
        return E_INVALIDARG;
    unk_call(spy, 2);
    return S_OK;
}
ALIAS(combase, CoRevokeInitializeSpy, __aw_ole32_CoRevokeInitializeSpy);
