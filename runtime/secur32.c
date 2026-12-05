/* secur32: the SSPI surface, with Schannel (TLS) implemented over the OpenSSL DLL a program ships.
 *
 * Windows programs reach HTTPS through Schannel, and libcurl's Schannel backend calls
 * InitSecurityInterfaceA/W and then drives the SSPI token loop. This module returns that function
 * table and maps the Schannel stream operations onto OpenSSL's SSL object. The OpenSSL DLLs
 * (libssl-3-x64.dll and libcrypto-3-x64.dll) are loaded with LoadLibraryA, i.e. from the program's
 * own modules; the relinker embeds them with --bundle, so the output stays one static ELF and no
 * host libssl is linked or dlopened. A program that does not ship them gets SEC_E_SECPKG_NOT_FOUND
 * and keeps running without TLS.
 *
 * The mapping is general Win32 SSPI, not an application special case. Certificates are verified by
 * OpenSSL against the host CA bundle (SSL_CERT_FILE, then /etc/ssl/...); nothing is synthesized.
 */
#include "aw.h"
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern void *WINAPI __aw_kernel32_LoadLibraryA(const char *);
extern void *WINAPI __aw_kernel32_GetProcAddress(void *, const char *);

#define OSSL WINAPI

/* ---- SSPI types ------------------------------------------------------- */
typedef struct {
    DWORD cbBuffer;
    DWORD BufferType;
    void *pvBuffer;
} SecBuffer;
typedef struct {
    DWORD ulVersion;
    DWORD cBuffers;
    SecBuffer *pBuffers;
} SecBufferDesc;
typedef struct {
    ULONG_PTR dwLower, dwUpper;
} SecHandle;
typedef SecHandle CredHandle, CtxtHandle;

#define SEC_E_OK 0
#define SEC_I_CONTINUE_NEEDED ((LONG)0x00090312)
#define SEC_I_CONTEXT_EXPIRED ((LONG)0x00090317)
#define SEC_E_INVALID_HANDLE ((LONG)0x80090301)
#define SEC_E_INVALID_PARAMETER 0x8009035d
#define SEC_E_UNSUPPORTED_FUNCTION ((LONG)0x80090302)
#define SEC_E_INTERNAL_ERROR ((LONG)0x80090304)
#define SEC_E_SECPKG_NOT_FOUND ((LONG)0x80090305)
#define SEC_E_INVALID_TOKEN ((LONG)0x80090308)
#define SEC_E_NO_CREDENTIALS ((LONG)0x8009030E)
#define SEC_E_MESSAGE_ALTERED ((LONG)0x8009030F)
#define SEC_E_INCOMPLETE_MESSAGE ((LONG)0x80090318)
#define SEC_E_BUFFER_TOO_SMALL ((LONG)0x80090321)
#define SEC_E_WRONG_PRINCIPAL ((LONG)0x80090322)
#define SEC_E_UNTRUSTED_ROOT ((LONG)0x80090325)
#define SEC_E_ILLEGAL_MESSAGE ((LONG)0x80090326)

#define SECBUFFER_VERSION 0
#define SECBUFFER_EMPTY 0
#define SECBUFFER_DATA 1
#define SECBUFFER_TOKEN 2
#define SECBUFFER_EXTRA 5
#define SECBUFFER_STREAM_TRAILER 6
#define SECBUFFER_STREAM_HEADER 7
#define SECBUFFER_APPLICATION_PROTOCOLS 18
#define SECPKG_ATTR_STREAM_SIZES 4
#define SECPKG_ATTR_APPLICATION_PROTOCOL 35
#define SECPKG_ATTR_REMOTE_CERT_CONTEXT 0x53
#define SCHANNEL_SHUTDOWN 1

/* SCH_CREDENTIALS.dwFlags / SCHANNEL_CRED.dwFlags on x64. */
#define SCHANNEL_CRED_VERSION 4
#define SCH_CREDENTIALS_VERSION 5
#define SCHANNEL_CRED_FLAGS_OFF 72
#define SCH_CREDENTIALS_FLAGS_OFF 52
/* SCH_CREDENTIALS (version 5) puts its protocol restrictions in a TLS_PARAMETERS array: x64 offsets
 * dwFlags 52, cTlsParameters 56, pTlsParameters 64, consistent with the SDK/wine schannel.h layout
 * the flags offset above comes from. TLS_PARAMETERS: cAlpnIds 0, rgstrAlpnIds 8,
 * grbitDisabledProtocols 16, cDisabledCrypto 20, size 40. */
#define SCH_CREDENTIALS_TLSPARAMS_OFF 56
#define SCH_CREDENTIALS_PTLSPARAMS_OFF 64
#define TLS_PARAMETERS_ALPN_COUNT_OFF 0
#define TLS_PARAMETERS_ALPN_PTR_OFF 8
#define TLS_PARAMETERS_DISABLED_OFF 16
#define TLS_PARAMETERS_CDISABLEDCRYPTO_OFF 20
#define TLS_PARAMETERS_SIZE 40
#define SCH_CRED_MAX_TLS_PARAMETERS 16
/* Longest stored ALPN protocol ID, including the terminating NUL. */
#define SCH_CRED_ALPN_NAME 64
#define SECPKG_NAME_BYTES 16 /* "Schannel" rounded up, room for the name and the comment */
#define SECPKG_MAX_TOKEN (TLS_MAX_PLAIN + 2048)
static const char g_pkg_name[] = "Schannel";
#define SCH_CRED_NO_SERVERNAME_CHECK 0x00000004
#define SCH_CRED_MANUAL_CRED_VALIDATION 0x00000008
#define SCH_CRED_REVOCATION_CHECKS 0x00000700 /* END_CERT, CHAIN, CHAIN_EXCLUDE_ROOT */
#define SCHANNEL_CRED_PROTOCOLS_OFF 56
#define SP_PROT_TLS1_2_CLIENT 0x00000800
#define SP_PROT_TLS1_3_CLIENT 0x00002000
/* ISC_REQ_ALLOCATE_MEMORY: the provider allocates the output token; without it the caller supplies
 * a buffer and owns it. */
#define ISC_REQ_ALLOCATE_MEMORY 0x00000100

/* ---- OpenSSL ---------------------------------------------------------- */
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct bio_st BIO;

#define SSL_VERIFY_NONE 0
#define SSL_VERIFY_PEER 1
#define SSL_ERROR_WANT_READ 2
#define SSL_ERROR_WANT_WRITE 3
#define SSL_ERROR_SYSCALL 5
#define SSL_ERROR_ZERO_RETURN 6
#define TLS1_2_VERSION 0x0303
#define TLS1_3_VERSION 0x0304
#define BIO_CTRL_PENDING 10
/* BIO_set_mem_eof_return: value a memory BIO's read returns once its buffer is exhausted. */
#define BIO_C_SET_BUF_MEM_EOF_RETURN 130
#define SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define TLSEXT_NAMETYPE_host_name 0
#define SSL_CTRL_SET_READ_AHEAD 41
#define SSL_CTRL_SET_MIN_PROTO_VERSION 123
#define SSL_CTRL_SET_MAX_PROTO_VERSION 124

static struct {
    void *(OSSL *TLS_client_method)(void);
    void *(OSSL *SSL_CTX_new)(void *);
    void (OSSL *SSL_CTX_free)(void *);
    int (OSSL *SSL_CTX_set_verify)(void *, int, void *);
    int (OSSL *SSL_CTX_load_verify_locations)(void *, const char *, const char *);
    int (OSSL *SSL_CTX_set_default_verify_paths)(void *);
    int (OSSL *SSL_CTX_set_cipher_list)(void *, const char *);
    int (OSSL *SSL_CTX_set_ciphersuites)(void *, const char *);
    /* Windows `long` is 32 bits: a long result is eax, the upper half of rax is garbage */
    int32_t (OSSL *SSL_CTX_ctrl)(void *, int, int32_t, void *);
    void *(OSSL *SSL_new)(void *);
    void (OSSL *SSL_free)(void *);
    void (OSSL *SSL_set_connect_state)(void *);
    void (OSSL *SSL_set0_rbio)(void *, BIO *);
    void (OSSL *SSL_set0_wbio)(void *, BIO *);
    int (OSSL *SSL_do_handshake)(void *);
    int (OSSL *SSL_get_error)(void *, int);
    int (OSSL *SSL_read)(void *, void *, int);
    int (OSSL *SSL_write)(void *, const void *, int);
    int (OSSL *SSL_shutdown)(void *);
    int32_t (OSSL *SSL_ctrl)(void *, int, int32_t, void *);
    int (OSSL *SSL_set1_host)(void *, const char *);
    void *(OSSL *SSL_get0_param)(void *);
    int (OSSL *X509_VERIFY_PARAM_set1_ip_asc)(void *, const char *);
    int32_t (OSSL *SSL_get_verify_result)(void *);
    int (OSSL *SSL_set_alpn_protos)(void *, const unsigned char *, unsigned int);
    void (OSSL *SSL_get0_alpn_selected)(void *, const unsigned char **, unsigned int *);
    int (OSSL *SSL_version)(const void *);
    BIO *(OSSL *BIO_new)(const void *);
    const void *(OSSL *BIO_s_mem)(void);
    BIO *(OSSL *BIO_new_mem_buf)(const void *, int);
    int (OSSL *BIO_read)(BIO *, void *, int);
    int (OSSL *BIO_write)(BIO *, const void *, int);
    int32_t (OSSL *BIO_ctrl)(BIO *, int, int32_t, void *);
    int (OSSL *BIO_free)(BIO *);
    int (OSSL *OPENSSL_init_ssl)(uint64_t, const void *);
    uint32_t (OSSL *ERR_get_error)(void);
    void (OSSL *ERR_error_string_n)(uint32_t, char *, size_t);
    void (OSSL *ERR_clear_error)(void);
} g_ossl;

static int g_ossl_ok;
static pthread_once_t g_ossl_once = PTHREAD_ONCE_INIT;

/* Runs once per process: two threads reaching TLS at the same time must not both load the DLLs, and
 * a thread must never see a half-initialised provider. */
static void ossl_once(void)
{
    void *ssl_lib = __aw_kernel32_LoadLibraryA("libssl-3-x64.dll");
    if (!ssl_lib)
        ssl_lib = __aw_kernel32_LoadLibraryA("libssl-3.dll");
    if (!ssl_lib)
        ssl_lib = __aw_kernel32_LoadLibraryA("libssl.dll");
    void *crypto_lib = __aw_kernel32_LoadLibraryA("libcrypto-3-x64.dll");
    if (!crypto_lib)
        crypto_lib = __aw_kernel32_LoadLibraryA("libcrypto-3.dll");
    if (!crypto_lib)
        crypto_lib = __aw_kernel32_LoadLibraryA("libcrypto.dll");
    if (!ssl_lib || !crypto_lib) {
        TRACE("schannel: no OpenSSL DLL (bundle libssl-3-x64.dll and libcrypto-3-x64.dll)");
        return;
    }

#define REQ(lib, name)                                                                                     \
    do {                                                                                                   \
        g_ossl.name = (void *)__aw_kernel32_GetProcAddress(lib, #name);                                    \
        if (!g_ossl.name) {                                                                                \
            TRACE("schannel: OpenSSL is missing %s", #name);                                               \
            return;                                                                                        \
        }                                                                                                  \
    } while (0)
#define OPT(lib, name) g_ossl.name = (void *)__aw_kernel32_GetProcAddress(lib, #name)

    REQ(ssl_lib, TLS_client_method);
    REQ(ssl_lib, SSL_CTX_new);
    REQ(ssl_lib, SSL_CTX_free);
    REQ(ssl_lib, SSL_CTX_set_verify);
    REQ(ssl_lib, SSL_CTX_load_verify_locations);
    OPT(ssl_lib, SSL_CTX_set_default_verify_paths);
    REQ(ssl_lib, SSL_CTX_set_cipher_list);
    OPT(ssl_lib, SSL_CTX_set_ciphersuites);
    REQ(ssl_lib, SSL_CTX_ctrl);
    REQ(ssl_lib, SSL_new);
    REQ(ssl_lib, SSL_free);
    REQ(ssl_lib, SSL_set_connect_state);
    REQ(ssl_lib, SSL_set0_rbio);
    REQ(ssl_lib, SSL_set0_wbio);
    REQ(ssl_lib, SSL_do_handshake);
    REQ(ssl_lib, SSL_get_error);
    REQ(ssl_lib, SSL_read);
    REQ(ssl_lib, SSL_write);
    REQ(ssl_lib, SSL_shutdown);
    REQ(ssl_lib, SSL_ctrl);
    OPT(ssl_lib, SSL_set1_host);
    OPT(ssl_lib, SSL_get0_param);
    OPT(crypto_lib, X509_VERIFY_PARAM_set1_ip_asc);
    REQ(ssl_lib, SSL_get_verify_result);
    OPT(ssl_lib, SSL_set_alpn_protos);
    /* Required, not optional: the post-handshake per-ALPN version check must always run, so a
     * missing getter leaves TLS unavailable instead of silently skipping a scoped rule. */
    REQ(ssl_lib, SSL_get0_alpn_selected);
    REQ(ssl_lib, SSL_version);
    REQ(crypto_lib, BIO_new);
    REQ(crypto_lib, BIO_s_mem);
    REQ(crypto_lib, BIO_new_mem_buf);
    REQ(crypto_lib, BIO_read);
    REQ(crypto_lib, BIO_write);
    REQ(crypto_lib, BIO_ctrl);
    REQ(crypto_lib, BIO_free);
    OPT(ssl_lib, OPENSSL_init_ssl);
    OPT(crypto_lib, ERR_get_error);
    OPT(crypto_lib, ERR_error_string_n);
    /* SSL_get_error() reads the thread's error queue: an entry left by an earlier failure would
     * turn a plain "want read" into a fatal error, so the queue is cleared before each call. */
    REQ(crypto_lib, ERR_clear_error);
#undef REQ
#undef OPT

    if (g_ossl.OPENSSL_init_ssl)
        g_ossl.OPENSSL_init_ssl(0, NULL);
    g_ossl_ok = 1;
    TRACE("schannel: loaded OpenSSL from the program's DLLs");
}

static int load_ossl(void)
{
    pthread_once(&g_ossl_once, ossl_once);
    return g_ossl_ok;
}

/* An exhausted memory BIO only means the caller has not supplied the rest yet; return -1 so
 * OpenSSL reports WANT_READ instead of treating it as a fatal mid-handshake EOF. */
static void bio_soft_eof(BIO *b)
{
    if (b)
        g_ossl.BIO_ctrl(b, BIO_C_SET_BUF_MEM_EOF_RETURN, -1, NULL);
}

/* ---- credentials and contexts ---------------------------------------- */
#define CRED_MAGIC ((ULONG_PTR)0x5343484E) /* 'SCHN' */
#define CTX_MAGIC ((ULONG_PTR)0x53435458)  /* 'SCTX' */
#define TLS_MAX_PLAIN 16384
#define TLS_MAX_TRAILER 64
/* A TLS 1.3 KeyUpdate is a handshake record OpenSSL may emit before the application record a write
 * asked for: a 5-byte header, a one-byte handshake type, up to two payload bytes and the AEAD tag
 * (the inner content type included), so 64 leaves ample room. The staging buffer holds the largest
 * record one EncryptMessage call can emit. */
#define TLS_CONTROL_MAX 64
#define TLS_STAGE_MAX (5 + TLS_MAX_PLAIN + TLS_MAX_TRAILER + TLS_CONTROL_MAX)

/* TLS_PARAMETERS.rgstrAlpnIds points at an array of Windows UNICODE_STRINGs. */
typedef struct {
    USHORT Length, MaximumLength;
    WCHAR *Buffer;
} aw_unicode_string;

typedef struct {
    char name[SCH_CRED_ALPN_NAME]; /* ASCII ALPN protocol ID this rule is scoped to */
    DWORD disabled;                /* versions the rule disables for that ALPN */
} schannel_alpn_rule;

typedef struct {
    SSL_CTX *ctx;
    int verify_peer, verify_host;
    DWORD global_disabled;  /* versions disabled for every connection (cAlpnIds == 0) */
    unsigned alpn_count;    /* number of ALPN-scoped rules */
    schannel_alpn_rule alpn[SCH_CRED_MAX_TLS_PARAMETERS];
} schannel_cred;

typedef struct {
    schannel_cred *cred;
    SSL *ssl;
    BIO *wbio, *rbio;
    pthread_mutex_t lock; /* Schannel permits one encrypt and one decrypt at a time; OpenSSL on one
                           * SSL object and its BIOs does not, so each SSPI operation holds this. */
    int handshake_done, shutdown, fed;
    /* A record SSL_write committed but the caller's buffers could not hold: kept so the retry can
     * hand it over instead of the record being dropped, which would desynchronise the TLS 1.3
     * sequence numbers. */
    unsigned char *pending;
    int pending_len, pending_data_len;
} schannel_ctx;

/* Full-string equality, case-insensitively (ASCII). A package name is matched whole: a name that
 * merely contains "schannel" or "unified", such as "Unrelated Unified Provider", is a different
 * package and must not be claimed. */
static int ci_equal(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    for (; *a && *b; a++, b++)
        if ((*a | 32) != (*b | 32))
            return 0;
    return *a == 0 && *b == 0;
}

static int is_schannel_package(const char *p)
{
    /* The two documented names: "Schannel" and libcurl's UNISP_NAME,
     * "Microsoft Unified Security Protocol Provider". */
    return ci_equal(p, "Schannel") || ci_equal(p, "Microsoft Unified Security Protocol Provider");
}

static schannel_cred *cred_from(void *handle)
{
    if (!handle)
        return NULL;
    ULONG_PTR *h = handle;
    if (h[1] != CRED_MAGIC)
        return NULL;
    return (schannel_cred *)h[0];
}

static schannel_ctx *ctx_from(void *handle)
{
    if (!handle)
        return NULL;
    ULONG_PTR *h = handle;
    if (h[1] != CTX_MAGIC)
        return NULL;
    return (schannel_ctx *)h[0];
}

static void set_handle(void *handle, void *ptr, ULONG_PTR magic)
{
    ULONG_PTR *h = handle;
    h[0] = (ULONG_PTR)ptr;
    h[1] = magic;
}

static DWORD cred_field(void *auth_data, DWORD sch_cred_off)
{
    DWORD ver = 0, flags = 0;
    if (!auth_data)
        return 0;
    memcpy(&ver, auth_data, sizeof ver);
    if (ver == SCHANNEL_CRED_VERSION)
        memcpy(&flags, (char *)auth_data + sch_cred_off, sizeof flags);
    return flags;
}

static DWORD cred_flags(void *auth_data)
{
    DWORD ver = 0, flags = 0;
    if (!auth_data)
        return 0;
    memcpy(&ver, auth_data, sizeof ver);
    if (ver == SCH_CREDENTIALS_VERSION)
        memcpy(&flags, (char *)auth_data + SCH_CREDENTIALS_FLAGS_OFF, sizeof flags);
    else if (ver == SCHANNEL_CRED_VERSION)
        memcpy(&flags, (char *)auth_data + SCHANNEL_CRED_FLAGS_OFF, sizeof flags);
    return flags;
}

/* Convert one UTF-16 ALPN ID to a NUL-terminated ASCII name. Returns -1 for an empty, odd-length,
 * oversized or unreadable ID, which the caller refuses rather than matching wrongly. */
static int alpn_name(const aw_unicode_string *u, char *out)
{
    if (!u->Buffer || u->Length == 0 || (u->Length & 1))
        return -1;
    int n = aw_w2u_buf(u->Buffer, u->Length / (int)sizeof(WCHAR), out, SCH_CRED_ALPN_NAME);
    if (n <= 0 || n >= SCH_CRED_ALPN_NAME)
        return -1;
    return 0;
}

/* 1 when every rule scoped to this ALPN forbids the version; 0 when it has no rule, or one allows. */
static int alpn_forbids(const schannel_cred *cr, const char *name, DWORD bit)
{
    int seen = 0;
    for (unsigned i = 0; i < cr->alpn_count; i++) {
        if (strcmp(cr->alpn[i].name, name) != 0)
            continue;
        if (!(cr->alpn[i].disabled & bit))
            return 0;
        seen = 1;
    }
    return seen;
}

/* Split a version-5 credential's TLS_PARAMETERS into the global version mask and per-ALPN rules.
 * Returns -1 for a list this provider cannot honour or read safely, which the caller refuses. The
 * per-ALPN rules are stored, not applied: OpenSSL has one version range per connection. */
static int v5_tls_restrictions(void *auth_data, schannel_cred *cr)
{
    DWORD ver = 0, count = 0;
    void *list = NULL;
    if (!auth_data)
        return 0;
    memcpy(&ver, auth_data, sizeof ver);
    if (ver != SCH_CREDENTIALS_VERSION)
        return 0;
    memcpy(&count, (char *)auth_data + SCH_CREDENTIALS_TLSPARAMS_OFF, sizeof count);
    memcpy(&list, (char *)auth_data + SCH_CREDENTIALS_PTLSPARAMS_OFF, sizeof list);
    if (!count)
        return 0;
    if (!list || count > SCH_CRED_MAX_TLS_PARAMETERS)
        return -1;
    for (DWORD i = 0; i < count; i++) {
        void *e = (char *)list + (size_t)i * TLS_PARAMETERS_SIZE;
        DWORD nalpn = 0, disabled = 0, ncrypto = 0;
        void *alpn_ids = NULL;
        memcpy(&nalpn, (char *)e + TLS_PARAMETERS_ALPN_COUNT_OFF, sizeof nalpn);
        memcpy(&alpn_ids, (char *)e + TLS_PARAMETERS_ALPN_PTR_OFF, sizeof alpn_ids);
        memcpy(&disabled, (char *)e + TLS_PARAMETERS_DISABLED_OFF, sizeof disabled);
        memcpy(&ncrypto, (char *)e + TLS_PARAMETERS_CDISABLEDCRYPTO_OFF, sizeof ncrypto);
        /* cDisabledCrypto names CNG algorithms this provider cannot map to OpenSSL ciphers, so any
         * such restriction is refused, never ignored. */
        if (ncrypto)
            return -1;
        if (!nalpn) {
            cr->global_disabled |= disabled;
            continue;
        }
        if (!alpn_ids)
            return -1;
        for (DWORD k = 0; k < nalpn; k++) {
            aw_unicode_string id;
            if (cr->alpn_count >= SCH_CRED_MAX_TLS_PARAMETERS)
                return -1;
            memcpy(&id, (char *)alpn_ids + (size_t)k * sizeof id, sizeof id);
            schannel_alpn_rule *r = &cr->alpn[cr->alpn_count];
            if (alpn_name(&id, r->name) < 0)
                return -1;
            r->disabled = disabled;
            cr->alpn_count++;
        }
    }
    return 0;
}

/* A version survives when the global entry allows it and, if an ALPN was offered, at least one
 * offered ALPN allows it. With no ALPN offered only the global entry applies. */
static int conn_version_ok(const schannel_cred *cr, const unsigned char *alpn, unsigned int alpn_len,
                           DWORD bit)
{
    if (cr->global_disabled & bit)
        return 0;
    int offered = 0;
    for (unsigned int off = 0; alpn && off < alpn_len;) {
        unsigned int n = alpn[off++];
        if (n == 0 || n > alpn_len - off)
            break;
        offered = 1;
        if (n >= SCH_CRED_ALPN_NAME)
            return 1; /* no stored rule can name a protocol this long */
        char name[SCH_CRED_ALPN_NAME];
        memcpy(name, alpn + off, n);
        name[n] = 0;
        if (!alpn_forbids(cr, name, bit))
            return 1;
        off += n;
    }
    return !offered;
}

static void load_ca(SSL_CTX *ctx)
{
    const char *file = getenv("SSL_CERT_FILE");
    if (file && *file && g_ossl.SSL_CTX_load_verify_locations(ctx, file, NULL) == 1)
        return;
    if (g_ossl.SSL_CTX_load_verify_locations(ctx, "/etc/ssl/certs/ca-certificates.crt", NULL) == 1)
        return;
    if (g_ossl.SSL_CTX_load_verify_locations(ctx, "/etc/ssl/cert.pem", NULL) == 1)
        return;
    if (g_ossl.SSL_CTX_set_default_verify_paths)
        g_ossl.SSL_CTX_set_default_verify_paths(ctx);
}

/* True only for a dotted-quad IPv4 literal (and any IPv6 literal). An IP literal is not a valid SNI
 * host_name, so SNI is skipped for it; identity is still checked, because SSL_set1_host matches SAN
 * iPAddress entries as well as DNS names. */
static int looks_like_ip(const char *h)
{
    int parts = 0, digits = 0, value = 0;
    if (strchr(h, ':'))
        return 1; /* IPv6 literal: any name containing ':' is not an SNI DNS name */
    for (const char *p = h; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            value = value * 10 + (*p - '0');
            if (value > 255 || ++digits > 3)
                return 0;
        } else if (*p == '.') {
            if (!digits)
                return 0;
            parts++;
            digits = value = 0;
        } else {
            return 0;
        }
    }
    return parts == 3 && digits > 0;
}

/* Length of the complete-record prefix of [p, p+n): the offset of the first partial record, n
 * when all are complete, -1 when not TLS. Only that prefix may reach OpenSSL, which treats EOF
 * mid-record as fatal. */
static int records_prefix(const unsigned char *p, int n)
{
    int off = 0;
    while (off < n) {
        if (n - off < 5)
            return off;
        unsigned char type = p[off];
        if (type != 0x14 && type != 0x15 && type != 0x16 && type != 0x17)
            return -1;
        int len = (p[off + 3] << 8) | p[off + 4];
        if (len <= 0 || len > 18432)
            return -1;
        if (n - off - 5 < len)
            return off;
        off += 5 + len;
    }
    return off;
}

static schannel_ctx *new_context(schannel_cred *cr, const char *host, int verify_host,
                                 const unsigned char *alpn, unsigned int alpn_len, int *unsupported)
{
    TRACE("schannel: new_context host=%s verify_host=%d alpn=%u", host ? host : "(null)", verify_host,
          alpn_len);
    if (unsupported)
        *unsupported = 0;
    schannel_ctx *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    if (pthread_mutex_init(&c->lock, NULL) != 0) {
        free(c);
        return NULL;
    }
    c->cred = cr;
    c->ssl = g_ossl.SSL_new(cr->ctx);
    c->wbio = g_ossl.BIO_new(g_ossl.BIO_s_mem());
    if (!c->ssl || !c->wbio) {
        if (c->ssl)
            g_ossl.SSL_free(c->ssl);
        else if (c->wbio)
            g_ossl.BIO_free(c->wbio);
        pthread_mutex_destroy(&c->lock);
        free(c);
        return NULL;
    }
    g_ossl.SSL_set0_wbio(c->ssl, c->wbio);
    /* SSL_do_handshake needs both directions; the initial read BIO is empty and reports
     * WANT_READ after the ClientHello is written. */
    c->rbio = g_ossl.BIO_new(g_ossl.BIO_s_mem());
    bio_soft_eof(c->rbio);
    if (!c->rbio) {
        g_ossl.SSL_free(c->ssl);
        pthread_mutex_destroy(&c->lock);
        free(c);
        return NULL;
    }
    g_ossl.SSL_set0_rbio(c->ssl, c->rbio);
    g_ossl.SSL_set_connect_state(c->ssl);
    /* A v5 credential's per-ALPN rules resolve to one range for this connection: a version
     * survives when the global entry allows it and an offered ALPN allows it. OpenSSL has one range
     * per connection, so the selected ALPN is re-checked after the handshake. */
    if (cr->global_disabled || cr->alpn_count) {
        int ok12 = conn_version_ok(cr, alpn, alpn_len, SP_PROT_TLS1_2_CLIENT);
        int ok13 = conn_version_ok(cr, alpn, alpn_len, SP_PROT_TLS1_3_CLIENT);
        if (!ok12 && !ok13) {
            if (unsupported)
                *unsupported = 1;
            g_ossl.SSL_free(c->ssl);
            pthread_mutex_destroy(&c->lock);
            free(c);
            return NULL;
        }
        g_ossl.SSL_ctrl(c->ssl, SSL_CTRL_SET_MIN_PROTO_VERSION,
                        ok12 ? TLS1_2_VERSION : TLS1_3_VERSION, NULL);
        g_ossl.SSL_ctrl(c->ssl, SSL_CTRL_SET_MAX_PROTO_VERSION,
                        ok13 ? TLS1_3_VERSION : TLS1_2_VERSION, NULL);
    }
    if (host && *host) {
        /* SNI carries a DNS name only, so an IP literal is not sent. */
        if (!looks_like_ip(host))
            g_ossl.SSL_ctrl(c->ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, (void *)host);
        /* Chain validation alone accepts a trusted certificate for any name, so a requested
         * identity check that cannot be installed is a failure, not a fallback. A DNS name is checked
         * by SSL_set1_host; an IP literal against the certificate's iPAddress SAN through
         * X509_VERIFY_PARAM_set1_ip_asc on the verify parameter. */
        if (cr->verify_peer && verify_host) {
            int ok;
            if (looks_like_ip(host)) {
                void *param = g_ossl.SSL_get0_param ? g_ossl.SSL_get0_param(c->ssl) : NULL;
                ok = param && g_ossl.X509_VERIFY_PARAM_set1_ip_asc &&
                     g_ossl.X509_VERIFY_PARAM_set1_ip_asc(param, host) == 1;
            } else {
                ok = g_ossl.SSL_set1_host && g_ossl.SSL_set1_host(c->ssl, host) == 1;
            }
            if (!ok) {
                TRACE("schannel: cannot check the peer identity for %s", host);
                g_ossl.SSL_free(c->ssl);
                pthread_mutex_destroy(&c->lock);
                free(c);
                return NULL;
            }
        }
    }
    if (alpn && alpn_len && g_ossl.SSL_set_alpn_protos)
        g_ossl.SSL_set_alpn_protos(c->ssl, alpn, alpn_len);
    return c;
}

static void free_context(schannel_ctx *c)
{
    if (!c)
        return;
    if (c->ssl)
        g_ossl.SSL_free(c->ssl);
    free(c->pending);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

/* Move whatever OpenSSL queued into the caller's output descriptor. With ISC_REQ_ALLOCATE_MEMORY
 * the provider allocates and the caller releases the token with FreeContextBuffer; without it the
 * caller's SECBUFFER_TOKEN buffer must hold the token. */
static LONG drain_output(schannel_ctx *c, SecBufferDesc *out, int allocate)
{
    int n = (int)g_ossl.BIO_ctrl(c->wbio, BIO_CTRL_PENDING, 0, NULL);
    if (out && out->cBuffers && !allocate) {
        /* the caller's own buffer: keep it, and say how much of it the token fills (none when
         * OpenSSL has nothing to send); a token that does not fit stays queued for a retry */
        SecBuffer *b = &out->pBuffers[0];
        void *buf = b->pvBuffer;
        DWORD cap = b->cbBuffer;
        b->BufferType = SECBUFFER_TOKEN;
        b->cbBuffer = 0;
        if (n <= 0)
            return SEC_E_OK;
        if (!buf || cap < (DWORD)n)
            return SEC_E_BUFFER_TOO_SMALL;
        int got = g_ossl.BIO_read(c->wbio, buf, n);
        if (got != n)
            return SEC_E_INTERNAL_ERROR;
        b->cbBuffer = (DWORD)got;
        return SEC_E_OK;
    }
    if (out)
        for (DWORD i = 0; i < out->cBuffers; i++) {
            out->pBuffers[i].BufferType = SECBUFFER_EMPTY;
            out->pBuffers[i].cbBuffer = 0;
            out->pBuffers[i].pvBuffer = NULL;
        }
    if (n <= 0 || !out || out->cBuffers == 0)
        return SEC_E_OK;
    SecBuffer *b = &out->pBuffers[0];
    unsigned char *p = malloc((size_t)n);
    if (!p)
        return SEC_E_INTERNAL_ERROR;
    int got = g_ossl.BIO_read(c->wbio, p, n);
    if (got <= 0) {
        free(p);
        return SEC_E_INTERNAL_ERROR;
    }
    b->BufferType = SECBUFFER_TOKEN;
    b->pvBuffer = p;
    b->cbBuffer = (DWORD)got;
    return SEC_E_OK;
}

static LONG verify_error(SSL *ssl)
{
    int32_t v = g_ossl.SSL_get_verify_result(ssl);
    if (v == 62 /* X509_V_ERR_HOSTNAME_MISMATCH */)
        return SEC_E_WRONG_PRINCIPAL;
    if (v != 0)
        return SEC_E_UNTRUSTED_ROOT;
    return SEC_E_ILLEGAL_MESSAGE;
}

/* ---- SSPI functions --------------------------------------------------- */
API(secur32, LONG, AcquireCredentialsHandleA,
    (char *principal, char *package, DWORD use, void *logon_id, void *auth_data, void *get_key,
     void *get_key_arg, void *cred_out, void *expiry))
{
    (void)principal;
    (void)use;
    (void)logon_id;
    (void)get_key;
    (void)get_key_arg;
    (void)expiry;
    if (!cred_out || !load_ossl() || !is_schannel_package(package))
        return SEC_E_SECPKG_NOT_FOUND;

    schannel_cred *cr = calloc(1, sizeof *cr);
    if (!cr)
        return SEC_E_INTERNAL_ERROR;
    DWORD flags = cred_flags(auth_data);
    /* Honour the caller's flags: MANUAL_CRED_VALIDATION and NO_SERVERNAME_CHECK each turn the
     * matching OpenSSL check off. curl sends this pair when CURLOPT_SSL_VERIFYPEER/HOST are off.
     * A caller that asked for manual validation gets SEC_E_UNSUPPORTED_FUNCTION from
     * SECPKG_ATTR_REMOTE_CERT_CONTEXT, so an unchecked certificate is never silently accepted. */
    cr->verify_host = (flags & SCH_CRED_NO_SERVERNAME_CHECK) == 0;
    cr->verify_peer = (flags & SCH_CRED_MANUAL_CRED_VALIDATION) == 0;
    /* Revocation (CRL/OCSP) is not checked: the chain and host name are verified against the host's
     * CA bundle, but a revoked certificate that is otherwise valid is accepted. */
    if (flags & SCH_CRED_REVOCATION_CHECKS)
        TRACE("schannel: certificate revocation checking was requested (flags %#x) and is not performed",
              (unsigned)flags);
    /* SCHANNEL_CRED.grbitEnabledProtocols restricts the versions the credential may use. Only the
     * two AEAD version levels this provider speaks are understood; a credential that excludes both
     * cannot be honoured. */
    DWORD proto = cred_field(auth_data, SCHANNEL_CRED_PROTOCOLS_OFF);
    DWORD min_ver = TLS1_2_VERSION, max_ver = TLS1_3_VERSION;
    if (proto && !(proto & (SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT))) {
        free(cr);
        return SEC_E_UNSUPPORTED_FUNCTION;
    }
    if (proto) {
        if (!(proto & SP_PROT_TLS1_3_CLIENT))
            max_ver = TLS1_2_VERSION;
        if (!(proto & SP_PROT_TLS1_2_CLIENT))
            min_ver = TLS1_3_VERSION;
    }
    /* A version-5 credential restricts versions through TLS_PARAMETERS, not grbitEnabledProtocols.
     * Keep the global mask and the per-ALPN rules on the credential; they are applied per connection,
     * where the client's ALPN offer is known. */
    if (v5_tls_restrictions(auth_data, cr) < 0) {
        free(cr);
        return SEC_E_UNSUPPORTED_FUNCTION;
    }
    cr->ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_client_method());
    if (!cr->ctx) {
        free(cr);
        return SEC_E_INTERNAL_ERROR;
    }
    g_ossl.SSL_CTX_ctrl(cr->ctx, SSL_CTRL_SET_MIN_PROTO_VERSION, (int32_t)min_ver, NULL);
    g_ossl.SSL_CTX_ctrl(cr->ctx, SSL_CTRL_SET_MAX_PROTO_VERSION, (int32_t)max_ver, NULL);
    g_ossl.SSL_CTX_set_verify(cr->ctx, cr->verify_peer ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, NULL);
    g_ossl.SSL_CTX_set_cipher_list(cr->ctx, "ECDHE+AESGCM:ECDHE+CHACHA20:!aNULL:!MD5");
    if (g_ossl.SSL_CTX_set_ciphersuites)
        g_ossl.SSL_CTX_set_ciphersuites(cr->ctx,
                                        "TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256:"
                                        "TLS_AES_128_GCM_SHA256");
    g_ossl.SSL_CTX_ctrl(cr->ctx, SSL_CTRL_SET_READ_AHEAD, 0, NULL);
    load_ca(cr->ctx);
    set_handle(cred_out, cr, CRED_MAGIC);
    return SEC_E_OK;
}

API(secur32, LONG, AcquireCredentialsHandleW,
    (WCHAR *principal, WCHAR *package, DWORD use, void *logon_id, void *auth_data, void *get_key,
     void *get_key_arg, void *cred_out, void *expiry))
{
    char *pkg = package ? aw_w2u(package, -1) : NULL;
    LONG rc = __aw_secur32_AcquireCredentialsHandleA((char *)principal, pkg, use, logon_id, auth_data, get_key,
                                                     get_key_arg, cred_out, expiry);
    free(pkg);
    return rc;
}

API(secur32, LONG, FreeCredentialsHandle, (void *cred))
{
    schannel_cred *cr = cred_from(cred);
    if (!cr)
        return SEC_E_INVALID_HANDLE;
    if (cr->ctx)
        g_ossl.SSL_CTX_free(cr->ctx);
    free(cr);
    ULONG_PTR *h = cred;
    h[0] = h[1] = 0;
    return SEC_E_OK;
}

API(secur32, LONG, InitializeSecurityContextA,
    (void *cred, void *ctx_in, const char *target, DWORD req_flags, DWORD reserved1, DWORD target_data_rep,
     void *input, DWORD reserved2, void *ctx_out, void *output, DWORD *attrs, long long *expiry))
{
    TRACE("schannel: ISC entry ctx=%p target=%s", ctx_in, target ? target : "(null)");
    (void)reserved1;
    (void)target_data_rep;
    (void)reserved2;
    schannel_cred *cr = cred_from(cred);
    schannel_ctx *c = ctx_from(ctx_in);

    SecBufferDesc *in = input, *out = output;
    if (!c) {
        if (!cr || !ctx_out)
            return SEC_E_INVALID_HANDLE;
        const unsigned char *alpn = NULL;
        unsigned int alpn_len = 0;
        if (in && in->cBuffers > 0 && in->pBuffers[0].BufferType == SECBUFFER_APPLICATION_PROTOCOLS &&
            in->pBuffers[0].cbBuffer >= 10) {
            unsigned char *b = in->pBuffers[0].pvBuffer;
            DWORD ext;
            WORD list_len;
            memcpy(&ext, b + 4, sizeof ext);
            memcpy(&list_len, b + 8, sizeof list_len);
            /* SecApplicationProtocolNegotiationExt_ALPN == 2, not 0. */
            if (ext == 2 && list_len <= in->pBuffers[0].cbBuffer - 10) {
                alpn = b + 10;
                alpn_len = list_len;
            }
        }
        int unsupported = 0;
        c = new_context(cr, target, cr->verify_host, alpn, alpn_len, &unsupported);
        if (!c)
            return unsupported ? SEC_E_UNSUPPORTED_FUNCTION : SEC_E_INTERNAL_ERROR;
        set_handle(ctx_out, c, CTX_MAGIC);
    } else if (!cr) {
        /* Schannel permits a NULL phCredential once the context exists: the continuation uses the
         * credential the context was created with. */
        cr = c->cred;
    }

    int allocate = (req_flags & ISC_REQ_ALLOCATE_MEMORY) != 0;
    pthread_mutex_lock(&c->lock);
    if (c->shutdown) {
        LONG rc = drain_output(c, out, allocate);
        if (attrs)
            *attrs = req_flags;
        if (expiry)
            *expiry = 0;
        pthread_mutex_unlock(&c->lock);
        return rc;
    }
    int fed_token = 0;
    if (in && in->cBuffers > 0 && in->pBuffers[0].BufferType == SECBUFFER_TOKEN &&
        in->pBuffers[0].cbBuffer > 0) {
        /* A partial trailing record cannot be fed to OpenSSL. This is the handshake, so unlike
         * DecryptMessage there is no EXTRA slot to return on a still-continuing handshake: the
         * records after the prefix belong to the same server flight and the caller must accumulate
         * and resubmit the whole token. Ask for the rest instead of feeding a truncated record. */
        int tlen = (int)in->pBuffers[0].cbBuffer;
        int prefix = records_prefix(in->pBuffers[0].pvBuffer, tlen);
        {
            const unsigned char *b = in->pBuffers[0].pvBuffer;
            TRACE("schannel: ISC input len=%d prefix=%d %02x %02x %02x %02x %02x type=%u", tlen, prefix,
                  tlen > 0 ? b[0] : 0, tlen > 1 ? b[1] : 0, tlen > 2 ? b[2] : 0, tlen > 3 ? b[3] : 0,
                  tlen > 4 ? b[4] : 0, in->pBuffers[0].BufferType);
        }
        if (prefix >= 0 && prefix < tlen) {
            pthread_mutex_unlock(&c->lock);
            return SEC_E_INCOMPLETE_MESSAGE;
        }
        BIO *rbio = g_ossl.BIO_new_mem_buf(in->pBuffers[0].pvBuffer, (int)in->pBuffers[0].cbBuffer);
        if (!rbio) {
            pthread_mutex_unlock(&c->lock);
            return SEC_E_INTERNAL_ERROR;
        }
        bio_soft_eof(rbio);
        g_ossl.SSL_set0_rbio(c->ssl, rbio);
        c->rbio = rbio;
        fed_token = 1;
    }

    g_ossl.ERR_clear_error();
    int r = g_ossl.SSL_do_handshake(c->ssl);
    LONG rc;
    if (r == 1) {
        c->handshake_done = 1;
        rc = SEC_E_OK;
        /* OpenSSL has one version range per connection, so a per-ALPN restriction is only knowable
         * once the server has selected an ALPN: reject a negotiated version that the selected
         * ALPN's rules (or the global entry) forbid. With no ALPN only the global entries applied. */
        const unsigned char *sel = NULL;
        unsigned int sel_len = 0;
        g_ossl.SSL_get0_alpn_selected(c->ssl, &sel, &sel_len);
        int ver = g_ossl.SSL_version(c->ssl);
        DWORD bit = ver == TLS1_3_VERSION  ? SP_PROT_TLS1_3_CLIENT
                    : ver == TLS1_2_VERSION ? SP_PROT_TLS1_2_CLIENT
                                            : 0;
        if (sel && sel_len && sel_len < SCH_CRED_ALPN_NAME && bit) {
            char name[SCH_CRED_ALPN_NAME];
            memcpy(name, sel, sel_len);
            name[sel_len] = 0;
            if ((cr->global_disabled & bit) || alpn_forbids(cr, name, bit))
                rc = SEC_E_ILLEGAL_MESSAGE;
        }
    } else {
        int e = g_ossl.SSL_get_error(c->ssl, r);
        char ebuf[256] = {0};
        uint32_t qe = 0;
        if (g_ossl.ERR_get_error)
            qe = g_ossl.ERR_get_error();
        if (qe && g_ossl.ERR_error_string_n)
            g_ossl.ERR_error_string_n(qe, ebuf, sizeof ebuf);
        TRACE("schannel: ISC handshake done=%d r=%d error=%d verify=%d queue=%#x %s",
              c->handshake_done, r, e, (int)g_ossl.SSL_get_verify_result(c->ssl), (unsigned)qe, ebuf);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ||
            /* A memory BIO hands OpenSSL EOF at the end of a short token; that is "read more",
             * not a fatal TLS error, when the caller did supply a token. */
            (e == SSL_ERROR_SYSCALL && fed_token))
            rc = SEC_I_CONTINUE_NEEDED;
        else if (e == SSL_ERROR_ZERO_RETURN)
            rc = SEC_E_ILLEGAL_MESSAGE;
        else
            rc = verify_error(c->ssl);
    }
    if (attrs)
        *attrs = req_flags;
    if (expiry)
        *expiry = 0;
    LONG d = drain_output(c, out, allocate);
    if (d != SEC_E_OK) {
        pthread_mutex_unlock(&c->lock);
        return d;
    }
    /* A failed handshake may have queued an alert. Callers (curl) do not send or free an output
     * token when the call fails, so an allocated one is dropped here instead of leaking. */
    if (rc < 0 && allocate && out && out->cBuffers && out->pBuffers[0].pvBuffer) {
        free(out->pBuffers[0].pvBuffer);
        out->pBuffers[0].pvBuffer = NULL;
        out->pBuffers[0].cbBuffer = 0;
        out->pBuffers[0].BufferType = SECBUFFER_EMPTY;
    }
    /* Tell the caller how many trailing bytes of its token OpenSSL did not consume. libcurl keeps
     * them and resubmits them, so application data that arrived with the server's Finished is not
     * lost. */
    if (rc == SEC_E_OK && in && in->cBuffers > 1 && c->rbio) {
        int extra = (int)g_ossl.BIO_ctrl(c->rbio, BIO_CTRL_PENDING, 0, NULL);
        if (extra > 0) {
            in->pBuffers[1].BufferType = SECBUFFER_EXTRA;
            in->pBuffers[1].cbBuffer = (DWORD)extra;
            in->pBuffers[1].pvBuffer = NULL;
        }
    }
    pthread_mutex_unlock(&c->lock);
    if (ctx_out)
        set_handle(ctx_out, c, CTX_MAGIC);
    return rc;
}

API(secur32, LONG, InitializeSecurityContextW,
    (void *cred, void *ctx_in, const WCHAR *target, DWORD req_flags, DWORD reserved1, DWORD target_data_rep,
     void *input, DWORD reserved2, void *ctx_out, void *output, DWORD *attrs, long long *expiry))
{
    char *host = target ? aw_w2u(target, -1) : NULL;
    LONG rc = __aw_secur32_InitializeSecurityContextA(cred, ctx_in, host, req_flags, reserved1, target_data_rep,
                                                      input, reserved2, ctx_out, output, attrs, expiry);
    free(host);
    return rc;
}

API(secur32, LONG, DeleteSecurityContext, (void *ctx))
{
    schannel_ctx *c = ctx_from(ctx);
    if (!c)
        return SEC_E_INVALID_HANDLE;
    ULONG_PTR *h = ctx;
    h[0] = h[1] = 0;
    /* Acquire to wait for any in-flight operation before freeing the SSL object. */
    pthread_mutex_lock(&c->lock);
    pthread_mutex_unlock(&c->lock);
    free_context(c);
    return SEC_E_OK;
}

API(secur32, LONG, CompleteAuthToken, (void *ctx, void *token))
{
    (void)ctx;
    (void)token;
    return SEC_E_OK;
}

API(secur32, LONG, ApplyControlToken, (void *ctx, void *msg))
{
    schannel_ctx *c = ctx_from(ctx);
    SecBufferDesc *m = msg;
    if (!c)
        return SEC_E_INVALID_HANDLE;
    if (m && m->cBuffers > 0 && m->pBuffers[0].BufferType == SECBUFFER_TOKEN &&
        m->pBuffers[0].cbBuffer >= sizeof(DWORD)) {
        DWORD shut;
        memcpy(&shut, m->pBuffers[0].pvBuffer, sizeof shut);
        if (shut == SCHANNEL_SHUTDOWN) {
            pthread_mutex_lock(&c->lock);
            c->shutdown = 1;
            g_ossl.SSL_shutdown(c->ssl);
            pthread_mutex_unlock(&c->lock);
            return SEC_E_OK;
        }
    }
    return SEC_E_UNSUPPORTED_FUNCTION;
}

API(secur32, LONG, QueryContextAttributesA, (void *ctx, DWORD attr, void *out))
{
    schannel_ctx *c = ctx_from(ctx);
    TRACE("schannel: QueryContextAttributes attr=%u", attr);
    if (!c)
        return SEC_E_INVALID_HANDLE;
    if (attr == SECPKG_ATTR_STREAM_SIZES) {
        DWORD *s = out;
        s[0] = 5;
        s[1] = TLS_MAX_TRAILER;
        s[2] = TLS_MAX_PLAIN;
        s[3] = 4;
        s[4] = 0;
        return SEC_E_OK;
    }
    if (attr == SECPKG_ATTR_APPLICATION_PROTOCOL) {
        struct {
            LONG status, ext;
            unsigned char size;
            unsigned char id[255];
        } *p = out;
        memset(p, 0, sizeof *p);
        p->ext = 0; /* SecApplicationProtocolNegotiationExt_ALPN */
        const unsigned char *proto = NULL;
        unsigned int len = 0;
        /* SSL_get0_alpn_selected returns void: a selection is indicated by a non-NULL name. */
        if (g_ossl.SSL_get0_alpn_selected)
            g_ossl.SSL_get0_alpn_selected(c->ssl, &proto, &len);
        TRACE("schannel: alpn proto=%p len=%u", (void *)proto, len);
        if (proto && len) {
            p->status = 1; /* SecApplicationProtocolNegotiationStatus_Success */
            p->ext = 2;    /* SecApplicationProtocolNegotiationExt_ALPN */
            if (len > 255)
                len = 255;
            p->size = (unsigned char)len;
            memcpy(p->id, proto, len);
        }
        TRACE("schannel: QueryContextAttributes done");
        return SEC_E_OK;
    }
    /* SECPKG_ATTR_REMOTE_CERT_CONTEXT and every other unimplemented attribute. */
    return SEC_E_UNSUPPORTED_FUNCTION;
}

API(secur32, LONG, QueryContextAttributesW, (void *ctx, DWORD attr, void *out))
{
    return __aw_secur32_QueryContextAttributesA(ctx, attr, out);
}

/* Hand a staged record to the caller using the same header/data/trailer split as EncryptMessage.
 * The staged byte string is copied across the three contiguous output buffers in order, so the wire
 * output is exactly the record OpenSSL produced even when it also carried a control record. The
 * caller retries the same message after SEC_E_BUFFER_TOO_SMALL, so the plaintext it passes again is
 * not re-encrypted here. */
static LONG deliver_pending(schannel_ctx *c, SecBuffer *h, SecBuffer *d, SecBuffer *t, SecBufferDesc *m)
{
    int trail = c->pending_len - 5 - c->pending_data_len;
    if (trail < 0)
        return SEC_E_INTERNAL_ERROR;
    if (!h->pvBuffer || h->cbBuffer < 5 || !d->pvBuffer ||
        (DWORD)c->pending_data_len > d->cbBuffer || !t->pvBuffer || (DWORD)trail > t->cbBuffer)
        return SEC_E_BUFFER_TOO_SMALL;
    memcpy(h->pvBuffer, c->pending, 5);
    memmove(d->pvBuffer, c->pending + 5, (size_t)c->pending_data_len);
    memcpy(t->pvBuffer, c->pending + 5 + c->pending_data_len, (size_t)trail);
    h->BufferType = SECBUFFER_STREAM_HEADER;
    h->cbBuffer = 5;
    d->BufferType = SECBUFFER_DATA;
    d->cbBuffer = (DWORD)c->pending_data_len;
    t->BufferType = SECBUFFER_STREAM_TRAILER;
    t->cbBuffer = (DWORD)trail;
    if (m->cBuffers > 3) {
        m->pBuffers[3].BufferType = SECBUFFER_EMPTY;
        m->pBuffers[3].cbBuffer = 0;
        m->pBuffers[3].pvBuffer = NULL;
    }
    free(c->pending);
    c->pending = NULL;
    c->pending_len = c->pending_data_len = 0;
    return SEC_E_OK;
}

API(secur32, LONG, EncryptMessage, (void *ctx, DWORD qop, void *message, DWORD seq))
{
    (void)qop;
    (void)seq;
    schannel_ctx *c = ctx_from(ctx);
    SecBufferDesc *m = message;
    if (!c || !m || m->cBuffers < 3)
        return SEC_E_INVALID_HANDLE;
    SecBuffer *h = &m->pBuffers[0], *d = &m->pBuffers[1], *t = &m->pBuffers[2];
    int len = (int)d->cbBuffer;
    TRACE("schannel: EncryptMessage len=%d", len);
    if (len < 0 || len > TLS_MAX_PLAIN)
        return SEC_E_BUFFER_TOO_SMALL;
    pthread_mutex_lock(&c->lock);
    /* A record a previous call committed but could not fit is delivered first, without a new
     * SSL_write: the caller retried the same message, so this is the record it is waiting for. */
    if (c->pending_len > 0) {
        LONG rc = deliver_pending(c, h, d, t, m);
        pthread_mutex_unlock(&c->lock);
        return rc;
    }
    /* Validate before SSL_write: a record written and then rejected would advance the TLS sequence
     * number with the peer never seeing it. The caller must supply the STREAM_SIZES buffer set. */
    if (!h->pvBuffer || h->cbBuffer < 5 || !d->pvBuffer || !t->pvBuffer || t->cbBuffer < TLS_MAX_TRAILER) {
        pthread_mutex_unlock(&c->lock);
        return SEC_E_BUFFER_TOO_SMALL;
    }
    /* Allocate the staging buffer before SSL_write, sized for the largest record this call can emit,
     * so a failure cannot leave a committed record behind. */
    unsigned char *stage = malloc(TLS_STAGE_MAX);
    if (!stage) {
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INTERNAL_ERROR;
    }
    g_ossl.ERR_clear_error();
    int w = g_ossl.SSL_write(c->ssl, d->pvBuffer, len);
    if (w != len) {
        free(stage);
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INTERNAL_ERROR;
    }
    int n = (int)g_ossl.BIO_ctrl(c->wbio, BIO_CTRL_PENDING, 0, NULL);
    if (n < 5 + len || n > TLS_STAGE_MAX) {
        free(stage);
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INTERNAL_ERROR;
    }
    int got = g_ossl.BIO_read(c->wbio, stage, n);
    if (got != n) {
        free(stage);
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INTERNAL_ERROR;
    }
    int trail = n - 5 - len;
    if ((DWORD)trail > t->cbBuffer) {
        /* The record is committed; keep it for the retry rather than dropping it, which would
         * desynchronise the TLS sequence numbers. */
        free(c->pending);
        c->pending = stage;
        c->pending_len = n;
        c->pending_data_len = len;
        pthread_mutex_unlock(&c->lock);
        return SEC_E_BUFFER_TOO_SMALL;
    }
    /* Schannel gives the caller the three segments where it put them: the record header, then the
     * ciphertext over the plaintext, then the trailer. The DATA buffer keeps the plaintext length
     * (curl returns it as the number of unencrypted bytes sent); AEAD keeps the ciphertext the same
     * length as the plaintext, so header + plaintext + trailer == the record. */
    memcpy(h->pvBuffer, stage, 5);
    memmove(d->pvBuffer, stage + 5, (size_t)len);
    memcpy(t->pvBuffer, stage + 5 + len, (size_t)trail);
    free(stage);
    h->BufferType = SECBUFFER_STREAM_HEADER;
    h->cbBuffer = 5;
    d->BufferType = SECBUFFER_DATA;
    d->cbBuffer = (DWORD)len;
    t->BufferType = SECBUFFER_STREAM_TRAILER;
    t->cbBuffer = (DWORD)trail;
    TRACE("schannel: EncryptMessage out h=%u d=%u t=%u", h->cbBuffer, d->cbBuffer, t->cbBuffer);
    if (m->cBuffers > 3) {
        m->pBuffers[3].BufferType = SECBUFFER_EMPTY;
        m->pBuffers[3].cbBuffer = 0;
        m->pBuffers[3].pvBuffer = NULL;
    }
    pthread_mutex_unlock(&c->lock);
    return SEC_E_OK;
}

API(secur32, LONG, DecryptMessage, (void *ctx, void *message, DWORD seq, DWORD *qop))
{
    (void)seq;
    schannel_ctx *c = ctx_from(ctx);
    SecBufferDesc *m = message;
    /* Schannel's contract: DATA in, then DATA out, an EMPTY and an EXTRA slot. Requiring four avoids
     * writing the EXTRA buffer past the caller's array. */
    if (!c)
        return SEC_E_INVALID_HANDLE;
    if (!m || m->cBuffers < 4)
        return SEC_E_INVALID_PARAMETER;
    if (qop)
        *qop = 0;
    SecBuffer *in = &m->pBuffers[0];
    DWORD in_len = in->cbBuffer;
    TRACE("schannel: DecryptMessage in=%u fed=%d", in_len, c->fed);
    pthread_mutex_lock(&c->lock);
    if (c->fed > (int)in_len)
        c->fed = 0;
    int new_len = (int)in_len - c->fed;
    unsigned char *base = (unsigned char *)in->pvBuffer + c->fed;
    int prefix = records_prefix(base, new_len);
    if (prefix == 0) {
        /* The first record is not complete yet: ask for more without consuming anything. */
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INCOMPLETE_MESSAGE;
    }
    /* Feed OpenSSL only the complete prefix. A partial trailing record stays in the caller's buffer
     * and is reported back as SECBUFFER_EXTRA, so the complete records before it still decrypt. A
     * negative prefix means these are not TLS records: hand them all to OpenSSL to report the decode
     * error, as before. */
    int usable = prefix < 0 ? new_len : prefix;
    BIO *rbio = g_ossl.BIO_new_mem_buf(base, usable);
    if (!rbio) {
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INTERNAL_ERROR;
    }
    bio_soft_eof(rbio);
    g_ossl.SSL_set0_rbio(c->ssl, rbio);
    c->rbio = rbio;
    /* Schannel decrypts in place: the plaintext goes into the caller's input buffer, so a caller
     * that keeps the returned DATA pointer keeps its own copy rather than a shared scratch buffer.
     * new_len is the room from base to the end of the input buffer, so OpenSSL cannot overrun it. */
    g_ossl.ERR_clear_error();
    int n = g_ossl.SSL_read(c->ssl, base, new_len);
    int pending = (int)g_ossl.BIO_ctrl(rbio, BIO_CTRL_PENDING, 0, NULL);
    int consumed = c->fed + (usable - pending);

    if (n > 0) {
        m->pBuffers[1].BufferType = SECBUFFER_DATA;
        m->pBuffers[1].pvBuffer = base;
        m->pBuffers[1].cbBuffer = (DWORD)n;
        int extra = (int)in_len - consumed;
        if (extra > 0) {
            m->pBuffers[3].BufferType = SECBUFFER_EXTRA;
            m->pBuffers[3].cbBuffer = (DWORD)extra;
            m->pBuffers[3].pvBuffer = NULL;
        } else {
            m->pBuffers[3].BufferType = SECBUFFER_EMPTY;
            m->pBuffers[3].cbBuffer = 0;
            m->pBuffers[3].pvBuffer = NULL;
        }
        m->pBuffers[2].BufferType = SECBUFFER_EMPTY;
        m->pBuffers[2].cbBuffer = 0;
        m->pBuffers[2].pvBuffer = NULL;
        c->fed = 0;
        pthread_mutex_unlock(&c->lock);
        return SEC_E_OK;
    }
    int e = g_ossl.SSL_get_error(c->ssl, n);
    /* A memory BIO hands OpenSSL EOF at the end of a short record; when it did consume bytes that
     * is "read more", not a fatal TLS error. Keep the count so the caller's next call feeds only
     * the new bytes. */
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE ||
        (e == SSL_ERROR_SYSCALL && consumed > 0)) {
        c->fed = consumed;
        pthread_mutex_unlock(&c->lock);
        return SEC_E_INCOMPLETE_MESSAGE;
    }
    c->fed = 0;
    pthread_mutex_unlock(&c->lock);
    if (e == SSL_ERROR_ZERO_RETURN)
        return SEC_I_CONTEXT_EXPIRED;
    return SEC_E_MESSAGE_ALTERED;
}

API(secur32, LONG, FreeContextBuffer, (void *p))
{
    free(p);
    return SEC_E_OK;
}

typedef struct {
    DWORD fCapabilities;
    WORD wVersion, wRPCID;
    DWORD cbMaxToken;
    char *Name, *Comment;
} SecPkgInfoA;
typedef struct {
    DWORD fCapabilities;
    WORD wVersion, wRPCID;
    DWORD cbMaxToken;
    WCHAR *Name, *Comment;
} SecPkgInfoW;

static LONG make_pkg_info(void **out, int wide)
{
    if (!out)
        return SEC_E_INVALID_HANDLE;
    if (!wide) {
        size_t n = sizeof(SecPkgInfoA) + 2 * SECPKG_NAME_BYTES;
        SecPkgInfoA *p = calloc(1, n);
        if (!p)
            return SEC_E_INTERNAL_ERROR;
        p->fCapabilities = 1;
        p->wVersion = 1;
        p->cbMaxToken = SECPKG_MAX_TOKEN;
        p->Name = (char *)(p + 1);
        strcpy(p->Name, g_pkg_name);
        p->Comment = p->Name + SECPKG_NAME_BYTES;
        strcpy(p->Comment, g_pkg_name);
        *out = p;
    } else {
        size_t n = sizeof(SecPkgInfoW) + 2 * SECPKG_NAME_BYTES * sizeof(WCHAR);
        SecPkgInfoW *p = calloc(1, n);
        if (!p)
            return SEC_E_INTERNAL_ERROR;
        p->fCapabilities = 1;
        p->wVersion = 1;
        p->cbMaxToken = SECPKG_MAX_TOKEN;
        p->Name = (WCHAR *)(p + 1);
        for (int i = 0; g_pkg_name[i]; i++)
            p->Name[i] = (WCHAR)(unsigned char)g_pkg_name[i];
        p->Comment = p->Name + 16;
        for (int i = 0; g_pkg_name[i]; i++)
            p->Comment[i] = (WCHAR)(unsigned char)g_pkg_name[i];
        *out = p;
    }
    return SEC_E_OK;
}

API(secur32, LONG, QuerySecurityPackageInfoA, (const char *package, void **info))
{
    if (!is_schannel_package(package))
        return SEC_E_SECPKG_NOT_FOUND;
    if (!load_ossl())
        return SEC_E_SECPKG_NOT_FOUND;
    return make_pkg_info(info, 0);
}

API(secur32, LONG, QuerySecurityPackageInfoW, (const WCHAR *package, void **info))
{
    char *p = package ? aw_w2u(package, -1) : NULL;
    if (!p || !is_schannel_package(p) || !load_ossl()) {
        free(p);
        return SEC_E_SECPKG_NOT_FOUND;
    }
    free(p);
    return make_pkg_info(info, 1);
}

API(secur32, LONG, EnumerateSecurityPackagesA, (DWORD *count, void **packages))
{
    if (!load_ossl())
        return SEC_E_SECPKG_NOT_FOUND;
    LONG rc = make_pkg_info(packages, 0);
    if (rc == SEC_E_OK && count)
        *count = 1;
    return rc;
}

API(secur32, LONG, EnumerateSecurityPackagesW, (DWORD *count, void **packages))
{
    if (!load_ossl())
        return SEC_E_SECPKG_NOT_FOUND;
    LONG rc = make_pkg_info(packages, 1);
    if (rc == SEC_E_OK && count)
        *count = 1;
    return rc;
}

API(secur32, LONG, QueryCredentialsAttributesA, (void *cred, DWORD attr, void *out))
{
    (void)cred;
    (void)attr;
    (void)out;
    return SEC_E_UNSUPPORTED_FUNCTION;
}
API(secur32, LONG, QueryCredentialsAttributesW, (void *cred, DWORD attr, void *out))
{
    return __aw_secur32_QueryCredentialsAttributesA(cred, attr, out);
}
API(secur32, LONG, ImpersonateSecurityContext, (void *ctx))
{
    (void)ctx;
    return SEC_E_UNSUPPORTED_FUNCTION;
}
API(secur32, LONG, RevertSecurityContext, (void *ctx))
{
    (void)ctx;
    return SEC_E_UNSUPPORTED_FUNCTION;
}
API(secur32, LONG, MakeSignature, (void *ctx, DWORD qop, void *msg, DWORD seq))
{
    (void)ctx;
    (void)qop;
    (void)msg;
    (void)seq;
    return SEC_E_UNSUPPORTED_FUNCTION;
}
API(secur32, LONG, VerifySignature, (void *ctx, void *msg, DWORD seq, DWORD *qop))
{
    (void)ctx;
    (void)msg;
    (void)seq;
    (void)qop;
    return SEC_E_UNSUPPORTED_FUNCTION;
}
API(secur32, LONG, AcceptSecurityContext, (void *a, void *b, void *c, DWORD d, DWORD e, void *f, void *g,
                                           void *h, DWORD *i, long long *j))
{
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    (void)e;
    (void)f;
    (void)g;
    (void)h;
    (void)i;
    (void)j;
    return SEC_E_UNSUPPORTED_FUNCTION;
}

/* ---- the function table libcurl's Schannel backend asks for ---------- */
typedef struct {
    DWORD dwVersion;
    void *EnumerateSecurityPackages;
    void *QueryCredentialsAttributes;
    void *AcquireCredentialsHandle;
    void *FreeCredentialHandle;
    void *Reserved2;
    void *InitializeSecurityContext;
    void *AcceptSecurityContext;
    void *CompleteAuthToken;
    void *DeleteSecurityContext;
    void *ApplyControlToken;
    void *QueryContextAttributes;
    void *ImpersonateSecurityContext;
    void *RevertSecurityContext;
    void *MakeSignature;
    void *VerifySignature;
    void *FreeContextBuffer;
    void *QuerySecurityPackageInfo;
    void *Reserved3;
    void *Reserved4;
    void *ExportSecurityContext;
    void *ImportSecurityContext;
    void *AddCredentials;
    void *Reserved8;
    void *QuerySecurityContextToken;
    void *EncryptMessage;
    void *DecryptMessage;
    void *SetContextAttributes;
    void *SetCredentialsAttributes;
    void *ChangeAccountPassword;
    void *QueryContextAttributesEx;
    void *QueryCredentialsAttributesEx;
} SecurityFunctionTable;

static const SecurityFunctionTable g_table_a = {
    1,
    (void *)__aw_secur32_EnumerateSecurityPackagesA,
    (void *)__aw_secur32_QueryCredentialsAttributesA,
    (void *)__aw_secur32_AcquireCredentialsHandleA,
    (void *)__aw_secur32_FreeCredentialsHandle,
    NULL,
    (void *)__aw_secur32_InitializeSecurityContextA,
    (void *)__aw_secur32_AcceptSecurityContext,
    (void *)__aw_secur32_CompleteAuthToken,
    (void *)__aw_secur32_DeleteSecurityContext,
    (void *)__aw_secur32_ApplyControlToken,
    (void *)__aw_secur32_QueryContextAttributesA,
    (void *)__aw_secur32_ImpersonateSecurityContext,
    (void *)__aw_secur32_RevertSecurityContext,
    (void *)__aw_secur32_MakeSignature,
    (void *)__aw_secur32_VerifySignature,
    (void *)__aw_secur32_FreeContextBuffer,
    (void *)__aw_secur32_QuerySecurityPackageInfoA,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    (void *)__aw_secur32_EncryptMessage,
    (void *)__aw_secur32_DecryptMessage,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

static const SecurityFunctionTable g_table_w = {
    1,
    (void *)__aw_secur32_EnumerateSecurityPackagesW,
    (void *)__aw_secur32_QueryCredentialsAttributesW,
    (void *)__aw_secur32_AcquireCredentialsHandleW,
    (void *)__aw_secur32_FreeCredentialsHandle,
    NULL,
    (void *)__aw_secur32_InitializeSecurityContextW,
    (void *)__aw_secur32_AcceptSecurityContext,
    (void *)__aw_secur32_CompleteAuthToken,
    (void *)__aw_secur32_DeleteSecurityContext,
    (void *)__aw_secur32_ApplyControlToken,
    (void *)__aw_secur32_QueryContextAttributesW,
    (void *)__aw_secur32_ImpersonateSecurityContext,
    (void *)__aw_secur32_RevertSecurityContext,
    (void *)__aw_secur32_MakeSignature,
    (void *)__aw_secur32_VerifySignature,
    (void *)__aw_secur32_FreeContextBuffer,
    (void *)__aw_secur32_QuerySecurityPackageInfoW,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    (void *)__aw_secur32_EncryptMessage,
    (void *)__aw_secur32_DecryptMessage,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

API(secur32, void *, InitSecurityInterfaceA, (void))
{
    if (!load_ossl())
        return NULL;
    return (void *)&g_table_a;
}

API(secur32, void *, InitSecurityInterfaceW, (void))
{
    if (!load_ossl())
        return NULL;
    return (void *)&g_table_w;
}

/* The APC-Ex helper in quserex.dll exports these; without the kernel driver QueueUserAPCEx_Init
 * returns FALSE (pthreads-win32 then uses its ordinary cancellation path), and QUSEREX.DLL loads
 * successfully as it does on a Windows machine that has the DLL but not the driver. */
API(quserex, BOOL, QueueUserAPCEx, (void *fn, HANDLE thread, DWORD flags))
{
    (void)fn;
    (void)thread;
    (void)flags;
    return (aw_set_last_error(50 /* ERROR_NOT_SUPPORTED */), FALSE);
}

API(quserex, BOOL, QueueUserAPCEx_Init, (void))
{
    return (aw_set_last_error(50), FALSE);
}

API(quserex, BOOL, QueueUserAPCEx_Fini, (void)) { return TRUE; }