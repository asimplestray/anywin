/* oleaut32 error info: CreateErrorInfo, SetErrorInfo, GetErrorInfo (per-thread, reference handover).
 * Built twice: by name, and with -DUSE_ORD importing ordinals 200/201/202. */
#define COBJMACROS
#include <windows.h>
#include <oleauto.h>
#include <stdio.h>
#include <string.h>

#ifdef USE_ORD
HRESULT WINAPI ord200(ULONG, IErrorInfo **);
HRESULT WINAPI ord201(ULONG, IErrorInfo *);
HRESULT WINAPI ord202(ICreateErrorInfo **);
#define GetErrorInfo ord200
#define SetErrorInfo ord201
#define CreateErrorInfo ord202
#endif

static int fails;
#define CHECK(c) do { if (c) printf("ok %s\n", #c); else { printf("FAIL %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

static DWORD WINAPI other_thread(void *p)
{
    IErrorInfo *e = (IErrorInfo *)1;
    HRESULT hr = GetErrorInfo(0, &e); /* the main thread's object is not visible here */
    *(int *)p = hr == S_FALSE && e == NULL;
    return 0;
}

int main(void)
{
    IErrorInfo *ei = (IErrorInfo *)1;
    CHECK(GetErrorInfo(0, &ei) == S_FALSE && ei == NULL);

    ICreateErrorInfo *cei = NULL;
    CHECK(CreateErrorInfo(&cei) == S_OK && cei);
    CHECK(CreateErrorInfo(NULL) == E_INVALIDARG);

    /* an empty object */
    IErrorInfo *e0 = NULL;
    CHECK(ICreateErrorInfo_QueryInterface(cei, &IID_IErrorInfo, (void **)&e0) == S_OK && e0);
    GUID g = {1, 2, 3, {4, 5, 6, 7, 8, 9, 10, 11}}, g2;
    BSTR s = (BSTR)1;
    CHECK(IErrorInfo_GetSource(e0, &s) == S_OK && s == NULL);
    CHECK(IErrorInfo_GetGUID(e0, &g2) == S_OK && g2.Data1 == 0 && g2.Data2 == 0);

    CHECK(ICreateErrorInfo_SetGUID(cei, &g) == S_OK);
    CHECK(ICreateErrorInfo_SetSource(cei, L"Src.Class") == S_OK);
    CHECK(ICreateErrorInfo_SetDescription(cei, L"it failed") == S_OK);
    CHECK(ICreateErrorInfo_SetHelpFile(cei, L"help.chm") == S_OK);
    CHECK(ICreateErrorInfo_SetHelpContext(cei, 4242) == S_OK);

    /* both interfaces are one object: QueryInterface round trips and IUnknown identity */
    IUnknown *u1 = NULL, *u2 = NULL;
    ICreateErrorInfo *cei2 = NULL;
    CHECK(IErrorInfo_QueryInterface(e0, &IID_IUnknown, (void **)&u1) == S_OK);
    CHECK(ICreateErrorInfo_QueryInterface(cei, &IID_IUnknown, (void **)&u2) == S_OK);
    CHECK(u1 == u2 && (void *)u1 == (void *)e0);
    CHECK(IErrorInfo_QueryInterface(e0, &IID_ICreateErrorInfo, (void **)&cei2) == S_OK && cei2 == cei);
    void *none = (void *)1;
    CHECK(IErrorInfo_QueryInterface(e0, &IID_IDispatch, &none) == E_NOINTERFACE && none == NULL);
    IUnknown_Release(u1);
    IUnknown_Release(u2);
    ICreateErrorInfo_Release(cei2);

    /* reference counting: cei(1) + e0(1) + the three released above are balanced */
    ICreateErrorInfo_AddRef(cei);
    CHECK(ICreateErrorInfo_Release(cei) == 2);

    CHECK(SetErrorInfo(0, e0) == S_OK); /* the thread slot takes its own reference */
    CHECK(SetErrorInfo(1, e0) == E_INVALIDARG);

    IErrorInfo *got = NULL;
    CHECK(GetErrorInfo(0, &got) == S_OK && got == e0); /* hands over the slot's reference */
    CHECK(GetErrorInfo(0, &ei) == S_FALSE && ei == NULL); /* and clears it */

    GUID gg;
    CHECK(IErrorInfo_GetGUID(got, &gg) == S_OK && !memcmp(&gg, &g, sizeof g));
    BSTR src = NULL, desc = NULL, hf = NULL;
    DWORD hc = 0;
    CHECK(IErrorInfo_GetSource(got, &src) == S_OK && src && !wcscmp(src, L"Src.Class") && SysStringLen(src) == 9);
    CHECK(IErrorInfo_GetDescription(got, &desc) == S_OK && !wcscmp(desc, L"it failed"));
    CHECK(IErrorInfo_GetHelpFile(got, &hf) == S_OK && !wcscmp(hf, L"help.chm"));
    CHECK(IErrorInfo_GetHelpContext(got, &hc) == S_OK && hc == 4242);
    CHECK(src != desc); /* each call returns its own copy */
    SysFreeString(src);
    SysFreeString(desc);
    SysFreeString(hf);

    /* replacing a string, and a NULL string clears it */
    CHECK(ICreateErrorInfo_SetDescription(cei, L"second") == S_OK);
    CHECK(IErrorInfo_GetDescription(got, &desc) == S_OK && !wcscmp(desc, L"second"));
    SysFreeString(desc);
    CHECK(ICreateErrorInfo_SetDescription(cei, NULL) == S_OK);
    CHECK(IErrorInfo_GetDescription(got, &desc) == S_OK && desc == NULL);

    /* SetErrorInfo replaces (and releases) the previous object; NULL clears */
    ICreateErrorInfo *c2 = NULL;
    CHECK(CreateErrorInfo(&c2) == S_OK);
    IErrorInfo *e2 = NULL;
    ICreateErrorInfo_QueryInterface(c2, &IID_IErrorInfo, (void **)&e2);
    CHECK(SetErrorInfo(0, got) == S_OK);
    CHECK(SetErrorInfo(0, e2) == S_OK);        /* got is released by the slot */
    CHECK(SetErrorInfo(0, NULL) == S_OK);      /* e2 released by the slot */
    CHECK(GetErrorInfo(0, &ei) == S_FALSE && ei == NULL);

    /* the slot's reference is real: after SetErrorInfo the caller may drop its own */
    CHECK(SetErrorInfo(0, e2) == S_OK);
    ICreateErrorInfo_Release(c2);
    IErrorInfo_Release(e2);
    CHECK(GetErrorInfo(0, &ei) == S_OK && ei == e2);
    CHECK(IErrorInfo_Release(ei) == 0); /* last reference: the object is gone */

    /* per-thread */
    CHECK(SetErrorInfo(0, got) == S_OK);
    int other_ok = 0;
    HANDLE t = CreateThread(NULL, 0, other_thread, &other_ok, 0, NULL);
    WaitForSingleObject(t, 5000);
    CloseHandle(t);
    CHECK(other_ok);
    CHECK(GetErrorInfo(0, &ei) == S_OK && ei == got);
    IErrorInfo_Release(ei);
    ICreateErrorInfo_Release(cei);

    printf("errorinfo_probe: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
