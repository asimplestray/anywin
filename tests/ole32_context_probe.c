/* ole32 object context, COM waits, initialization spies and memory (runtime/ole32_context.c,
 * runtime/com.c):
 *  - CoGetContextToken gives the same nonzero token on every thread (one apartment) and is the
 *    object CoGetObjectContext returns; that object answers IUnknown and IContextCallback, not
 *    other interfaces, and IContextCallback::ContextCallback runs the callback with its data and
 *    returns its HRESULT;
 *  - CoWaitForMultipleHandles: the index of the signaled handle, RPC_S_CALLPENDING on a timeout,
 *    COWAIT_WAITALL, E_INVALIDARG for a NULL index or handle array, RPC_E_NO_SYNC for no handles;
 *  - CoRegisterInitializeSpy holds a reference until CoRevokeInitializeSpy; a bad cookie fails;
 *  - CoTaskMemRealloc grows a block keeping its bytes and frees it for a size of 0;
 *  - SysAllocStringByteLen keeps the byte count (SysStringByteLen) and terminates the string.
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <string.h>


static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static const GUID iid_unknown = {0x00000000, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID iid_context_callback = {0x000001DA, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID iid_marshal = {0x00000003, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

typedef HRESULT(WINAPI *QI)(void *, const GUID *, void **);
typedef ULONG(WINAPI *REFFN)(void *);
typedef HRESULT(WINAPI *CALLFN)(void *data);
typedef HRESULT(WINAPI *CTXCB)(void *, CALLFN, void *, const GUID *, int, void *);

static HRESULT WINAPI callback(void *data)
{
    *(int *)data += 41;
    return 0x12345;
}

static volatile ULONG_PTR other_token;
static DWORD WINAPI token_thread(void *arg)
{
    (void)arg;
    ULONG_PTR t = 0;
    if (CoGetContextToken(&t) == S_OK)
        other_token = t;
    return 0;
}

/* a minimal IUnknown counting its references */
static LONG spy_refs = 1;
static HRESULT WINAPI spy_qi(void *s, const GUID *iid, void **out)
{
    (void)iid;
    *out = s;
    return S_OK;
}
static ULONG WINAPI spy_addref(void *s) { (void)s; return (ULONG)InterlockedIncrement(&spy_refs); }
static ULONG WINAPI spy_release(void *s) { (void)s; return (ULONG)InterlockedDecrement(&spy_refs); }
static void *spy_vtbl[] = {(void *)spy_qi, (void *)spy_addref, (void *)spy_release, 0, 0, 0, 0};
static struct { void **vtbl; } spy = {spy_vtbl};

static DWORD WINAPI set_later(void *ev)
{
    Sleep(50);
    SetEvent((HANDLE)ev);
    return 0;
}

int main(void)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    /* ---- contexts ---- */
    ULONG_PTR token = 0;
    check(CoGetContextToken(&token) == S_OK && token != 0, "CoGetContextToken");
    check(CoGetContextToken(NULL) == E_POINTER, "CoGetContextToken(NULL)");
    HANDLE th = CreateThread(NULL, 0, token_thread, NULL, 0, NULL);
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    check(other_token == token, "same token on another thread");
    void *ctx = NULL;
    check(CoGetObjectContext(&iid_context_callback, &ctx) == S_OK && ctx == (void *)token,
          "CoGetObjectContext(IContextCallback) is the token's object");
    if (ctx) {
        void **vtbl = *(void ***)ctx;
        int data = 1;
        HRESULT hr = ((CTXCB)vtbl[3])(ctx, callback, &data, &iid_unknown, 2, NULL);
        check(hr == 0x12345 && data == 42, "ContextCallback runs the callback");
        void *unk = NULL;
        check(((QI)vtbl[0])(ctx, &iid_unknown, &unk) == S_OK && unk == ctx, "QueryInterface(IUnknown)");
        if (unk)
            ((REFFN)vtbl[2])(unk);
        void *m = (void *)1;
        check(((QI)vtbl[0])(ctx, &iid_marshal, &m) == E_NOINTERFACE && m == NULL, "QueryInterface(other)");
        ((REFFN)vtbl[2])(ctx);
    }
    void *bad = (void *)1;
    check(CoGetObjectContext(&iid_marshal, &bad) == E_NOINTERFACE && bad == NULL, "CoGetObjectContext(other)");

    /* ---- CoWaitForMultipleHandles ---- */
    HANDLE ev[2] = {CreateEventW(NULL, TRUE, FALSE, NULL), CreateEventW(NULL, TRUE, FALSE, NULL)};
    DWORD idx = 77;
    HRESULT hr = CoWaitForMultipleHandles(0, 20, 2, ev, &idx);
    check(hr == RPC_S_CALLPENDING, "timeout: RPC_S_CALLPENDING");
    SetEvent(ev[1]);
    hr = CoWaitForMultipleHandles(0, 1000, 2, ev, &idx);
    check(hr == S_OK && idx == 1, "index of the signaled handle");
    hr = CoWaitForMultipleHandles(COWAIT_WAITALL, 20, 2, ev, &idx);
    check(hr == RPC_S_CALLPENDING, "WAITALL with one unsignaled");
    th = CreateThread(NULL, 0, set_later, ev[0], 0, NULL);
    hr = CoWaitForMultipleHandles(COWAIT_WAITALL, 5000, 2, ev, &idx);
    check(hr == S_OK && idx == 0, "WAITALL once both are signaled");
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    check(CoWaitForMultipleHandles(0, 0, 2, ev, NULL) == E_INVALIDARG, "NULL index");
    check(CoWaitForMultipleHandles(0, 0, 2, NULL, &idx) == E_INVALIDARG, "NULL handles");
    check(CoWaitForMultipleHandles(0, 0, 0, ev, &idx) == RPC_E_NO_SYNC, "no handles");
    CloseHandle(ev[0]);
    CloseHandle(ev[1]);

    /* ---- initialization spies ---- */
    ULARGE_INTEGER cookie = {{0}};
    check(CoRegisterInitializeSpy((IInitializeSpy *)&spy, &cookie) == S_OK && spy_refs == 2,
          "CoRegisterInitializeSpy takes a reference");
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    CoUninitialize();
    check(CoRevokeInitializeSpy(cookie) == S_OK && spy_refs == 1, "CoRevokeInitializeSpy releases it");
    check(CoRevokeInitializeSpy(cookie) == E_INVALIDARG, "revoking twice fails");

    /* ---- memory ---- */
    char *p = CoTaskMemAlloc(4);
    memcpy(p, "abc", 4);
    p = CoTaskMemRealloc(p, 4096);
    check(p && !strcmp(p, "abc"), "CoTaskMemRealloc keeps the bytes");
    check(CoTaskMemRealloc(p, 0) == NULL, "CoTaskMemRealloc(p, 0) frees");
    BSTR b = SysAllocStringByteLen("xyz", 3);
    check(b && SysStringByteLen(b) == 3 && SysStringLen(b) == 1 && !memcmp(b, "xyz", 4) && ((BYTE *)b)[4] == 0,
          "SysAllocStringByteLen");
    SysFreeString(b);
    b = SysAllocStringByteLen(NULL, 6);
    check(b && SysStringByteLen(b) == 6 && b[3] == 0, "SysAllocStringByteLen(NULL, n)");
    SysFreeString(b);

    CoUninitialize();
    printf("done fails=%d\n", fails);
    return fails != 0;
}
