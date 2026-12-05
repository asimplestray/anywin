/* anywin runtime - ncrypt (CNG key storage) and the certificate private-key lookup of crypt32.
 *
 * What exists: a software key storage provider handle (NCryptOpenStorageProvider with the
 * "Microsoft Software Key Storage Provider" name or NULL), key handles made by NCryptImportKey from an
 * ECCPUBLICBLOB / ECCPRIVATEBLOB (ECDSA and ECDH, P-256/384/521), NCryptSignHash and
 * NCryptVerifySignature on those keys (ECDSA, through bcrypt.c: the signature is r then s, each as
 * long as a coordinate), NCryptIsKeyHandle and NCryptFreeObject. Handles are heap objects kept in a
 * registry, so a handle that was freed, or never was one, is told apart (NTE_INVALID_HANDLE).
 *
 * Not provided: persisted keys (NCryptOpenKey / NCryptCreatePersistedKey fail, there is no key
 * store), RSA (bcrypt.c has no RSA, so no RSA key can exist and none can be signed with:
 * BCRYPT_PAD_PKCS1 / BCRYPT_PAD_PSS are rejected as parameters of an ECDSA key), PKCS #8 blobs.
 *
 * Certificates: this runtime creates no certificate contexts (PFXImportCertStore does not parse
 * PKCS #12), so the only contexts are ones a program builds itself. CertSetCertificateContextProperty
 * keeps the properties of any non-NULL context pointer in a table here; the key properties
 * (CERT_KEY_PROV_HANDLE_PROP_ID, CERT_KEY_PROV_INFO_PROP_ID, CERT_KEY_CONTEXT_PROP_ID and
 * CERT_NCRYPT_KEY_HANDLE_PROP_ID) are what CryptAcquireCertificatePrivateKey reads. */
#include "aw.h"
#include <pthread.h>

typedef LONG SECURITY_STATUS;

#define ERR_INVALID_PARAMETER 87

#define NTE_BAD_SIGNATURE ((SECURITY_STATUS)0x80090006)
#define NTE_BAD_KEYSET ((SECURITY_STATUS)0x80090016)
#define NTE_NO_MEMORY ((SECURITY_STATUS)0x8009000E)
#define NTE_NOT_FOUND ((SECURITY_STATUS)0x80090011)
#define NTE_FAIL ((SECURITY_STATUS)0x80090020)
#define NTE_INVALID_HANDLE ((SECURITY_STATUS)0x80090026)
#define NTE_INVALID_PARAMETER ((SECURITY_STATUS)0x80090027)
#define NTE_BUFFER_TOO_SMALL ((SECURITY_STATUS)0x80090028)
#define NTE_NOT_SUPPORTED ((SECURITY_STATUS)0x80090029)
#define CRYPT_E_NO_KEY_PROPERTY ((DWORD)0x8009200B)

#define BC_STATUS_INVALID_HANDLE ((LONG)0xC0000008)
#define BC_STATUS_INVALID_PARAMETER ((LONG)0xC000000D)
#define BC_STATUS_NO_MEMORY ((LONG)0xC0000017)
#define BC_STATUS_BUFFER_TOO_SMALL ((LONG)0xC0000023)
#define BC_STATUS_NOT_SUPPORTED ((LONG)0xC00000BB)
#define BC_STATUS_NOT_FOUND ((LONG)0xC0000225)
#define BC_STATUS_INVALID_SIGNATURE ((LONG)0xC000A000)

#define NCRYPT_SILENT_FLAG 0x40u

#define CERT_KEY_PROV_HANDLE_PROP_ID 1
#define CERT_KEY_PROV_INFO_PROP_ID 2
#define CERT_KEY_CONTEXT_PROP_ID 5
#define CERT_NCRYPT_KEY_HANDLE_PROP_ID 78
#define CERT_NCRYPT_KEY_SPEC 0xFFFFFFFFu

#define CRYPT_ACQUIRE_CACHE_FLAG 0x1u
#define CRYPT_ACQUIRE_USE_PROV_INFO_FLAG 0x2u
#define CRYPT_ACQUIRE_COMPARE_KEY_FLAG 0x4u
#define CRYPT_ACQUIRE_NO_HEALING 0x8u
#define CRYPT_ACQUIRE_SILENT_FLAG 0x40u
#define CRYPT_ACQUIRE_NCRYPT_KEY_FLAGS_MASK 0x70000u
#define CRYPT_ACQUIRE_ALLOW_NCRYPT_KEY_FLAG 0x10000u
#define CRYPT_ACQUIRE_PREFER_NCRYPT_KEY_FLAG 0x20000u
#define CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG 0x40000u

#define CRYPT_SILENT 0x40u
#define CRYPT_MACHINE_KEYSET 0x20u

/* bcrypt.c */
LONG WINAPI __aw_bcrypt_BCryptOpenAlgorithmProvider(void **ph, const WCHAR *id, const WCHAR *impl, ULONG flags);
LONG WINAPI __aw_bcrypt_BCryptCloseAlgorithmProvider(void *h, ULONG flags);
LONG WINAPI __aw_bcrypt_BCryptImportKeyPair(void *alg, void *wrap, const WCHAR *type, void **pk, UCHAR *in, ULONG cbin,
                                            ULONG flags);
LONG WINAPI __aw_bcrypt_BCryptDestroyKey(void *hk);
LONG WINAPI __aw_bcrypt_BCryptSignHash(void *hk, void *padinfo, UCHAR *hash, ULONG cbhash, UCHAR *out, ULONG cbout,
                                       ULONG *pcb, ULONG flags);
LONG WINAPI __aw_bcrypt_BCryptVerifySignature(void *hk, void *padinfo, UCHAR *hash, ULONG cbhash, UCHAR *sig,
                                              ULONG cbsig, ULONG flags);
/* advapi32 (stk_advapi.c / advapi32_crypt.c) */
BOOL WINAPI __aw_advapi32_CryptAcquireContextW(ULONG_PTR *phprov, const WCHAR *container, const WCHAR *provider,
                                               DWORD type, DWORD flags);

static SECURITY_STATUS from_bcrypt(LONG st)
{
    switch (st) {
    case 0: return 0;
    case BC_STATUS_INVALID_HANDLE: return NTE_INVALID_HANDLE;
    case BC_STATUS_INVALID_PARAMETER: return NTE_INVALID_PARAMETER;
    case BC_STATUS_NO_MEMORY: return NTE_NO_MEMORY;
    case BC_STATUS_BUFFER_TOO_SMALL: return NTE_BUFFER_TOO_SMALL;
    case BC_STATUS_NOT_SUPPORTED: return NTE_NOT_SUPPORTED;
    case BC_STATUS_NOT_FOUND: return NTE_NOT_FOUND;
    case BC_STATUS_INVALID_SIGNATURE: return NTE_BAD_SIGNATURE;
    default: return NTE_FAIL;
    }
}

/* ---- handles ---------------------------------------------------------------------------- */
enum { H_PROV = 1, H_KEY = 2 };

struct nobj {
    struct nobj *next;
    int kind;
    void *bkey; /* H_KEY: the bcrypt key */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct nobj *objs;

static struct nobj *obj_new(int kind, void *bkey)
{
    struct nobj *o = calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->kind = kind;
    o->bkey = bkey;
    pthread_mutex_lock(&lock);
    o->next = objs;
    objs = o;
    pthread_mutex_unlock(&lock);
    return o;
}

/* the object of a live handle of the given kind (0: any kind); NULL otherwise. The registry lock is
 * not held afterwards: a handle must not be freed while another thread uses it, as on Windows. */
static struct nobj *obj_get(ULONG_PTR h, int kind)
{
    pthread_mutex_lock(&lock);
    struct nobj *o = objs;
    while (o && (ULONG_PTR)o != h)
        o = o->next;
    pthread_mutex_unlock(&lock);
    return o && (!kind || o->kind == kind) ? o : NULL;
}

static int obj_free(ULONG_PTR h)
{
    pthread_mutex_lock(&lock);
    struct nobj **pp = &objs;
    while (*pp && (ULONG_PTR)*pp != h)
        pp = &(*pp)->next;
    struct nobj *o = *pp;
    if (o)
        *pp = o->next;
    pthread_mutex_unlock(&lock);
    if (!o)
        return 0;
    if (o->bkey)
        __aw_bcrypt_BCryptDestroyKey(o->bkey);
    free(o);
    return 1;
}

static int wide_eq(const WCHAR *w, const char *a)
{
    for (; *a; a++, w++)
        if (*w != (WCHAR)(unsigned char)*a)
            return 0;
    return !*w;
}

/* ---- providers and keys ------------------------------------------------------------------- */
API(ncrypt, SECURITY_STATUS, NCryptOpenStorageProvider, (ULONG_PTR *phprov, const WCHAR *name, DWORD flags))
{
    (void)flags;
    if (!phprov)
        return NTE_INVALID_PARAMETER;
    if (name && !wide_eq(name, "Microsoft Software Key Storage Provider"))
        return NTE_NOT_FOUND; /* the smart-card and platform providers do not exist here */
    struct nobj *o = obj_new(H_PROV, NULL);
    if (!o)
        return NTE_NO_MEMORY;
    *phprov = (ULONG_PTR)o;
    return 0;
}

/* ECS1/ECS3/ECS5 (ECDSA public) and ECK1/ECK3/ECK5 (ECDH public); the private magic is one higher
 * in the top byte (ECS2, ECS4, ECS6) */
static const WCHAR *alg_of_magic(ULONG magic)
{
    static const WCHAR ecdsa[3][12] = {{'E', 'C', 'D', 'S', 'A', '_', 'P', '2', '5', '6', 0},
                                       {'E', 'C', 'D', 'S', 'A', '_', 'P', '3', '8', '4', 0},
                                       {'E', 'C', 'D', 'S', 'A', '_', 'P', '5', '2', '1', 0}};
    static const WCHAR ecdh[3][12] = {{'E', 'C', 'D', 'H', '_', 'P', '2', '5', '6', 0},
                                      {'E', 'C', 'D', 'H', '_', 'P', '3', '8', '4', 0},
                                      {'E', 'C', 'D', 'H', '_', 'P', '5', '2', '1', 0}};
    ULONG pub = (magic >> 24) & 1 ? magic : magic - 0x01000000u; /* public magics have an odd top byte */
    for (int i = 0; i < 3; i++) {
        if (pub == 0x31534345u + 0x02000000u * (ULONG)i)
            return ecdsa[i];
        if (pub == 0x314B4345u + 0x02000000u * (ULONG)i)
            return ecdh[i];
    }
    return NULL;
}

API(ncrypt, SECURITY_STATUS, NCryptImportKey,
    (ULONG_PTR hprov, ULONG_PTR himport, const WCHAR *type, void *params, ULONG_PTR *phkey, UCHAR *data, DWORD cb,
     DWORD flags))
{
    (void)params;
    (void)flags;
    if (!obj_get(hprov, H_PROV))
        return NTE_INVALID_HANDLE;
    if (!type || !phkey || !data)
        return NTE_INVALID_PARAMETER;
    if (himport)
        return NTE_NOT_SUPPORTED; /* no wrapped key import */
    if (!wide_eq(type, "ECCPUBLICBLOB") && !wide_eq(type, "ECCPRIVATEBLOB"))
        return NTE_NOT_SUPPORTED;
    if (cb < 8)
        return NTE_INVALID_PARAMETER;
    ULONG magic;
    memcpy(&magic, data, 4);
    const WCHAR *alg = alg_of_magic(magic);
    if (!alg)
        return NTE_INVALID_PARAMETER;
    void *ba = NULL, *bk = NULL;
    LONG st = __aw_bcrypt_BCryptOpenAlgorithmProvider(&ba, alg, NULL, 0);
    if (st)
        return from_bcrypt(st);
    st = __aw_bcrypt_BCryptImportKeyPair(ba, NULL, type, &bk, data, cb, 0);
    __aw_bcrypt_BCryptCloseAlgorithmProvider(ba, 0);
    if (st)
        return from_bcrypt(st);
    struct nobj *o = obj_new(H_KEY, bk);
    if (!o) {
        __aw_bcrypt_BCryptDestroyKey(bk);
        return NTE_NO_MEMORY;
    }
    *phkey = (ULONG_PTR)o;
    return 0;
}

API(ncrypt, SECURITY_STATUS, NCryptFreeObject, (ULONG_PTR h))
{
    return obj_free(h) ? 0 : NTE_INVALID_HANDLE;
}

API(ncrypt, BOOL, NCryptIsKeyHandle, (ULONG_PTR h)) { return obj_get(h, H_KEY) != NULL; }

/* ECDSA only: the hash is signed as is, the padding information is not used and the BCRYPT_PAD_*
 * flags belong to RSA keys. With sig NULL only the signature length is returned. */
API(ncrypt, SECURITY_STATUS, NCryptSignHash,
    (ULONG_PTR hkey, void *padinfo, UCHAR *hash, DWORD cbhash, UCHAR *sig, DWORD cbsig, DWORD *pcb, DWORD flags))
{
    struct nobj *o = obj_get(hkey, H_KEY);
    if (!o)
        return NTE_INVALID_HANDLE;
    if (!pcb || !hash || !cbhash || (flags & ~NCRYPT_SILENT_FLAG)) /* BCRYPT_PAD_* are RSA flags */
        return NTE_INVALID_PARAMETER;
    ULONG n = 0;
    LONG st = __aw_bcrypt_BCryptSignHash(o->bkey, padinfo, hash, cbhash, sig, sig ? cbsig : 0, &n, 0);
    if (st == 0 || st == BC_STATUS_BUFFER_TOO_SMALL)
        *pcb = n;
    return from_bcrypt(st);
}

API(ncrypt, SECURITY_STATUS, NCryptVerifySignature,
    (ULONG_PTR hkey, void *padinfo, UCHAR *hash, DWORD cbhash, UCHAR *sig, DWORD cbsig, DWORD flags))
{
    struct nobj *o = obj_get(hkey, H_KEY);
    if (!o)
        return NTE_INVALID_HANDLE;
    if (flags & ~NCRYPT_SILENT_FLAG)
        return NTE_INVALID_PARAMETER;
    return from_bcrypt(__aw_bcrypt_BCryptVerifySignature(o->bkey, padinfo, hash, cbhash, sig, cbsig, 0));
}

/* ---- certificate context properties ----------------------------------------------------- */
struct prop {
    struct prop *next;
    const void *ctx;
    DWORD id;
    void *data;
    DWORD cb;
};

static pthread_mutex_t prop_lock = PTHREAD_MUTEX_INITIALIZER;
static struct prop *props;

static struct prop *prop_find(const void *ctx, DWORD id)
{
    for (struct prop *p = props; p; p = p->next)
        if (p->ctx == ctx && p->id == id)
            return p;
    return NULL;
}

static void prop_drop(const void *ctx, DWORD id)
{
    for (struct prop **pp = &props; *pp; pp = &(*pp)->next)
        if ((*pp)->ctx == ctx && (*pp)->id == id) {
            struct prop *p = *pp;
            *pp = p->next;
            free(p->data);
            free(p);
            return;
        }
}

/* CRYPT_KEY_PROV_INFO (the part used here): container, provider, type, flags, ..., key spec */
typedef struct {
    WCHAR *container;
    WCHAR *provider;
    DWORD type, flags, nparam;
    AW_PAD64(pad)
    void *params;
    DWORD keyspec;
} KEY_PROV_INFO_L;

/* CERT_KEY_CONTEXT (x86-64: cbSize, pad, union of handle, dwKeySpec): cbSize and the handle slot
 * are at the same offsets as in the real structure on both architectures */
typedef struct {
    DWORD cbSize;
    AW_PAD64(pad)
    ULONG_PTR handle;
    DWORD keyspec;
} CERT_KEY_CONTEXT_L;

typedef struct {
    DWORD cb;
    AW_PAD64(pad)
    BYTE *pb;
} DATA_BLOB_L;


/* CertSetCertificateContextProperty(ctx, id, flags, data). Handle properties take the handle
 * itself, CERT_KEY_CONTEXT_PROP_ID a CERT_KEY_CONTEXT, any other id a CRYPT_DATA_BLOB; NULL data
 * deletes the property. */
API(crypt32, BOOL, CertSetCertificateContextProperty, (const void *ctx, DWORD id, DWORD flags, const void *data))
{
    (void)flags;
    if (!ctx || !id) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    void *copy = NULL;
    DWORD cb = 0;
    if (data) {
        if (id == CERT_KEY_PROV_HANDLE_PROP_ID || id == CERT_NCRYPT_KEY_HANDLE_PROP_ID) {
            ULONG_PTR v = (ULONG_PTR)data;
            cb = sizeof v;
            copy = malloc(cb);
            if (copy)
                memcpy(copy, &v, cb);
        } else if (id == CERT_KEY_PROV_INFO_PROP_ID) {
            /* CRYPT_KEY_PROV_INFO: the structure and its two strings in one block */
            const KEY_PROV_INFO_L *pi = data;
            size_t lc = pi->container ? (aw_wcslen(pi->container) + 1) * sizeof(WCHAR) : 0;
            size_t lp = pi->provider ? (aw_wcslen(pi->provider) + 1) * sizeof(WCHAR) : 0;
            cb = (DWORD)(sizeof *pi + lc + lp);
            copy = calloc(1, cb);
            if (copy) {
                KEY_PROV_INFO_L *d = copy;
                *d = *pi;
                d->nparam = 0;
                d->params = NULL;
                d->container = d->provider = NULL;
                if (lc)
                    memcpy(d->container = (WCHAR *)((char *)copy + sizeof *pi), pi->container, lc);
                if (lp)
                    memcpy(d->provider = (WCHAR *)((char *)copy + sizeof *pi + lc), pi->provider, lp);
            }
        } else if (id == CERT_KEY_CONTEXT_PROP_ID) {
            const CERT_KEY_CONTEXT_L *kc = data;
            if (kc->cbSize < sizeof *kc) {
                aw_set_last_error(ERR_INVALID_PARAMETER);
                return FALSE;
            }
            cb = sizeof *kc;
            copy = malloc(cb);
            if (copy)
                memcpy(copy, kc, cb);
        } else {
            const DATA_BLOB_L *b = data;
            cb = b->cb;
            copy = malloc(cb ? cb : 1);
            if (copy && cb)
                memcpy(copy, b->pb, cb);
        }
        if (!copy) {
            aw_set_last_error(8);
            return FALSE;
        }
    }
    pthread_mutex_lock(&prop_lock);
    prop_drop(ctx, id);
    if (copy) {
        struct prop *p = calloc(1, sizeof *p);
        if (!p) {
            pthread_mutex_unlock(&prop_lock);
            free(copy);
            aw_set_last_error(8);
            return FALSE;
        }
        p->ctx = ctx;
        p->id = id;
        p->data = copy;
        p->cb = cb;
        p->next = props;
        props = p;
    }
    pthread_mutex_unlock(&prop_lock);
    return TRUE;
}

/* the property of a context set through CertSetCertificateContextProperty, copied out the way
 * CertGetCertificateContextProperty does it (size query with data NULL, ERROR_MORE_DATA when too
 * small); returns 0 when the property is not set here (the caller then answers CRYPT_E_NOT_FOUND) */
int aw_cert_prop_get(const void *ctx, DWORD id, void *data, DWORD *cb, BOOL *ok)
{
    pthread_mutex_lock(&prop_lock);
    struct prop *p = prop_find(ctx, id);
    if (!p) {
        pthread_mutex_unlock(&prop_lock);
        return 0;
    }
    *ok = TRUE;
    if (!cb) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        *ok = FALSE;
    } else if (!data) {
        *cb = p->cb;
    } else if (*cb < p->cb) {
        *cb = p->cb;
        aw_set_last_error(234); /* ERROR_MORE_DATA */
        *ok = FALSE;
    } else {
        memcpy(data, p->data, p->cb);
        if (id == CERT_KEY_PROV_INFO_PROP_ID) { /* the strings follow the structure in the caller's buffer */
            KEY_PROV_INFO_L *d = data;
            if (d->container)
                d->container = (WCHAR *)((char *)data + ((char *)d->container - (char *)p->data));
            if (d->provider)
                d->provider = (WCHAR *)((char *)data + ((char *)d->provider - (char *)p->data));
        }
        *cb = p->cb;
    }
    pthread_mutex_unlock(&prop_lock);
    return 1;
}

static int prop_copy(const void *ctx, DWORD id, void *out, DWORD n)
{
    int ok = 0;
    pthread_mutex_lock(&prop_lock);
    struct prop *p = prop_find(ctx, id);
    if (p && p->cb >= n) {
        memcpy(out, p->data, n);
        ok = 1;
    }
    pthread_mutex_unlock(&prop_lock);
    return ok;
}

/* CryptAcquireCertificatePrivateKey(cert, flags, para, &hProvOrKey, &keySpec, &callerFree).
 * The key comes from the properties of the context: an NCrypt key handle
 * (CERT_NCRYPT_KEY_HANDLE_PROP_ID, or CERT_KEY_CONTEXT with CERT_NCRYPT_KEY_SPEC), a CryptoAPI
 * provider (CERT_KEY_PROV_HANDLE_PROP_ID, or CERT_KEY_CONTEXT), or the key provider information,
 * which names a CryptoAPI container that is opened with CryptAcquireContextW (no persisted NCrypt
 * key exists to open). A handle that belongs to the context is not the caller's to free. */
API(crypt32, BOOL, CryptAcquireCertificatePrivateKey,
    (const void *cert, DWORD flags, void *para, ULONG_PTR *phkey, DWORD *pspec, BOOL *pfree))
{
    (void)para;
    if (!cert || !phkey) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    ULONG_PTR h = 0;
    DWORD spec = 0;
    int have = 0, ncrypt = 0;
    CERT_KEY_CONTEXT_L kc;
    ULONG_PTR v;
    if (prop_copy(cert, CERT_NCRYPT_KEY_HANDLE_PROP_ID, &v, sizeof v)) {
        h = v, spec = CERT_NCRYPT_KEY_SPEC, have = ncrypt = 1;
    } else if (prop_copy(cert, CERT_KEY_CONTEXT_PROP_ID, &kc, sizeof kc)) {
        h = kc.handle, spec = kc.keyspec, have = 1;
        ncrypt = spec == CERT_NCRYPT_KEY_SPEC;
    } else if (prop_copy(cert, CERT_KEY_PROV_HANDLE_PROP_ID, &v, sizeof v)) {
        KEY_PROV_INFO_L pi;
        h = v, spec = 1 /* AT_KEYEXCHANGE */, have = 1;
        if (prop_copy(cert, CERT_KEY_PROV_INFO_PROP_ID, &pi, sizeof pi))
            spec = pi.keyspec;
    }
    if (have) {
        if (ncrypt) {
            if (!(flags & CRYPT_ACQUIRE_NCRYPT_KEY_FLAGS_MASK) || !obj_get(h, H_KEY)) {
                aw_set_last_error((DWORD)(!obj_get(h, H_KEY) ? NTE_INVALID_HANDLE : NTE_BAD_KEYSET));
                return FALSE;
            }
        } else if (flags & CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG) {
            aw_set_last_error((DWORD)NTE_BAD_KEYSET); /* only a CryptoAPI key is attached */
            return FALSE;
        }
        *phkey = h;
        if (pspec)
            *pspec = spec;
        if (pfree)
            *pfree = FALSE;
        return TRUE;
    }
    /* key provider information: open the container it names */
    pthread_mutex_lock(&prop_lock);
    struct prop *p = prop_find(cert, CERT_KEY_PROV_INFO_PROP_ID);
    KEY_PROV_INFO_L pi;
    int got = 0;
    if (p && p->cb >= sizeof pi) {
        memcpy(&pi, p->data, sizeof pi);
        got = 1;
    }
    pthread_mutex_unlock(&prop_lock);
    if (!got) {
        aw_set_last_error(CRYPT_E_NO_KEY_PROPERTY);
        return FALSE;
    }
    if (pi.type == 0 || (flags & CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG)) {
        /* an NCrypt key by container name: the software KSP here keeps no persisted keys */
        aw_set_last_error((DWORD)NTE_BAD_KEYSET);
        return FALSE;
    }
    ULONG_PTR prov = 0;
    DWORD cf = pi.flags & CRYPT_MACHINE_KEYSET;
    if (flags & CRYPT_ACQUIRE_SILENT_FLAG)
        cf |= CRYPT_SILENT;
    if (!__aw_advapi32_CryptAcquireContextW(&prov, pi.container, pi.provider, pi.type, cf))
        return FALSE; /* its error stays */
    *phkey = prov;
    if (pspec)
        *pspec = pi.keyspec;
    if (flags & CRYPT_ACQUIRE_CACHE_FLAG) {
        /* the context keeps the provider from now on */
        __aw_crypt32_CertSetCertificateContextProperty(cert, CERT_KEY_PROV_HANDLE_PROP_ID, 0, (const void *)prov);
        if (pfree)
            *pfree = FALSE;
    } else if (pfree) {
        *pfree = TRUE;
    }
    return TRUE;
}
