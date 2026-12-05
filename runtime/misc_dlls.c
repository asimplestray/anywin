/* Small entry points of several system DLLs that have no home file of their own:
 * crypt32 (certificate stores: always empty), ole32, rpcrt4, oleaut32 (VARIANT), propsys,
 * shell32 (ExtractIconExW), setupapi (configuration manager: no device nodes). */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <math.h>
#include <unistd.h>

HRESULT WINAPI __aw_shell32_SHGetFolderPathW(HWND hwnd, int csidl, HANDLE token, DWORD flags, WCHAR *path);

#define S_OK 0
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define E_POINTER ((HRESULT)0x80004003u)
#define DISP_E_TYPEMISMATCH ((HRESULT)0x80020005u)
#define DISP_E_BADVARTYPE ((HRESULT)0x80020008u)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154u)
#define STRSAFE_E_INSUFFICIENT_BUFFER ((HRESULT)0x8007007Au)
#define CRYPT_E_NOT_FOUND 0x80092004u

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_L;

/* ======================================================================== */
/* crypt32: certificate stores are always empty                              */
/* ======================================================================== */
#define CERT_STORE_MAGIC 0x43455254u
struct cert_store {
    DWORD magic;
};

API(crypt32, void *, CertOpenStore, (const void *provider, DWORD enc, ULONG_PTR prov, DWORD flags, const void *para))
{
    (void)provider;
    (void)enc;
    (void)prov;
    (void)flags;
    (void)para;
    struct cert_store *s = calloc(1, sizeof *s);
    if (!s) {
        aw_set_last_error(8);
        return NULL;
    }
    s->magic = CERT_STORE_MAGIC;
    aw_set_last_error(0);
    return s;
}

API(crypt32, BOOL, CertCloseStore, (void *store, DWORD flags))
{
    (void)flags;
    struct cert_store *s = store;
    if (!s || s->magic != CERT_STORE_MAGIC) {
        aw_set_last_error(6);
        return FALSE;
    }
    s->magic = 0;
    free(s);
    return TRUE;
}

API(crypt32, BOOL, CertAddStoreToCollection, (void *coll, void *sibling, DWORD flags, DWORD priority))
{
    (void)flags;
    (void)priority;
    struct cert_store *c = coll, *s = sibling;
    if (!c || !s || c->magic != CERT_STORE_MAGIC || s->magic != CERT_STORE_MAGIC) {
        aw_set_last_error(87);
        return FALSE;
    }
    return TRUE; /* both are empty, so is the collection */
}

/* end of enumeration: NULL with CRYPT_E_NOT_FOUND, as Windows ends it */
API(crypt32, void *, CertEnumCertificatesInStore, (void *store, void *prev))
{
    (void)prev;
    aw_set_last_error(store ? CRYPT_E_NOT_FOUND : 6);
    return NULL;
}

API(crypt32, void *, CertEnumCRLsInStore, (void *store, void *prev))
{
    (void)prev;
    aw_set_last_error(store ? CRYPT_E_NOT_FOUND : 6);
    return NULL;
}

API(crypt32, BOOL, CertFreeCertificateContext, (void *ctx)) { (void)ctx; return TRUE; }
API(crypt32, BOOL, CertFreeCRLContext, (void *ctx)) { (void)ctx; return TRUE; }

/* A store holds no certificate, so a search ends the way an exhausted one does on Windows:
 * NULL with CRYPT_E_NOT_FOUND (ERROR_INVALID_HANDLE for a store that is not one). */
API(crypt32, void *, CertFindCertificateInStore,
    (void *store, DWORD enc, DWORD flags, DWORD type, const void *para, void *prev))
{
    (void)enc;
    (void)flags;
    (void)type;
    (void)para;
    (void)prev;
    struct cert_store *s = store;
    aw_set_last_error(s && s->magic == CERT_STORE_MAGIC ? CRYPT_E_NOT_FOUND : 6);
    return NULL;
}

/* No certificate context can exist, so no property can be read: a null context is a bad
 * parameter, any other pointer is a context Windows would not know a property of. */
int aw_cert_prop_get(const void *ctx, DWORD id, void *data, DWORD *cb, BOOL *ok);
API(crypt32, BOOL, CertGetCertificateContextProperty, (const void *ctx, DWORD id, void *data, DWORD *cb))
{
    BOOL ok;
    if (ctx && aw_cert_prop_get(ctx, id, data, cb, &ok)) /* ncrypt.c: properties set by the program */
        return ok;
    aw_set_last_error(ctx ? CRYPT_E_NOT_FOUND : 87);
    return FALSE;
}

/* no certificate context can exist, so there is never an extension to read */
API(crypt32, BOOL, CertGetEnhancedKeyUsage, (const void *ctx, DWORD flags, void *usage, DWORD *cb))
{
    (void)ctx;
    (void)flags;
    (void)usage;
    (void)cb;
    aw_set_last_error(CRYPT_E_NOT_FOUND);
    return FALSE;
}

/* ======================================================================== */
/* ole32                                                                     */
/* ======================================================================== */
HRESULT WINAPI __aw_ole32_StringFromCLSID(const GUID_L *id, WCHAR **out);
LONG WINAPI __aw_advapi32_RegOpenKeyExW(HKEY hkey, LPCWSTR sub, DWORD opts, DWORD sam, HKEY *out);
LONG WINAPI __aw_advapi32_RegQueryValueExW(HKEY hkey, LPCWSTR name, DWORD *reserved, DWORD *type, BYTE *data,
                                           DWORD *cb);
LONG WINAPI __aw_advapi32_RegCloseKey(HKEY hkey);

API(ole32, HRESULT, CoInitializeSecurity,
    (void *sd, LONG nsvc, void *svc, void *r1, DWORD level, DWORD imp, void *auth, DWORD caps, void *r3))
{
    (void)sd; (void)nsvc; (void)svc; (void)r1; (void)level; (void)imp; (void)auth; (void)caps; (void)r3;
    return S_OK; /* in-process objects only: there is no RPC security to configure */
}

API(ole32, HRESULT, CoSetProxyBlanket,
    (void *proxy, DWORD authn, DWORD authz, WCHAR *server, DWORD level, DWORD imp, void *auth, DWORD caps))
{
    (void)authn; (void)authz; (void)server; (void)level; (void)imp; (void)auth; (void)caps;
    return proxy ? S_OK : E_INVALIDARG;
}

/* default value of HKCR\CLSID\{id}\ProgID */
API(ole32, HRESULT, ProgIDFromCLSID, (const GUID_L *id, WCHAR **out))
{
    if (!id || !out)
        return E_POINTER;
    WCHAR *guid = NULL;
    if (__aw_ole32_StringFromCLSID(id, &guid) != 0 || !guid)
        return E_OUTOFMEMORY;
    WCHAR path[128];
    static const char pre[] = "CLSID\\";
    size_t n = 0;
    for (; pre[n]; n++)
        path[n] = (WCHAR)pre[n];
    size_t gl = aw_wcslen(guid);
    memcpy(path + n, guid, gl * sizeof(WCHAR));
    n += gl;
    static const char post[] = "\\ProgID";
    for (size_t i = 0; post[i]; i++)
        path[n++] = (WCHAR)post[i];
    path[n] = 0;
    free(guid);
    HKEY k = NULL;
    HRESULT hr = REGDB_E_CLASSNOTREG;
    if (__aw_advapi32_RegOpenKeyExW((HKEY)(uintptr_t)0x80000000u, path, 0, 0x20019, &k) == 0) {
        DWORD type = 0, cb = 0;
        if (__aw_advapi32_RegQueryValueExW(k, NULL, NULL, &type, NULL, &cb) == 0 && type == 1 && cb >= 2) {
            WCHAR *s = malloc(cb + sizeof(WCHAR)); /* CoTaskMemAlloc is malloc */
            if (!s) {
                hr = E_OUTOFMEMORY;
            } else if (__aw_advapi32_RegQueryValueExW(k, NULL, NULL, &type, (BYTE *)s, &cb) == 0) {
                s[cb / sizeof(WCHAR)] = 0;
                *out = s;
                hr = S_OK;
            } else {
                free(s);
            }
        }
        __aw_advapi32_RegCloseKey(k);
    }
    return hr;
}

/* ======================================================================== */
/* rpcrt4: UUID strings                                                      */
/* ======================================================================== */
#define RPC_S_INVALID_STRING_UUID 1705

static void uuid_format(const GUID_L *u, char *out)
{
    snprintf(out, 37, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", u->d1, u->d2, u->d3, u->d4[0], u->d4[1],
             u->d4[2], u->d4[3], u->d4[4], u->d4[5], u->d4[6], u->d4[7]);
}

static int uuid_parse(const char *s, GUID_L *u)
{
    static const int dashes[] = {8, 13, 18, 23};
    if (strlen(s) != 36)
        return 0;
    for (int i = 0; i < 36; i++) {
        int d = i == 8 || i == 13 || i == 18 || i == 23;
        if (d ? s[i] != '-' : !isxdigit((unsigned char)s[i]))
            return 0;
    }
    (void)dashes;
    unsigned a, b, c, e[8];
    if (sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a, &b, &c, &e[0], &e[1], &e[2], &e[3], &e[4], &e[5], &e[6],
               &e[7]) != 11)
        return 0;
    u->d1 = a;
    u->d2 = (uint16_t)b;
    u->d3 = (uint16_t)c;
    for (int i = 0; i < 8; i++)
        u->d4[i] = (uint8_t)e[i];
    return 1;
}

API(rpcrt4, LONG, UuidToStringW, (const GUID_L *u, WCHAR **out))
{
    GUID_L nil = {0};
    char t[40];
    uuid_format(u ? u : &nil, t);
    WCHAR *w = malloc(37 * sizeof(WCHAR));
    if (!out || !w) {
        free(w);
        return 14; /* RPC_S_OUT_OF_MEMORY */
    }
    for (int i = 0; i < 37; i++)
        w[i] = (WCHAR)(unsigned char)t[i];
    *out = w;
    return 0;
}

API(rpcrt4, LONG, UuidToStringA, (const GUID_L *u, char **out))
{
    GUID_L nil = {0};
    char *s = malloc(37);
    if (!out || !s) {
        free(s);
        return 14;
    }
    uuid_format(u ? u : &nil, s);
    *out = s;
    return 0;
}

API(rpcrt4, LONG, UuidFromStringW, (const WCHAR *str, GUID_L *u))
{
    if (!u)
        return RPC_S_INVALID_STRING_UUID;
    if (!str) {
        memset(u, 0, sizeof *u);
        return 0;
    }
    char t[64];
    size_t n = aw_wcslen(str);
    if (n != 36)
        return RPC_S_INVALID_STRING_UUID;
    for (size_t i = 0; i < n; i++)
        t[i] = str[i] < 0x80 ? (char)str[i] : '?';
    t[n] = 0;
    return uuid_parse(t, u) ? 0 : RPC_S_INVALID_STRING_UUID;
}

API(rpcrt4, LONG, UuidFromStringA, (const char *str, GUID_L *u))
{
    if (!u)
        return RPC_S_INVALID_STRING_UUID;
    if (!str) {
        memset(u, 0, sizeof *u);
        return 0;
    }
    return uuid_parse(str, u) ? 0 : RPC_S_INVALID_STRING_UUID;
}

API(rpcrt4, LONG, RpcStringFreeW, (WCHAR **s))
{
    if (s) {
        free(*s);
        *s = NULL;
    }
    return 0;
}

API(rpcrt4, LONG, RpcStringFreeA, (char **s))
{
    if (s) {
        free(*s);
        *s = NULL;
    }
    return 0;
}

/* ======================================================================== */
/* oleaut32: VARIANT                                                         */
/* ======================================================================== */
enum { VT_EMPTY = 0, VT_NULL = 1, VT_BSTR = 8, VT_DISPATCH = 9, VT_ERROR = 10, VT_VARIANT = 12, VT_UNKNOWN = 13,
       VT_DECIMAL = 14, VT_RECORD = 36, VT_I2 = 2, VT_I4 = 3, VT_R4 = 4, VT_R8 = 5, VT_CY = 6, VT_DATE = 7,
       VT_BOOL = 11, VT_I1 = 16, VT_UI1 = 17, VT_UI2 = 18, VT_UI4 = 19, VT_I8 = 20, VT_UI8 = 21, VT_INT = 22,
       VT_UINT = 23, VT_LPWSTR = 31, VT_BYREF = 0x4000, VT_ARRAY = 0x2000, VT_VECTOR = 0x1000 };

void WINAPI __aw_oleaut32_SysFreeString(WCHAR *bstr);

API(oleaut32, void, VariantInit, (void *v))
{
    if (v)
        memset(v, 0, AW_VARIANT_SIZE);
    /* VARIANT: vt at +0, three reserved words, the union at +8 (16 bytes on x64, 8 on x86) */
}

static int variant_type_ok(unsigned vt)
{
    unsigned base = vt & 0xfff;
    if (vt & VT_VECTOR)
        return 0;
    if (base == 15 || (base >= 32 && base <= 35) || base > 38)
        return 0;
    return base != VT_VARIANT || (vt & (VT_BYREF | VT_ARRAY));
}

HRESULT WINAPI __aw_oleaut32_SafeArrayDestroy(void *psa);

/* Frees what the VARIANT owns (a BSTR, a COM reference, a SAFEARRAY) and makes it VT_EMPTY. A
 * locked array cannot be destroyed: the error is returned and the VARIANT is left as it was. */
API(oleaut32, HRESULT, VariantClear, (void *v))
{
    if (!v)
        return E_INVALIDARG;
    uint8_t *p = v;
    uint16_t vt = *(uint16_t *)p;
    if (!variant_type_ok(vt))
        return DISP_E_BADVARTYPE;
    if ((vt & (VT_BYREF | VT_ARRAY)) == VT_ARRAY) {
        void *sa = *(void **)(p + 8);
        HRESULT hr = sa ? __aw_oleaut32_SafeArrayDestroy(sa) : S_OK;
        if (hr != S_OK)
            return hr;
    } else if (!(vt & (VT_BYREF | VT_ARRAY))) {
        void *ptr = *(void **)(p + 8);
        if (vt == VT_BSTR) {
            __aw_oleaut32_SysFreeString(ptr);
        } else if ((vt == VT_UNKNOWN || vt == VT_DISPATCH) && ptr) {
            void **vtbl = *(void ***)ptr;
            ((ULONG(WINAPI *)(void *))vtbl[2])(ptr); /* IUnknown::Release */
        }
    }
    *(uint16_t *)p = VT_EMPTY;
    return S_OK;
}

/* ======================================================================== */
/* propsys: VariantToString                                                  */
/* ======================================================================== */
API(propsys, HRESULT, VariantToString, (const void *var, WCHAR *out, UINT cch))
{
    if (!var || !out || !cch)
        return E_INVALIDARG;
    const uint8_t *p = var;
    uint16_t vt = *(const uint16_t *)p;
    char tmp[64];
    const WCHAR *ws = NULL;
    out[0] = 0;
    if (vt & (VT_BYREF | VT_ARRAY | VT_VECTOR))
        return DISP_E_TYPEMISMATCH;
    switch (vt) {
    case VT_EMPTY:
    case VT_NULL:
        tmp[0] = 0;
        break;
    case VT_I1: snprintf(tmp, sizeof tmp, "%d", *(const int8_t *)(p + 8)); break;
    case VT_UI1: snprintf(tmp, sizeof tmp, "%u", *(const uint8_t *)(p + 8)); break;
    case VT_I2: snprintf(tmp, sizeof tmp, "%d", *(const int16_t *)(p + 8)); break;
    case VT_UI2: snprintf(tmp, sizeof tmp, "%u", *(const uint16_t *)(p + 8)); break;
    case VT_I4:
    case VT_INT:
    case VT_ERROR: snprintf(tmp, sizeof tmp, "%d", *(const int32_t *)(p + 8)); break;
    case VT_UI4:
    case VT_UINT: snprintf(tmp, sizeof tmp, "%u", *(const uint32_t *)(p + 8)); break;
    case VT_I8: snprintf(tmp, sizeof tmp, "%lld", (long long)*(const int64_t *)(p + 8)); break;
    case VT_UI8: snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)*(const uint64_t *)(p + 8)); break;
    case VT_R4: snprintf(tmp, sizeof tmp, "%.7g", (double)*(const float *)(p + 8)); break;
    case VT_R8: snprintf(tmp, sizeof tmp, "%.15g", *(const double *)(p + 8)); break;
    case VT_BOOL: snprintf(tmp, sizeof tmp, "%s", *(const int16_t *)(p + 8) ? "True" : "False"); break;
    case VT_BSTR:
    case VT_LPWSTR:
        ws = *(const WCHAR *const *)(p + 8);
        if (!ws)
            tmp[0] = 0;
        break;
    default:
        return DISP_E_TYPEMISMATCH;
    }
    size_t n = 0;
    HRESULT hr = S_OK;
    if (ws) {
        size_t l = aw_wcslen(ws);
        n = l < cch ? l : cch - 1;
        memcpy(out, ws, n * sizeof(WCHAR));
        if (l >= cch)
            hr = STRSAFE_E_INSUFFICIENT_BUFFER;
    } else {
        size_t l = strlen(tmp);
        n = l < cch ? l : cch - 1;
        for (size_t i = 0; i < n; i++)
            out[i] = (WCHAR)(unsigned char)tmp[i];
        if (l >= cch)
            hr = STRSAFE_E_INSUFFICIENT_BUFFER;
    }
    out[n] = 0;
    return hr;
}

/* ======================================================================== */
/* shell32                                                                   */
/* ======================================================================== */
/* Icons are not read out of executables or DLLs: a file that exists has none to extract, and a
 * missing one gives the failure value (UINT)-1 the API defines. */
API(shell32, UINT, ExtractIconExW, (const WCHAR *file, int index, void **large, void **small, UINT n))
{
    (void)index;
    if (large && n)
        memset(large, 0, n * sizeof(void *));
    if (small && n)
        memset(small, 0, n * sizeof(void *));
    char *u = file ? aw_unix_pathW(file) : NULL;
    int exists = u && access(u, R_OK) == 0;
    free(u);
    return exists ? 0 : (UINT)-1;
}

/* ======================================================================== */
/* setupapi: configuration manager (no device nodes are exposed)             */
/* ======================================================================== */
#define CR_NO_SUCH_DEVNODE 0x0D

API(setupapi, DWORD, CM_Locate_DevNodeA, (DWORD *inst, char *id, ULONG flags))
{
    (void)id;
    (void)flags;
    if (inst)
        *inst = 0;
    return CR_NO_SUCH_DEVNODE;
}

API(setupapi, DWORD, CM_Get_Parent, (DWORD *parent, DWORD inst, ULONG flags))
{
    (void)inst;
    (void)flags;
    if (parent)
        *parent = 0;
    return CR_NO_SUCH_DEVNODE;
}

API(setupapi, DWORD, CM_Get_Device_IDA, (DWORD inst, char *buf, ULONG len, ULONG flags))
{
    (void)inst;
    (void)flags;
    if (buf && len)
        buf[0] = 0;
    return CR_NO_SUCH_DEVNODE;
}

/* the same functions are exported by cfgmgr32.dll, which programs may link directly */
ALIAS(cfgmgr32, CM_Locate_DevNodeA, __aw_setupapi_CM_Locate_DevNodeA);
ALIAS(cfgmgr32, CM_Get_Parent, __aw_setupapi_CM_Get_Parent);
ALIAS(cfgmgr32, CM_Get_Device_IDA, __aw_setupapi_CM_Get_Device_IDA);

/* userenv: the profile directory is the home directory in the Windows form. */
API(userenv, BOOL, GetUserProfileDirectoryW, (HANDLE token, WCHAR *path, DWORD *size))
{
    (void)token;
    if (!size)
        return FALSE;
    WCHAR buf[1024];
    if (!__aw_shell32_SHGetFolderPathW(NULL, 40 /* CSIDL_PROFILE */, NULL, 0, buf)) {
        DWORD need = (DWORD)(aw_wcslen(buf) + 1);
        if (!path || *size < need) {
            *size = need;
            aw_set_last_error(122); /* ERROR_INSUFFICIENT_BUFFER */
            return FALSE;
        }
        memcpy(path, buf, need * sizeof(WCHAR));
        *size = need;
        return TRUE;
    }
    aw_set_last_error(5);
    return FALSE;
}

/* ======================================================================== */
/* oleaut32: VariantChangeType (ordinal 12)                                  */
/* ======================================================================== */
#define DISP_E_OVERFLOW ((HRESULT)0x8002000Au)

extern WCHAR *WINAPI __aw_oleaut32_SysAllocStringLen(const WCHAR *s, UINT n);
extern UINT WINAPI __aw_oleaut32_SysStringLen(WCHAR *bstr);

static HRESULT vct_to_ld(const uint8_t *p, unsigned vt, long double *out)
{
    switch (vt) {
    case VT_I1: *out = *(const int8_t *)(p + 8); return S_OK;
    case VT_UI1: *out = *(const uint8_t *)(p + 8); return S_OK;
    case VT_I2: *out = *(const int16_t *)(p + 8); return S_OK;
    case VT_UI2: *out = *(const uint16_t *)(p + 8); return S_OK;
    case VT_I4: case VT_INT: case VT_ERROR: *out = *(const int32_t *)(p + 8); return S_OK;
    case VT_UI4: case VT_UINT: *out = *(const uint32_t *)(p + 8); return S_OK;
    case VT_I8: *out = (long double)*(const int64_t *)(p + 8); return S_OK;
    case VT_UI8: *out = (long double)*(const uint64_t *)(p + 8); return S_OK;
    case VT_R4: *out = *(const float *)(p + 8); return S_OK;
    case VT_R8: case VT_DATE: *out = *(const double *)(p + 8); return S_OK;
    case VT_CY: *out = (long double)*(const int64_t *)(p + 8) / 10000.0L; return S_OK;
    case VT_BOOL: *out = *(const int16_t *)(p + 8) ? -1 : 0; return S_OK;
    case VT_BSTR: {
        const WCHAR *s = *(const WCHAR *const *)(p + 8);
        if (!s)
            return DISP_E_TYPEMISMATCH;
        char *u = aw_w2u(s, -1);
        if (!u)
            return E_OUTOFMEMORY;
        char *end = NULL;
        long double v = strtold(u, &end);
        HRESULT hr = (end && end != u && !*end) ? S_OK : DISP_E_TYPEMISMATCH;
        free(u);
        if (hr == S_OK)
            *out = v;
        return hr;
    }
    default:
        return DISP_E_TYPEMISMATCH;
    }
}

static HRESULT vct_store_ld(uint8_t *p, unsigned vt, long double v)
{
    if (vt != VT_R4 && vt != VT_R8 && vt != VT_DATE && vt != VT_BOOL)
        v = nearbyintl(v); /* integers: round half to even, as VarI4FromR8 and the others do */
    switch (vt) {
    case VT_I1:
        if (v < -128 || v > 127) return DISP_E_OVERFLOW;
        *(int8_t *)(p + 8) = (int8_t)v;
        return S_OK;
    case VT_UI1:
        if (v < 0 || v > 255) return DISP_E_OVERFLOW;
        *(uint8_t *)(p + 8) = (uint8_t)v;
        return S_OK;
    case VT_I2:
        if (v < -32768 || v > 32767) return DISP_E_OVERFLOW;
        *(int16_t *)(p + 8) = (int16_t)v;
        return S_OK;
    case VT_UI2:
        if (v < 0 || v > 65535) return DISP_E_OVERFLOW;
        *(uint16_t *)(p + 8) = (uint16_t)v;
        return S_OK;
    case VT_I4: case VT_INT:
        if (v < -2147483648.0L || v > 2147483647.0L) return DISP_E_OVERFLOW;
        *(int32_t *)(p + 8) = (int32_t)v;
        return S_OK;
    case VT_UI4: case VT_UINT:
        if (v < 0 || v > 4294967295.0L) return DISP_E_OVERFLOW;
        *(uint32_t *)(p + 8) = (uint32_t)v;
        return S_OK;
    case VT_I8:
        if (v < -9223372036854775808.0L || v >= 9223372036854775808.0L) return DISP_E_OVERFLOW;
        *(int64_t *)(p + 8) = (int64_t)v;
        return S_OK;
    case VT_UI8:
        if (v < 0 || v >= 18446744073709551616.0L) return DISP_E_OVERFLOW;
        *(uint64_t *)(p + 8) = (uint64_t)v;
        return S_OK;
    case VT_R4:
        if (v > 3.402823e38L || v < -3.402823e38L) return DISP_E_OVERFLOW;
        *(float *)(p + 8) = (float)v;
        return S_OK;
    case VT_R8: case VT_DATE:
        *(double *)(p + 8) = (double)v;
        return S_OK;
    case VT_BOOL:
        *(int16_t *)(p + 8) = v != 0 ? -1 : 0; /* VARIANT_TRUE */
        return S_OK;
    default:
        return DISP_E_TYPEMISMATCH;
    }
}

static HRESULT vct_store_bstr(uint8_t *p, long double v)
{
    char tmp[64];
    if (v == (long double)(int64_t)v && v > -9223372036854775808.0L && v < 9223372036854775808.0L)
        snprintf(tmp, sizeof tmp, "%lld", (long long)v);
    else
        snprintf(tmp, sizeof tmp, "%.15g", (double)v);
    WCHAR *w = aw_u2w(tmp, -1);
    if (!w)
        return E_OUTOFMEMORY;
    WCHAR *b = __aw_oleaut32_SysAllocStringLen(w, (UINT)aw_wcslen(w));
    free(w);
    if (!b)
        return E_OUTOFMEMORY;
    *(WCHAR **)(p + 8) = b;
    return S_OK;
}

API(oleaut32, HRESULT, VariantChangeType, (void *dest, const void *src, WORD flags, WORD vt))
{
    if (!dest || !src)
        return E_INVALIDARG;
    if (flags & ~0x2 /* VARIANT_NOUSEROVERRIDE is the only flag that applies here */)
        return DISP_E_BADVARTYPE;
    uint8_t *d = dest;
    const uint8_t *s = src;
    unsigned full = *(const uint16_t *)s, st = full & 0xFFF;
    if ((full & (VT_ARRAY | VT_VECTOR)) || (vt & (VT_BYREF | VT_ARRAY | VT_VECTOR)))
        return DISP_E_TYPEMISMATCH;
    uint8_t byref[24];
    if (full & VT_BYREF) { /* the value the reference points to, as a by-value VARIANT */
        static const unsigned char size[24] = {[VT_I2] = 2, [VT_I4] = 4, [VT_R4] = 4, [VT_R8] = 8, [VT_CY] = 8,
                                               [VT_DATE] = 8, [VT_BSTR] = 8, [VT_ERROR] = 4, [VT_BOOL] = 2,
                                               [VT_I1] = 1, [VT_UI1] = 1, [VT_UI2] = 2, [VT_UI4] = 4, [VT_I8] = 8,
                                               [VT_UI8] = 8, [VT_INT] = 4, [VT_UINT] = 4};
        const void *ref = *(const void *const *)(s + 8);
        if (st >= sizeof size || !size[st] || !ref)
            return DISP_E_TYPEMISMATCH;
        memset(byref, 0, sizeof byref);
        *(uint16_t *)byref = (uint16_t)st;
        memcpy(byref + 8, ref, size[st]);
        s = byref;
    }
    uint8_t out[24];
    memset(out, 0, sizeof out);
    HRESULT hr = S_OK;
    if ((unsigned)vt == st) {
        memcpy(out, s, AW_VARIANT_SIZE); /* a same-type change copies the value; owned members below */
        if (st == VT_BSTR && *(const WCHAR *const *)(s + 8)) {
            const WCHAR *b = *(const WCHAR *const *)(s + 8);
            WCHAR *copy = __aw_oleaut32_SysAllocStringLen(b, __aw_oleaut32_SysStringLen((WCHAR *)b));
            if (!copy)
                return E_OUTOFMEMORY;
            *(WCHAR **)(out + 8) = copy;
        } else if ((st == VT_UNKNOWN || st == VT_DISPATCH) && *(void *const *)(s + 8)) {
            void *unk = *(void *const *)(s + 8);
            ((ULONG(WINAPI *)(void *))(*(void ***)unk)[1])(unk); /* IUnknown::AddRef */
        } else if (st != VT_EMPTY && st != VT_NULL) {
            long double tmp;
            if (vct_to_ld(s, st, &tmp) != S_OK) /* scalar types only beyond this point */
                return DISP_E_TYPEMISMATCH;
        }
    } else if (vt == VT_EMPTY) {
        ; /* dropping the value leaves an empty VARIANT */
    } else if (st == VT_EMPTY) {
        if (vt == VT_BSTR) {
            WCHAR *b = __aw_oleaut32_SysAllocStringLen(NULL, 0);
            if (!b)
                return E_OUTOFMEMORY;
            *(uint16_t *)out = VT_BSTR;
            *(WCHAR **)(out + 8) = b;
        } else {
            long double zero = 0;
            hr = vct_store_ld(out, vt, zero);
        }
    } else {
        long double v;
        hr = vct_to_ld(s, st, &v);
        if (hr == S_OK) {
            if (vt == VT_BSTR)
                hr = vct_store_bstr(out, v);
            else
                hr = vct_store_ld(out, vt, v);
        }
    }
    if (hr != S_OK)
        return hr;
    *(uint16_t *)out = (uint16_t)vt;
    __aw_oleaut32_VariantClear(d); /* what dest held (it may be src: the value is in `out` by now) */
    memcpy(d, out, AW_VARIANT_SIZE);
    return S_OK;
}

/* ---- SAFEARRAY ------------------------------------------------------------------------------
 * The descriptor follows 16 hidden bytes, as on Windows: the DWORD just before it holds the element
 * VARTYPE (FADF_HAVEVARTYPE), or the 16 bytes hold the interface IID of a VT_UNKNOWN / VT_DISPATCH
 * array (FADF_HAVEIID). The elements are a separate block. rgsabound is stored in reverse: entry 0
 * is the last dimension, so dimension d (1-based, as the API counts) is rgsabound[cDims - d], and
 * an index vector names the first dimension first, which varies fastest in memory. The elements an
 * array owns (BSTRs, interface references, VARIANTs) are copied in, copied out and released like
 * Windows does. VT_RECORD arrays (they need an IRecordInfo) are not supported. */
#define E_UNEXPECTED ((HRESULT)0x8000FFFFu)
#define E_NOTIMPL ((HRESULT)0x80004001u)
#define DISP_E_BADINDEX ((HRESULT)0x8002000Bu)
#define DISP_E_ARRAYISLOCKED ((HRESULT)0x8002000Du)
#define FADF_AUTO 0x0001u
#define FADF_STATIC 0x0002u
#define FADF_EMBEDDED 0x0004u
#define FADF_RECORD 0x0020u
#define FADF_HAVEIID 0x0040u
#define FADF_HAVEVARTYPE 0x0080u
#define FADF_BSTR 0x0100u
#define FADF_UNKNOWN 0x0200u
#define FADF_DISPATCH 0x0400u
#define FADF_VARIANT 0x0800u
#define SA_HIDDEN 16

extern WCHAR *WINAPI __aw_oleaut32_SysAllocStringByteLen(const char *s, UINT len);
extern UINT WINAPI __aw_oleaut32_SysStringByteLen(WCHAR *bstr);
HRESULT WINAPI __aw_oleaut32_VariantCopy(void *dest, const void *src);

typedef struct { uint32_t cElements; int32_t lLbound; } SAFEBOUND_L;

typedef struct {
    uint16_t cDims, fFeatures;
    uint32_t cbElements, cLocks;
    void *pvData;
    SAFEBOUND_L bound[]; /* cDims entries, last dimension first */
} SAFEARRAY_L;
_Static_assert(sizeof(SAFEARRAY_L) == (AW_X86 ? 16 : 24), "SAFEARRAY layout");

static const GUID_L iid_iunknown = {0x00000000, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_L iid_idispatch = {0x00020400, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

static void com_addref(void *p)
{
    if (p)
        ((ULONG(WINAPI *)(void *))(*(void ***)p)[1])(p);
}

static void com_release(void *p)
{
    if (p)
        ((ULONG(WINAPI *)(void *))(*(void ***)p)[2])(p);
}

/* a copy of a BSTR that keeps its byte length (embedded NULs, odd byte counts) */
static HRESULT bstr_copy(WCHAR *b, WCHAR **out)
{
    *out = NULL;
    if (!b)
        return S_OK;
    *out = __aw_oleaut32_SysAllocStringByteLen((const char *)b, __aw_oleaut32_SysStringByteLen(b));
    return *out ? S_OK : E_OUTOFMEMORY;
}

static uint32_t sa_elem_size(unsigned vt)
{
    switch (vt) {
    case VT_I1: case VT_UI1:
        return 1;
    case VT_I2: case VT_UI2: case VT_BOOL:
        return 2;
    case VT_I4: case VT_UI4: case VT_R4: case VT_INT: case VT_UINT: case VT_ERROR:
        return 4;
    case VT_I8: case VT_UI8: case VT_R8: case VT_CY: case VT_DATE:
        return 8;
    case VT_BSTR: case VT_UNKNOWN: case VT_DISPATCH:
        return sizeof(void *);
    case VT_VARIANT:
        return AW_VARIANT_SIZE;
    case VT_DECIMAL:
        return 16;
    default:
        return 0;
    }
}

static int sa_ok(const SAFEARRAY_L *sa) { return sa && sa->cDims; }

/* element count, 0 with *ok cleared when the byte size would not fit a ULONG */
static size_t sa_count(const SAFEARRAY_L *sa, int *ok)
{
    uint64_t n = 1;
    *ok = 1;
    for (uint16_t i = 0; i < sa->cDims; i++) {
        n *= sa->bound[i].cElements;
        if (n * sa->cbElements > 0xFFFFFFFFull) {
            *ok = 0;
            return 0;
        }
    }
    return (size_t)n;
}

static SAFEARRAY_L *sa_new_descriptor(UINT dims)
{
    uint8_t *mem = calloc(1, SA_HIDDEN + sizeof(SAFEARRAY_L) + (size_t)dims * sizeof(SAFEBOUND_L));
    if (!mem)
        return NULL;
    SAFEARRAY_L *sa = (SAFEARRAY_L *)(mem + SA_HIDDEN);
    sa->cDims = (uint16_t)dims;
    return sa;
}

static void sa_free_descriptor(SAFEARRAY_L *sa) { free((uint8_t *)sa - SA_HIDDEN); }

/* releases what the elements own and zeroes them */
static void sa_clear_elements(SAFEARRAY_L *sa)
{
    int ok;
    size_t n = sa_count(sa, &ok);
    if (!sa->pvData || !ok)
        return;
    uint8_t *p = sa->pvData;
    for (size_t i = 0; i < n; i++, p += sa->cbElements) {
        if (sa->fFeatures & FADF_BSTR)
            __aw_oleaut32_SysFreeString(*(WCHAR **)p);
        else if (sa->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH))
            com_release(*(void **)p);
        else if (sa->fFeatures & FADF_VARIANT)
            __aw_oleaut32_VariantClear(p);
    }
    memset(sa->pvData, 0, n * sa->cbElements);
}

API(oleaut32, SAFEARRAY_L *, SafeArrayCreate, (WORD vt, UINT dims, const SAFEBOUND_L *bounds))
{
    uint32_t size = sa_elem_size(vt);
    if (!dims || dims > 0xFFFF || !bounds || !size)
        return NULL;
    SAFEARRAY_L *sa = sa_new_descriptor(dims);
    if (!sa)
        return NULL;
    sa->cbElements = size;
    uint8_t *hidden = (uint8_t *)sa - SA_HIDDEN;
    if (vt == VT_UNKNOWN || vt == VT_DISPATCH) {
        sa->fFeatures = (uint16_t)(FADF_HAVEIID | (vt == VT_UNKNOWN ? FADF_UNKNOWN : FADF_DISPATCH));
        memcpy(hidden, vt == VT_UNKNOWN ? &iid_iunknown : &iid_idispatch, sizeof(GUID_L));
    } else {
        sa->fFeatures = (uint16_t)(FADF_HAVEVARTYPE | (vt == VT_BSTR ? FADF_BSTR : vt == VT_VARIANT ? FADF_VARIANT : 0));
        *(uint32_t *)(hidden + SA_HIDDEN - 4) = vt;
    }
    for (UINT i = 0; i < dims; i++)
        sa->bound[dims - 1 - i] = bounds[i];
    int ok;
    size_t n = sa_count(sa, &ok);
    sa->pvData = ok ? calloc(n ? n : 1, size) : NULL;
    if (!sa->pvData) {
        sa_free_descriptor(sa);
        return NULL;
    }
    return sa;
}

API(oleaut32, SAFEARRAY_L *, SafeArrayCreateVector, (WORD vt, LONG lower, ULONG count))
{
    SAFEBOUND_L b = {count, lower}; /* a zero-length vector is valid */
    return __aw_oleaut32_SafeArrayCreate(vt, 1, &b);
}

API(oleaut32, HRESULT, SafeArrayDestroy, (void *psa))
{
    SAFEARRAY_L *sa = psa;
    if (!sa)
        return S_OK;
    if (sa->cLocks)
        return DISP_E_ARRAYISLOCKED;
    sa_clear_elements(sa);
    if (!(sa->fFeatures & (FADF_AUTO | FADF_STATIC | FADF_EMBEDDED)))
        free(sa->pvData);
    sa_free_descriptor(sa);
    return S_OK;
}

API(oleaut32, UINT, SafeArrayGetDim, (const SAFEARRAY_L *sa)) { return sa ? sa->cDims : 0; }

static HRESULT sa_bound(const SAFEARRAY_L *sa, UINT dim, int32_t *out, int upper)
{
    if (!sa_ok(sa) || !out)
        return E_INVALIDARG;
    if (!dim || dim > sa->cDims)
        return DISP_E_BADINDEX;
    const SAFEBOUND_L *b = &sa->bound[sa->cDims - dim];
    *out = upper ? (int32_t)(b->lLbound + (int64_t)b->cElements - 1) : b->lLbound;
    return S_OK;
}

API(oleaut32, HRESULT, SafeArrayGetLBound, (const SAFEARRAY_L *sa, UINT dim, int32_t *out))
{
    return sa_bound(sa, dim, out, 0);
}

API(oleaut32, HRESULT, SafeArrayGetUBound, (const SAFEARRAY_L *sa, UINT dim, int32_t *out))
{
    return sa_bound(sa, dim, out, 1);
}

API(oleaut32, HRESULT, SafeArrayAccessData, (SAFEARRAY_L *sa, void **data))
{
    if (!sa_ok(sa) || !data)
        return E_INVALIDARG;
    if (__atomic_add_fetch(&sa->cLocks, 1, __ATOMIC_ACQ_REL) > 0xFFFF) {
        __atomic_sub_fetch(&sa->cLocks, 1, __ATOMIC_ACQ_REL);
        *data = NULL;
        return E_UNEXPECTED;
    }
    *data = sa->pvData;
    return S_OK;
}

API(oleaut32, HRESULT, SafeArrayUnaccessData, (SAFEARRAY_L *sa))
{
    if (!sa_ok(sa))
        return E_INVALIDARG;
    uint32_t n = __atomic_load_n(&sa->cLocks, __ATOMIC_ACQUIRE);
    do {
        if (!n)
            return E_UNEXPECTED;
    } while (!__atomic_compare_exchange_n(&sa->cLocks, &n, n - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return S_OK;
}

/* the element an index vector names (idx[0] is the first dimension), NULL when out of bounds */
static uint8_t *sa_element(SAFEARRAY_L *sa, const int32_t *idx)
{
    size_t off = 0;
    for (uint16_t i = 0; i < sa->cDims; i++) {
        const SAFEBOUND_L *b = &sa->bound[i];
        int64_t k = (int64_t)idx[sa->cDims - 1 - i] - b->lLbound;
        if (k < 0 || k >= (int64_t)b->cElements)
            return NULL;
        off = off * b->cElements + (size_t)k;
    }
    return (uint8_t *)sa->pvData + off * sa->cbElements;
}

/* value is the element itself for BSTR and interface arrays (they are pointers already), else a
 * pointer to the element's value */
API(oleaut32, HRESULT, SafeArrayPutElement, (SAFEARRAY_L *sa, int32_t *idx, void *value))
{
    if (!sa_ok(sa) || !idx)
        return E_INVALIDARG;
    uint8_t *p = sa_element(sa, idx);
    if (!p)
        return DISP_E_BADINDEX;
    if (sa->fFeatures & FADF_BSTR) {
        WCHAR *copy;
        HRESULT hr = bstr_copy(value, &copy);
        if (hr != S_OK)
            return hr;
        __aw_oleaut32_SysFreeString(*(WCHAR **)p);
        *(WCHAR **)p = copy;
        return S_OK;
    }
    if (sa->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) {
        com_addref(value);
        com_release(*(void **)p);
        *(void **)p = value;
        return S_OK;
    }
    if (!value)
        return E_INVALIDARG;
    if (sa->fFeatures & FADF_VARIANT)
        return __aw_oleaut32_VariantCopy(p, value);
    if (sa->fFeatures & FADF_RECORD)
        return E_NOTIMPL;
    memcpy(p, value, sa->cbElements);
    return S_OK;
}

API(oleaut32, HRESULT, SafeArrayPtrOfIndex, (SAFEARRAY_L *sa, int32_t *idx, void **out))
{
    if (!sa_ok(sa) || !idx || !out)
        return E_INVALIDARG;
    uint8_t *p = sa_element(sa, idx);
    if (!p)
        return DISP_E_BADINDEX;
    *out = p;
    return S_OK;
}

/* a deep copy, for VariantCopy: same shape and features, owned elements duplicated */
static HRESULT sa_copy(SAFEARRAY_L *src, SAFEARRAY_L **out)
{
    *out = NULL;
    if (!sa_ok(src))
        return E_INVALIDARG;
    if (src->fFeatures & FADF_RECORD)
        return E_NOTIMPL;
    int ok;
    size_t n = sa_count(src, &ok);
    if (!ok)
        return E_OUTOFMEMORY;
    SAFEARRAY_L *sa = sa_new_descriptor(src->cDims);
    if (!sa)
        return E_OUTOFMEMORY;
    memcpy((uint8_t *)sa - SA_HIDDEN, (uint8_t *)src - SA_HIDDEN, SA_HIDDEN);
    sa->fFeatures = (uint16_t)(src->fFeatures & ~(FADF_AUTO | FADF_STATIC | FADF_EMBEDDED));
    sa->cbElements = src->cbElements;
    memcpy(sa->bound, src->bound, src->cDims * sizeof(SAFEBOUND_L));
    sa->pvData = calloc(n ? n : 1, sa->cbElements);
    if (!sa->pvData) {
        sa_free_descriptor(sa);
        return E_OUTOFMEMORY;
    }
    const uint8_t *s = src->pvData;
    uint8_t *d = sa->pvData;
    HRESULT hr = S_OK;
    for (size_t i = 0; i < n && hr == S_OK && s; i++, s += sa->cbElements, d += sa->cbElements) {
        if (sa->fFeatures & FADF_BSTR) {
            hr = bstr_copy(*(WCHAR *const *)s, (WCHAR **)d);
        } else if (sa->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) {
            com_addref(*(void *const *)s);
            *(void **)d = *(void *const *)s;
        } else if (sa->fFeatures & FADF_VARIANT) {
            hr = __aw_oleaut32_VariantCopy(d, s);
        } else {
            memcpy(d, s, sa->cbElements);
        }
    }
    if (hr != S_OK) {
        __aw_oleaut32_SafeArrayDestroy(sa);
        return hr;
    }
    *out = sa;
    return S_OK;
}

/* ---- VariantCopy: the value is copied, a BSTR or an array duplicated, a reference AddRef'd -----
 * By-reference values are copied as the reference. dest is cleared first; dest == src changes
 * nothing. */
API(oleaut32, HRESULT, VariantCopy, (void *dest, const void *src))
{
    if (!dest || !src)
        return E_INVALIDARG;
    uint16_t vt = *(const uint16_t *)src;
    if (!variant_type_ok(vt))
        return DISP_E_BADVARTYPE;
    if (dest == src)
        return S_OK;
    HRESULT hr = __aw_oleaut32_VariantClear(dest);
    if (hr != S_OK)
        return hr;
    uint8_t v[AW_VARIANT_SIZE];
    memcpy(v, src, AW_VARIANT_SIZE);
    void **val = (void **)(v + 8);
    if ((vt & (VT_BYREF | VT_ARRAY)) == VT_ARRAY) {
        if (*val) {
            SAFEARRAY_L *copy;
            hr = sa_copy(*val, &copy);
            if (hr != S_OK)
                return hr;
            *val = copy;
        }
    } else if (vt == VT_BSTR) {
        WCHAR *copy;
        hr = bstr_copy(*val, &copy);
        if (hr != S_OK)
            return hr;
        *val = copy;
    } else if (vt == VT_UNKNOWN || vt == VT_DISPATCH) {
        com_addref(*val);
    }
    memcpy(dest, v, AW_VARIANT_SIZE);
    return S_OK;
}

/* ---- type libraries: none exist to load ------------------------------------------------------ */
#define TYPE_E_CANTLOADLIBRARY ((HRESULT)0x80029c4Au)
#define TYPE_E_LIBNOTREGISTERED ((HRESULT)0x80028018u)

API(oleaut32, HRESULT, LoadTypeLib, (const WCHAR *path, void **out))
{
    (void)path;
    if (out)
        *out = NULL;
    return TYPE_E_CANTLOADLIBRARY;
}

API(oleaut32, HRESULT, LoadRegTypeLib, (const GUID_L *libid, WORD major, WORD minor, DWORD lcid, void **out))
{
    (void)libid;
    (void)major;
    (void)minor;
    (void)lcid;
    if (out)
        *out = NULL;
    return TYPE_E_LIBNOTREGISTERED;
}

/* a decimal string to a ULONG: blanks around it are allowed, a value out of range (negative or past
 * 4294967295) is DISP_E_OVERFLOW, anything else that is not a number DISP_E_TYPEMISMATCH */
API(oleaut32, HRESULT, VarUI4FromStr, (const WCHAR *str, DWORD lcid, DWORD flags, uint32_t *out))
{
    (void)lcid;
    (void)flags;
    if (!str || !out)
        return E_INVALIDARG;
    const WCHAR *p = str;
    while (*p == ' ' || *p == '\t')
        p++;
    int neg = 0;
    if (*p == '-' || *p == '+')
        neg = *p++ == '-';
    if (*p < '0' || *p > '9')
        return DISP_E_TYPEMISMATCH;
    uint64_t v = 0;
    int big = 0;
    for (; *p >= '0' && *p <= '9'; p++) {
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > 0xffffffffull) {
            big = 1;
            v = 0x100000000ull; /* keep scanning the digits without overflowing */
        }
    }
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p)
        return DISP_E_TYPEMISMATCH;
    if (big || (neg && v))
        return DISP_E_OVERFLOW;
    *out = (uint32_t)v;
    return S_OK;
}
