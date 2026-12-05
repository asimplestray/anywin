/* Win32 exports that were stubbed in a large engine's import set, checked on both architectures:
 *   kernel32  VerLanguageNameA/W, Get/SetProcessWorkingSetSize, K32EnumProcesses,
 *             GetFinalPathNameByHandleA, TrySubmitThreadpoolCallback
 *   user32    CharNextA/W, WaitForInputIdle, the touch-input handle calls
 *   advapi32  LookupAccountSidA/W, DuplicateToken, ImpersonateLoggedOnUser/RevertToSelf,
 *             SetEntriesInAclW, BuildTrusteeWithSidW, GetEffectiveRightsFromAclW
 *   ole32     CoGetApartmentType, CoGetObjectContext(IComThreadingInfo), CoTaskMemRealloc
 *   oleaut32  the SAFEARRAY set, VariantCopy (BSTRs and arrays), VarUI4FromStr
 * Prints "ok/FAIL <name>" and "done fails=N". Work directory: the current one. */
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <oleauto.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

static const IID iid_threading_info = {0x0000017E, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const IID iid_unknown = {0x00000000, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

static void CALLBACK simple_cb(PTP_CALLBACK_INSTANCE inst, void *ctx)
{
    (void)inst;
    InterlockedIncrement((LONG *)ctx);
}

static void kernel32_checks(void)
{
    char a[64];
    CHECK("VerLanguageNameA", VerLanguageNameA(0x0409, a, sizeof a) == 23 && !strcmp(a, "English (United States)"));
    WCHAR w[8];
    CHECK("VerLanguageNameW short buffer", VerLanguageNameW(0x0409, w, 8) == 24 && w[0] == 'E' && w[7] == 0);

    HANDLE self = GetCurrentProcess();
    SIZE_T mn = 0, mx = 0;
    CHECK("SetProcessWorkingSetSize kept",
          SetProcessWorkingSetSize(self, 1 << 20, 8 << 20) && GetProcessWorkingSetSize(self, &mn, &mx) &&
              mn == 1 << 20 && mx == 8 << 20);
    SetLastError(0);
    CHECK("SetProcessWorkingSetSize min > max",
          !SetProcessWorkingSetSize(self, 8 << 20, 1 << 20) && GetLastError() == ERROR_INVALID_PARAMETER);
    CHECK("SetProcessWorkingSetSize trim", SetProcessWorkingSetSize(self, (SIZE_T)-1, (SIZE_T)-1));

    static DWORD pids[16384];
    DWORD needed = 0, me = GetCurrentProcessId();
    int found = 0;
    CHECK("K32EnumProcesses", K32EnumProcesses(pids, sizeof pids, &needed) && needed && needed % 4 == 0 &&
                                  needed <= sizeof pids);
    for (DWORD i = 0; i < needed / 4; i++)
        found |= pids[i] == me;
    CHECK("K32EnumProcesses lists the caller", found);
    DWORD one[1];
    CHECK("K32EnumProcesses needed is what was stored", K32EnumProcesses(one, sizeof one, &needed) &&
                                                            needed == sizeof one);

    HANDLE f = CreateFileA("final_path_probe.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    char fp[1024];
    char tiny[4];
    WCHAR fw[1024];
    DWORD n = f != INVALID_HANDLE_VALUE ? GetFinalPathNameByHandleA(f, fp, sizeof fp, 0) : 0;
    CHECK("GetFinalPathNameByHandleA", n && n < sizeof fp && strlen(fp) == n && !strncmp(fp, "\\\\?\\", 4) &&
                                           strstr(fp, "final_path_probe.txt"));
    CHECK("GetFinalPathNameByHandleA short buffer", n && GetFinalPathNameByHandleA(f, tiny, sizeof tiny, 0) == n + 1);
    CHECK("GetFinalPathNameByHandleW same length", n && GetFinalPathNameByHandleW(f, fw, 1024, 0) == n);
    CloseHandle(f);
    DeleteFileA("final_path_probe.txt");

    static LONG ran;
    int submitted = 0;
    for (int i = 0; i < 16; i++)
        submitted += TrySubmitThreadpoolCallback(simple_cb, (void *)&ran, NULL) != 0;
    for (int t = 0; t < 500 && InterlockedCompareExchange(&ran, 0, 0) < 16; t++)
        Sleep(10);
    CHECK("TrySubmitThreadpoolCallback", submitted == 16 && ran == 16);
}

static void user32_checks(void)
{
    static const WCHAR ws[] = L"ab";
    CHECK("CharNextW", CharNextW(ws) == ws + 1 && CharNextW(ws + 2) == ws + 2);
    static const char us[] = "\xc3\xa9x"; /* U+00E9 in UTF-8, the runtime's ANSI form, then x */
    CHECK("CharNextA", CharNextA(us) == us + 2 && CharNextA(us + 2) == us + 3 && CharNextA(us + 3) == us + 3);
    CHECK("WaitForInputIdle returns at once", WaitForInputIdle(GetCurrentProcess(), INFINITE) == 0);
    TOUCHINPUT ti;
    SetLastError(0);
    CHECK("GetTouchInputInfo no handle", !GetTouchInputInfo((HTOUCHINPUT)1, 1, &ti, sizeof ti) &&
                                             GetLastError() == ERROR_INVALID_HANDLE);
    CHECK("CloseTouchInputHandle no handle", !CloseTouchInputHandle((HTOUCHINPUT)1));
}

static void advapi32_checks(void)
{
    HANDLE tok = NULL;
    BYTE tu[256];
    DWORD got = 0;
    CHECK("OpenProcessToken", OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &tok));
    CHECK("GetTokenInformation TokenUser", GetTokenInformation(tok, TokenUser, tu, sizeof tu, &got));
    PSID sid = ((TOKEN_USER *)tu)->User.Sid;

    WCHAR name[128], dom[128];
    DWORD cn = 0, cd = 0;
    SID_NAME_USE use = 0;
    SetLastError(0);
    CHECK("LookupAccountSidW sizes", !LookupAccountSidW(NULL, sid, NULL, &cn, NULL, &cd, &use) &&
                                         GetLastError() == ERROR_INSUFFICIENT_BUFFER && cn > 1 && cd > 1);
    DWORD need_n = cn;
    cn = 128;
    cd = 128;
    CHECK("LookupAccountSidW", LookupAccountSidW(NULL, sid, name, &cn, dom, &cd, &use) && cn == need_n - 1 &&
                                   lstrlenW(name) == (int)cn && lstrlenW(dom) == (int)cd && use == SidTypeUser);
    char an[128], ad[128], un[128];
    DWORD acn = 128, acd = 128, ul = 128;
    CHECK("LookupAccountSidA matches GetUserNameA",
          LookupAccountSidA(NULL, sid, an, &acn, ad, &acd, &use) && GetUserNameA(un, &ul) && !strcmp(an, un) &&
              strlen(an) == acn);
    BYTE other[16] = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0}; /* S-1-5-18, no account here */
    cn = 128;
    cd = 128;
    SetLastError(0);
    CHECK("LookupAccountSidW unmapped", !LookupAccountSidW(NULL, other, name, &cn, dom, &cd, &use) &&
                                            GetLastError() == ERROR_NONE_MAPPED);

    HANDLE dup = NULL;
    CHECK("DuplicateToken", DuplicateToken(tok, SecurityImpersonation, &dup) && dup);
    CloseHandle(dup);
    SetLastError(0);
    CHECK("DuplicateToken bad handle", !DuplicateToken((HANDLE)(ULONG_PTR)0x7ff0, SecurityImpersonation, &dup) &&
                                           GetLastError() == ERROR_INVALID_HANDLE);
    CHECK("ImpersonateLoggedOnUser / RevertToSelf", ImpersonateLoggedOnUser(tok) && RevertToSelf());

    /* deny FILE_WRITE_DATA to Everyone, grant read and write to the user: the denied right is gone */
    SID_IDENTIFIER_AUTHORITY world = {SECURITY_WORLD_SID_AUTHORITY};
    PSID everyone = NULL;
    AllocateAndInitializeSid(&world, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &everyone);
    EXPLICIT_ACCESS_W ea[2];
    memset(ea, 0, sizeof ea);
    ea[0].grfAccessPermissions = FILE_WRITE_DATA;
    ea[0].grfAccessMode = DENY_ACCESS;
    BuildTrusteeWithSidW(&ea[0].Trustee, everyone);
    ea[1].grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
    ea[1].grfAccessMode = GRANT_ACCESS;
    BuildTrusteeWithSidW(&ea[1].Trustee, sid);
    PACL acl = NULL;
    CHECK("SetEntriesInAclW", SetEntriesInAclW(2, ea, NULL, &acl) == ERROR_SUCCESS && acl);
    TRUSTEE_W t;
    BuildTrusteeWithSidW(&t, sid);
    ACCESS_MASK m = 0;
    CHECK("BuildTrusteeWithSidW", t.TrusteeForm == TRUSTEE_IS_SID && t.ptstrName == (LPWSTR)sid);
    CHECK("GetEffectiveRightsFromAclW", acl && GetEffectiveRightsFromAclW(acl, &t, &m) == ERROR_SUCCESS &&
                                            m == ((FILE_GENERIC_READ | FILE_GENERIC_WRITE) & ~FILE_WRITE_DATA));
    BuildTrusteeWithSidW(&t, other);
    CHECK("GetEffectiveRightsFromAclW other SID", acl && GetEffectiveRightsFromAclW(acl, &t, &m) == ERROR_SUCCESS &&
                                                      m == 0);
    CloseHandle(tok);
}

static void ole32_checks(void)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    APTTYPE at = APTTYPE_STA;
    APTTYPEQUALIFIER aq = APTTYPEQUALIFIER_IMPLICIT_MTA;
    CHECK("CoGetApartmentType", CoGetApartmentType(&at, &aq) == S_OK && at == APTTYPE_MTA &&
                                    aq == APTTYPEQUALIFIER_NONE);
    IComThreadingInfo *ti = NULL;
    IUnknown *u1 = NULL, *u2 = NULL;
    CHECK("CoGetObjectContext IComThreadingInfo",
          CoGetObjectContext(&iid_threading_info, (void **)&ti) == S_OK && ti);
    if (ti) {
        APTTYPE at2 = APTTYPE_STA;
        THDTYPE tt = THDTYPE_PROCESSMESSAGES;
        GUID g1, g2;
        CHECK("IComThreadingInfo types", IComThreadingInfo_GetCurrentApartmentType(ti, &at2) == S_OK &&
                                             at2 == APTTYPE_MTA &&
                                             IComThreadingInfo_GetCurrentThreadType(ti, &tt) == S_OK &&
                                             tt == THDTYPE_BLOCKMESSAGES);
        CHECK("IComThreadingInfo logical thread id",
              IComThreadingInfo_GetCurrentLogicalThreadId(ti, &g1) == S_OK &&
                  IComThreadingInfo_GetCurrentLogicalThreadId(ti, &g2) == S_OK && IsEqualGUID(&g1, &g2));
        CHECK("IComThreadingInfo identity",
              IComThreadingInfo_QueryInterface(ti, &iid_unknown, (void **)&u1) == S_OK &&
                  CoGetObjectContext(&iid_unknown, (void **)&u2) == S_OK && u1 == u2);
        if (u1)
            IUnknown_Release(u1);
        if (u2)
            IUnknown_Release(u2);
        IComThreadingInfo_Release(ti);
    }
    char *p = CoTaskMemAlloc(4);
    if (p)
        memcpy(p, "abc", 4);
    p = CoTaskMemRealloc(p, 4096);
    CHECK("CoTaskMemRealloc grows", p && !strcmp(p, "abc"));
    CHECK("CoTaskMemRealloc to 0 frees", CoTaskMemRealloc(p, 0) == NULL);
}

static void oleaut32_checks(void)
{
    /* dimension 1: 3 elements from 1; dimension 2: 4 elements from 10 */
    SAFEARRAYBOUND b[2] = {{3, 1}, {4, 10}};
    SAFEARRAY *sa = SafeArrayCreate(VT_I4, 2, b);
    LONG lb1 = 0, ub1 = 0, lb2 = 0, ub2 = 0, ub3 = 0;
    CHECK("SafeArrayCreate", sa && SafeArrayGetDim(sa) == 2 && sa->cbElements == 4);
    if (!sa)
        return;
    CHECK("SafeArrayGetLBound/UBound per dimension",
          SafeArrayGetLBound(sa, 1, &lb1) == S_OK && lb1 == 1 && SafeArrayGetUBound(sa, 1, &ub1) == S_OK &&
              ub1 == 3 && SafeArrayGetLBound(sa, 2, &lb2) == S_OK && lb2 == 10 &&
              SafeArrayGetUBound(sa, 2, &ub2) == S_OK && ub2 == 13);
    CHECK("SafeArrayGetUBound bad dimension", SafeArrayGetUBound(sa, 3, &ub3) == DISP_E_BADINDEX);
    LONG idx[2] = {2, 11}, v = 42, *data = NULL;
    void *pv = NULL;
    CHECK("SafeArrayPutElement / PtrOfIndex", SafeArrayPutElement(sa, idx, &v) == S_OK &&
                                                  SafeArrayPtrOfIndex(sa, idx, &pv) == S_OK && *(LONG *)pv == 42);
    /* the first dimension varies fastest: (2 - 1) + (11 - 10) * 3 */
    CHECK("SafeArray element order", SafeArrayAccessData(sa, (void **)&data) == S_OK && data[4] == 42);
    CHECK("SafeArrayDestroy locked", SafeArrayDestroy(sa) == DISP_E_ARRAYISLOCKED);
    CHECK("SafeArrayUnaccessData", SafeArrayUnaccessData(sa) == S_OK && SafeArrayUnaccessData(sa) == E_UNEXPECTED);
    LONG bad[2] = {4, 11};
    CHECK("SafeArrayPutElement out of bounds", SafeArrayPutElement(sa, bad, &v) == DISP_E_BADINDEX);
    CHECK("SafeArrayDestroy", SafeArrayDestroy(sa) == S_OK);

    SAFEARRAY *i2 = SafeArrayCreateVector(VT_I2, 0, 3);
    CHECK("SafeArrayCreateVector VT_I2 element size", i2 && i2->cbElements == 2);
    SafeArrayDestroy(i2);
    SAFEARRAY *empty = SafeArrayCreateVector(VT_UI1, 0, 0);
    LONG eu = 0;
    CHECK("SafeArrayCreateVector empty", empty && SafeArrayGetUBound(empty, 1, &eu) == S_OK && eu == -1);
    SafeArrayDestroy(empty);

    SAFEARRAY *bs = SafeArrayCreateVector(VT_BSTR, 0, 2);
    BSTR s = SysAllocStringLen(L"a\0b", 3), *bd = NULL;
    LONG one = 1;
    CHECK("SafeArrayCreateVector VT_BSTR element size", bs && bs->cbElements == sizeof(BSTR));
    CHECK("SafeArrayPutElement BSTR is copied",
          bs && SafeArrayPutElement(bs, &one, s) == S_OK && SafeArrayAccessData(bs, (void **)&bd) == S_OK &&
              bd[1] && bd[1] != s && SysStringLen(bd[1]) == 3 && !memcmp(bd[1], L"a\0b", 6) && !bd[0]);
    if (bd)
        SafeArrayUnaccessData(bs);
    SysFreeString(s);

    VARIANT v1, v2;
    VariantInit(&v1);
    VariantInit(&v2);
    V_VT(&v1) = VT_ARRAY | VT_BSTR;
    V_ARRAY(&v1) = bs;
    BSTR *cd = NULL;
    CHECK("VariantCopy array is deep",
          VariantCopy(&v2, &v1) == S_OK && V_VT(&v2) == (VT_ARRAY | VT_BSTR) && V_ARRAY(&v2) != bs &&
              SafeArrayAccessData(V_ARRAY(&v2), (void **)&cd) == S_OK && cd[1] != bd[1] && SysStringLen(cd[1]) == 3);
    if (cd)
        SafeArrayUnaccessData(V_ARRAY(&v2));
    CHECK("VariantClear destroys arrays", VariantClear(&v2) == S_OK && VariantClear(&v1) == S_OK &&
                                              V_VT(&v1) == VT_EMPTY);

    V_VT(&v1) = VT_BSTR;
    V_BSTR(&v1) = SysAllocStringLen(L"x\0y", 3);
    BSTR orig = V_BSTR(&v1);
    CHECK("VariantCopy BSTR keeps its length", VariantCopy(&v2, &v1) == S_OK && V_BSTR(&v2) != orig &&
                                                   SysStringLen(V_BSTR(&v2)) == 3);
    CHECK("VariantCopy onto itself", VariantCopy(&v1, &v1) == S_OK && V_BSTR(&v1) == orig);
    VariantClear(&v1);
    VariantClear(&v2);

    ULONG u = 0;
    CHECK("VarUI4FromStr", VarUI4FromStr(L" 4294967295 ", 0, 0, &u) == S_OK && u == 0xFFFFFFFFu);
    CHECK("VarUI4FromStr overflow", VarUI4FromStr(L"4294967296", 0, 0, &u) == DISP_E_OVERFLOW &&
                                        VarUI4FromStr(L"-1", 0, 0, &u) == DISP_E_OVERFLOW);
    CHECK("VarUI4FromStr not a number", VarUI4FromStr(L"12x", 0, 0, &u) == DISP_E_TYPEMISMATCH);
}

int main(void)
{
    kernel32_checks();
    user32_checks();
    advapi32_checks();
    ole32_checks();
    oleaut32_checks();
    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
