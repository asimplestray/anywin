/* A stand-in for the OpenSSL DLLs a program ships (libssl-3-x64.dll / libcrypto-3-x64.dll), used
 * only by tests/schannel.sh to regression-test the Schannel buffer contract in runtime/secur32.c.
 *
 * This is NOT crypto: the "TLS record" is a 5-byte header, the plaintext, and a 17-byte tag, so the
 * record length and the header/data/trailer split are observable. Both DLLs are built from this one
 * source, so either one answers every lookup the runtime makes.
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __declspec(dllexport)

typedef struct {
    unsigned char *p;
    size_t len, cap, pos;
} bio_t;

typedef struct {
    bio_t *r, *w;
    unsigned char hold[65536];
    size_t hold_len;
    int hs, err;
    int alpn_http11; /* the offer recorded by SSL_set_alpn_protos contained "http/1.1" */
} ssl_t;

typedef struct {
    int unused;
} ctx_t;

/* Observability for tests/schannel_probe.c: how many records SSL_write has committed, and how many
 * recorded ALPN offers carried "http/1.1". */
EXPORT int fake_writes;
/* The mode the runtime last passed to SSL_CTX_set_verify, so the probe can check that a credential
 * which asks for manual validation really leaves OpenSSL's peer verification off, and a counter that
 * advances on every call so a later credential cannot pass on a stale mode. */
EXPORT int fake_ctx_verify;
EXPORT int fake_verify_calls;
/* The last name SSL_set1_host was given (DNS) and the last address X509_VERIFY_PARAM_set1_ip_asc
 * was given (IP literal), so the probe can check which identity check an IP target gets. */
EXPORT char fake_last_host[64];
EXPORT char fake_last_ip[64];
static int fake_alpn_h11_offers;

EXPORT int WINAPI fake_alpn_offered(void)
{
    return fake_alpn_h11_offers;
}

static int bio_reserve(bio_t *b, size_t n)
{
    if (b->len + n <= b->cap)
        return 1;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + n)
        cap *= 2;
    unsigned char *p = realloc(b->p, cap);
    if (!p)
        return 0;
    b->p = p;
    b->cap = cap;
    return 1;
}

static bio_t *bio_new(void)
{
    return calloc(1, sizeof(bio_t));
}

static int bio_append(bio_t *b, const void *src, size_t n)
{
    if (!b || !bio_reserve(b, n))
        return 0;
    memcpy(b->p + b->len, src, n);
    b->len += n;
    return 1;
}

static size_t bio_pending(bio_t *b)
{
    return b ? b->len - b->pos : 0;
}

/* ---- BIO_* (libcrypto in a real OpenSSL) ------------------------------ */
/* the runtime clears the error queue before every SSL_* I/O call; this fake keeps no queue */
EXPORT void WINAPI ERR_clear_error(void) {}

EXPORT bio_t *WINAPI BIO_new(const void *type)
{
    (void)type;
    return bio_new();
}

EXPORT const void *WINAPI BIO_s_mem(void)
{
    static const int marker = 1;
    return &marker;
}

EXPORT bio_t *WINAPI BIO_new_mem_buf(const void *buf, int n)
{
    bio_t *b = bio_new();
    if (!b)
        return NULL;
    if (n < 0)
        n = (int)strlen((const char *)buf);
    if (!bio_append(b, buf, (size_t)n)) {
        free(b);
        return NULL;
    }
    b->pos = 0;
    return b;
}

EXPORT int WINAPI BIO_read(bio_t *b, void *out, int n)
{
    size_t have = bio_pending(b);
    if (!have)
        return -1;
    if ((size_t)n > have)
        n = (int)have;
    memcpy(out, b->p + b->pos, (size_t)n);
    b->pos += (size_t)n;
    return n;
}

EXPORT int WINAPI BIO_write(bio_t *b, const void *in, int n)
{
    return bio_append(b, in, (size_t)n) ? n : -1;
}

EXPORT long WINAPI BIO_ctrl(bio_t *b, int cmd, long num, void *ptr)
{
    (void)num;
    (void)ptr;
    if (cmd == 10 /* BIO_CTRL_PENDING */)
        return (long)bio_pending(b);
    return 0;
}

EXPORT int WINAPI BIO_free(bio_t *b)
{
    if (b) {
        free(b->p);
        free(b);
    }
    return 1;
}

/* ---- SSL_CTX_* / SSL_* (libssl in a real OpenSSL) --------------------- */
EXPORT void *WINAPI TLS_client_method(void)
{
    static const int marker = 1;
    return (void *)&marker;
}

EXPORT ctx_t *WINAPI SSL_CTX_new(void *method)
{
    (void)method;
    return calloc(1, sizeof(ctx_t));
}

EXPORT void WINAPI SSL_CTX_free(ctx_t *c)
{
    free(c);
}

EXPORT int WINAPI SSL_CTX_set_verify(ctx_t *c, int mode, void *cb)
{
    (void)c;
    (void)cb;
    fake_ctx_verify = mode;
    fake_verify_calls++;
    return 1;
}

EXPORT int WINAPI SSL_CTX_load_verify_locations(ctx_t *c, const char *file, const char *dir)
{
    (void)c;
    (void)file;
    (void)dir;
    return 1;
}

EXPORT int WINAPI SSL_CTX_set_default_verify_paths(ctx_t *c)
{
    (void)c;
    return 1;
}

EXPORT int WINAPI SSL_CTX_set_cipher_list(ctx_t *c, const char *list)
{
    (void)c;
    (void)list;
    return 1;
}

EXPORT int WINAPI SSL_CTX_set_ciphersuites(ctx_t *c, const char *list)
{
    (void)c;
    (void)list;
    return 1;
}

EXPORT long fake_min_version, fake_max_version;
#define SSL_CTRL_SET_MIN_PROTO_VERSION 123
#define SSL_CTRL_SET_MAX_PROTO_VERSION 124
EXPORT long WINAPI SSL_CTX_ctrl(ctx_t *c, int cmd, long num, void *ptr)
{
    (void)c;
    (void)ptr;
    if (cmd == SSL_CTRL_SET_MIN_PROTO_VERSION)
        fake_min_version = num;
    else if (cmd == SSL_CTRL_SET_MAX_PROTO_VERSION)
        fake_max_version = num;
    return 1;
}

EXPORT ssl_t *WINAPI SSL_new(ctx_t *c)
{
    (void)c;
    return calloc(1, sizeof(ssl_t));
}

EXPORT void WINAPI SSL_free(ssl_t *s)
{
    if (s) {
        BIO_free(s->r);
        BIO_free(s->w);
        free(s);
    }
}

EXPORT void WINAPI SSL_set_connect_state(ssl_t *s)
{
    (void)s;
}

EXPORT void WINAPI SSL_set0_rbio(ssl_t *s, bio_t *b)
{
    if (s) {
        BIO_free(s->r);
        s->r = b;
    }
}

EXPORT void WINAPI SSL_set0_wbio(ssl_t *s, bio_t *b)
{
    if (s) {
        BIO_free(s->w);
        s->w = b;
    }
}

EXPORT int WINAPI SSL_do_handshake(ssl_t *s)
{
    static const char hello[] = "CLIENT-HELLO";
    if (!s)
        return -1;
    if (s->hs == 0) {
        bio_append(s->w, hello, sizeof hello - 1);
        s->hs = 1;
        s->err = 2; /* SSL_ERROR_WANT_READ */
        return -1;
    }
    if (s->hs == 1) {
        if (bio_pending(s->r) >= 9) {
            s->r->pos += 9; /* record header + "SRVH" */
            s->hs = 2;
            return 1;
        }
        s->err = 2;
        return -1;
    }
    return 1;
}

EXPORT int WINAPI SSL_get_error(ssl_t *s, int ret)
{
    (void)s;
    if (ret > 0)
        return 0;
    return s ? s->err : 1;
}

EXPORT int WINAPI SSL_write(ssl_t *s, const void *buf, int n)
{
    unsigned char hdr[5] = {0x17, 0x03, 0x03, 0, 0};
    unsigned char tag[17] = {0};
    unsigned int rec = (unsigned int)n + sizeof tag;
    if (!s)
        return -1;
    hdr[3] = (unsigned char)(rec >> 8);
    hdr[4] = (unsigned char)rec;
    if (!bio_append(s->w, hdr, sizeof hdr) || !bio_append(s->w, buf, (size_t)n) ||
        !bio_append(s->w, tag, sizeof tag))
        return -1;
    fake_writes++;
    return n;
}

EXPORT int WINAPI SSL_read(ssl_t *s, void *buf, int n)
{
    size_t rec, plain;
    if (!s)
        return -1;
    /* Read only the bytes of the current record out of the BIO, so a record already queued behind
     * it stays readable through BIO_CTRL_PENDING and surfaces as SECBUFFER_EXTRA. First pull just
     * enough for the 5-byte header, then exactly up to the record length. */
    while (s->hold_len < 5) {
        size_t add = bio_pending(s->r);
        if (!add) {
            s->err = 2; /* SSL_ERROR_WANT_READ */
            return -1;
        }
        if (add > 5 - s->hold_len)
            add = 5 - s->hold_len;
        memcpy(s->hold + s->hold_len, s->r->p + s->r->pos, add);
        s->hold_len += add;
        s->r->pos += add;
    }
    rec = 5u + (((size_t)s->hold[3] << 8) | s->hold[4]);
    if (rec < 5 + 17) {
        s->err = 1;
        return -1;
    }
    while (s->hold_len < rec) {
        size_t add = bio_pending(s->r);
        if (!add) {
            s->err = 2; /* SSL_ERROR_WANT_READ */
            return -1;
        }
        if (add > rec - s->hold_len)
            add = rec - s->hold_len;
        if (s->hold_len + add > sizeof s->hold) {
            s->err = 1;
            return -1;
        }
        memcpy(s->hold + s->hold_len, s->r->p + s->r->pos, add);
        s->hold_len += add;
        s->r->pos += add;
    }
    plain = rec - 5 - 17;
    if ((size_t)n < plain)
        plain = (size_t)n;
    memcpy(buf, s->hold + 5, plain);
    memmove(s->hold, s->hold + rec, s->hold_len - rec);
    s->hold_len -= rec;
    return (int)plain;
}

EXPORT int WINAPI SSL_shutdown(ssl_t *s)
{
    (void)s;
    return 0;
}

EXPORT long WINAPI SSL_ctrl(ssl_t *s, int cmd, long num, void *ptr)
{
    (void)s;
    (void)ptr;
    /* The runtime sets the per-connection version range on the SSL object, not the ctx. */
    if (cmd == SSL_CTRL_SET_MIN_PROTO_VERSION)
        fake_min_version = num;
    else if (cmd == SSL_CTRL_SET_MAX_PROTO_VERSION)
        fake_max_version = num;
    return 1;
}

EXPORT void *WINAPI SSL_get0_param(ssl_t *s)
{
    return s; /* the runtime only passes it back to X509_VERIFY_PARAM_set1_ip_asc */
}

EXPORT int WINAPI X509_VERIFY_PARAM_set1_ip_asc(void *param, const char *ip)
{
    (void)param;
    if (ip) {
        strncpy(fake_last_ip, ip, sizeof fake_last_ip - 1);
        fake_last_ip[sizeof fake_last_ip - 1] = 0;
    }
    return 1;
}

EXPORT int WINAPI SSL_set1_host(ssl_t *s, const char *host)
{
    (void)s;
    if (host) {
        strncpy(fake_last_host, host, sizeof fake_last_host - 1);
        fake_last_host[sizeof fake_last_host - 1] = 0;
    }
    return 1;
}

EXPORT long WINAPI SSL_get_verify_result(ssl_t *s)
{
    (void)s;
    return 0; /* X509_V_OK */
}

EXPORT int WINAPI SSL_set_alpn_protos(ssl_t *s, const unsigned char *protos, unsigned int len)
{
    if (!s)
        return 1;
    s->alpn_http11 = 0;
    /* TLS wire format: a 1-byte length followed by that many protocol-name bytes, repeated. */
    for (unsigned int i = 0; i < len;) {
        unsigned int plen = protos[i++];
        if (plen == 0 || plen > len - i)
            break;
        if (plen == 8 && !memcmp(protos + i, "http/1.1", 8))
            s->alpn_http11 = 1;
        i += plen;
    }
    if (s->alpn_http11)
        fake_alpn_h11_offers++;
    return 0;
}

EXPORT void WINAPI SSL_get0_alpn_selected(ssl_t *s, const unsigned char **proto, unsigned int *len)
{
    static const unsigned char h11[] = "http/1.1";
    /* A real server only selects a protocol the client offered; the fake only reports "http/1.1"
     * when the recorded offer contained it. */
    int offered = s && s->alpn_http11;
    if (proto)
        *proto = offered ? h11 : NULL;
    if (len)
        *len = offered ? (unsigned int)(sizeof h11 - 1) : 0;
}

EXPORT int WINAPI SSL_version(const ssl_t *s)
{
    (void)s;
    return 0x0304; /* TLS 1.3, so the record trailer is 17 bytes */
}

EXPORT int WINAPI OPENSSL_init_ssl(unsigned long long opts, const void *settings)
{
    (void)opts;
    (void)settings;
    return 1;
}