/* anywin runtime - NIST prime curves P-256, P-384 and P-521 (FIPS 186-4): key generation, public key
 * validation, ECDH (SP 800-56A, the shared secret is the x coordinate) and ECDSA signing and
 * verification. Used by bcrypt (CNG).
 *
 * One generic implementation: a Montgomery prime field over 64-bit limbs serves both the field
 * prime p and the group order n of every curve. Points are Jacobian (a = -3 formulas). Secret
 * scalars go through a Montgomery ladder over a fixed number of bits with masked swaps and masked
 * special cases, so the sequence of operations does not depend on the key. Constants were taken
 * from `openssl ecparam -param_enc explicit`. */
#include "crypt_prim.h"
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/random.h>

/* p256 */
static const uint8_t p256_p[32] = {0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
static const uint8_t p256_b[32] = {0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,0xb3,0xeb,0xbd,0x55,0x76,0x98,0x86,0xbc,0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b};
static const uint8_t p256_gx[32] = {0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96};
static const uint8_t p256_gy[32] = {0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5};
static const uint8_t p256_n[32] = {0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51};
/* p384 */
static const uint8_t p384_p[48] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfe,0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff};
static const uint8_t p384_b[48] = {0xb3,0x31,0x2f,0xa7,0xe2,0x3e,0xe7,0xe4,0x98,0x8e,0x05,0x6b,0xe3,0xf8,0x2d,0x19,0x18,0x1d,0x9c,0x6e,0xfe,0x81,0x41,0x12,0x03,0x14,0x08,0x8f,0x50,0x13,0x87,0x5a,0xc6,0x56,0x39,0x8d,0x8a,0x2e,0xd1,0x9d,0x2a,0x85,0xc8,0xed,0xd3,0xec,0x2a,0xef};
static const uint8_t p384_gx[48] = {0xaa,0x87,0xca,0x22,0xbe,0x8b,0x05,0x37,0x8e,0xb1,0xc7,0x1e,0xf3,0x20,0xad,0x74,0x6e,0x1d,0x3b,0x62,0x8b,0xa7,0x9b,0x98,0x59,0xf7,0x41,0xe0,0x82,0x54,0x2a,0x38,0x55,0x02,0xf2,0x5d,0xbf,0x55,0x29,0x6c,0x3a,0x54,0x5e,0x38,0x72,0x76,0x0a,0xb7};
static const uint8_t p384_gy[48] = {0x36,0x17,0xde,0x4a,0x96,0x26,0x2c,0x6f,0x5d,0x9e,0x98,0xbf,0x92,0x92,0xdc,0x29,0xf8,0xf4,0x1d,0xbd,0x28,0x9a,0x14,0x7c,0xe9,0xda,0x31,0x13,0xb5,0xf0,0xb8,0xc0,0x0a,0x60,0xb1,0xce,0x1d,0x7e,0x81,0x9d,0x7a,0x43,0x1d,0x7c,0x90,0xea,0x0e,0x5f};
static const uint8_t p384_n[48] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xc7,0x63,0x4d,0x81,0xf4,0x37,0x2d,0xdf,0x58,0x1a,0x0d,0xb2,0x48,0xb0,0xa7,0x7a,0xec,0xec,0x19,0x6a,0xcc,0xc5,0x29,0x73};
/* p521 */
static const uint8_t p521_p[66] = {0x01,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
static const uint8_t p521_b[66] = {0x00,0x51,0x95,0x3e,0xb9,0x61,0x8e,0x1c,0x9a,0x1f,0x92,0x9a,0x21,0xa0,0xb6,0x85,0x40,0xee,0xa2,0xda,0x72,0x5b,0x99,0xb3,0x15,0xf3,0xb8,0xb4,0x89,0x91,0x8e,0xf1,0x09,0xe1,0x56,0x19,0x39,0x51,0xec,0x7e,0x93,0x7b,0x16,0x52,0xc0,0xbd,0x3b,0xb1,0xbf,0x07,0x35,0x73,0xdf,0x88,0x3d,0x2c,0x34,0xf1,0xef,0x45,0x1f,0xd4,0x6b,0x50,0x3f,0x00};
static const uint8_t p521_gx[66] = {0x00,0xc6,0x85,0x8e,0x06,0xb7,0x04,0x04,0xe9,0xcd,0x9e,0x3e,0xcb,0x66,0x23,0x95,0xb4,0x42,0x9c,0x64,0x81,0x39,0x05,0x3f,0xb5,0x21,0xf8,0x28,0xaf,0x60,0x6b,0x4d,0x3d,0xba,0xa1,0x4b,0x5e,0x77,0xef,0xe7,0x59,0x28,0xfe,0x1d,0xc1,0x27,0xa2,0xff,0xa8,0xde,0x33,0x48,0xb3,0xc1,0x85,0x6a,0x42,0x9b,0xf9,0x7e,0x7e,0x31,0xc2,0xe5,0xbd,0x66};
static const uint8_t p521_gy[66] = {0x01,0x18,0x39,0x29,0x6a,0x78,0x9a,0x3b,0xc0,0x04,0x5c,0x8a,0x5f,0xb4,0x2c,0x7d,0x1b,0xd9,0x98,0xf5,0x44,0x49,0x57,0x9b,0x44,0x68,0x17,0xaf,0xbd,0x17,0x27,0x3e,0x66,0x2c,0x97,0xee,0x72,0x99,0x5e,0xf4,0x26,0x40,0xc5,0x50,0xb9,0x01,0x3f,0xad,0x07,0x61,0x35,0x3c,0x70,0x86,0xa2,0x72,0xc2,0x40,0x88,0xbe,0x94,0x76,0x9f,0xd1,0x66,0x50};
static const uint8_t p521_n[66] = {0x01,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfa,0x51,0x86,0x87,0x83,0xbf,0x2f,0x96,0x6b,0x7f,0xcc,0x01,0x48,0xf7,0x09,0xa5,0xd0,0x3b,0xb5,0xc9,0xb8,0x89,0x9c,0x47,0xae,0xbb,0x6f,0xb7,0x1e,0x91,0x38,0x64,0x09};

#ifdef __SIZEOF_INT128__
#define LB 64 /* bits per limb */
#define ML 9  /* limbs of the largest field, P-521 */
typedef uint64_t limb;
typedef unsigned __int128 dlimb;
#else         /* x86: 32-bit limbs */
#define LB 32
#define ML 17
typedef uint32_t limb;
typedef uint64_t dlimb;
#endif

typedef struct {
    int n;      /* limbs */
    limb m[ML]; /* odd modulus */
    limb inv;   /* -m^-1 mod 2^64 */
    limb r2[ML];  /* R^2 mod m, R = 2^(64n) */
    limb one[ML]; /* R mod m: 1 in Montgomery form */
} mont;

struct aw_curve {
    int bytes, bits; /* coordinate / scalar bytes, bits of n */
    mont p, n;
    limb b[ML], gx[ML], gy[ML]; /* Montgomery form mod p */
};

/* ---- multi-precision integers (little-endian limbs) -------------------------------------- */
static void bn_from_be(limb *r, int nl, const uint8_t *b, int len)
{
    memset(r, 0, sizeof(limb) * (size_t)nl);
    for (int i = 0; i < len; i++) {
        int bit = 8 * (len - 1 - i);
        if (bit / LB < nl)
            r[bit / LB] |= (limb)b[i] << (bit % LB);
    }
}

static void bn_to_be(uint8_t *b, int len, const limb *a, int nl)
{
    for (int i = 0; i < len; i++) {
        int bit = 8 * (len - 1 - i);
        b[i] = bit / LB < nl ? (uint8_t)(a[bit / LB] >> (bit % LB)) : 0;
    }
}

static limb bn_add(limb *r, const limb *a, const limb *b, int n)
{
    dlimb c = 0;
    for (int i = 0; i < n; i++) {
        c += (dlimb)a[i] + b[i];
        r[i] = (limb)c;
        c >>= LB;
    }
    return (limb)c;
}

static limb bn_sub(limb *r, const limb *a, const limb *b, int n)
{
    limb bw = 0;
    for (int i = 0; i < n; i++) {
        dlimb d = (dlimb)a[i] - b[i] - bw;
        r[i] = (limb)d;
        bw = (limb)(d >> LB) & 1;
    }
    return bw;
}

static int bn_is_zero(const limb *a, int n)
{
    limb x = 0;
    for (int i = 0; i < n; i++)
        x |= a[i];
    return x == 0;
}

static int bn_lt(const limb *a, const limb *b, int n) /* a < b */
{
    limb t[ML];
    return (int)bn_sub(t, a, b, n);
}

static void bn_select(limb *r, const limb *a, const limb *b, limb mask, int n) /* mask ? a : b */
{
    for (int i = 0; i < n; i++)
        r[i] = (a[i] & mask) | (b[i] & ~mask);
}

/* ---- Montgomery arithmetic mod m (operands < m) ------------------------------------------- */
static void m_add(const mont *M, limb *r, const limb *a, const limb *b)
{
    limb t[ML], u[ML];
    limb c = bn_add(t, a, b, M->n);
    limb bw = bn_sub(u, t, M->m, M->n);
    bn_select(r, u, t, 0 - ((c | (bw ^ 1)) & 1), M->n);
}

static void m_sub(const mont *M, limb *r, const limb *a, const limb *b)
{
    limb t[ML], u[ML];
    limb bw = bn_sub(t, a, b, M->n);
    bn_add(u, t, M->m, M->n);
    bn_select(r, u, t, 0 - bw, M->n);
}

static void m_mul(const mont *M, limb *r, const limb *a, const limb *b)
{
    int n = M->n;
    limb t[ML + 2] = {0}, u[ML];
    for (int i = 0; i < n; i++) {
        dlimb c = 0;
        for (int j = 0; j < n; j++) {
            c += (dlimb)a[j] * b[i] + t[j];
            t[j] = (limb)c;
            c >>= LB;
        }
        c += t[n];
        t[n] = (limb)c;
        t[n + 1] = (limb)(c >> LB);
        limb q = t[0] * M->inv;
        c = ((dlimb)q * M->m[0] + t[0]) >> LB;
        for (int j = 1; j < n; j++) {
            c += (dlimb)q * M->m[j] + t[j];
            t[j - 1] = (limb)c;
            c >>= LB;
        }
        c += t[n];
        t[n - 1] = (limb)c;
        t[n] = t[n + 1] + (limb)(c >> LB);
    }
    limb bw = bn_sub(u, t, M->m, n);
    bn_select(r, u, t, 0 - ((t[n] | (bw ^ 1)) & 1), n);
}

static void m_sqr(const mont *M, limb *r, const limb *a) { m_mul(M, r, a, a); }

static void m_to(const mont *M, limb *r, const limb *a) { m_mul(M, r, a, M->r2); }

static void m_from(const mont *M, limb *r, const limb *a)
{
    limb one[ML] = {1};
    m_mul(M, r, a, one);
}

/* a^(m-2): the inverse, m prime. The exponent is public. */
static void m_inv(const mont *M, limb *r, const limb *a)
{
    limb e[ML], two[ML] = {2}, x[ML];
    bn_sub(e, M->m, two, M->n);
    memcpy(x, M->one, sizeof x);
    for (int i = LB * M->n - 1; i >= 0; i--) {
        m_sqr(M, x, x);
        if (e[i / LB] >> (i % LB) & 1)
            m_mul(M, x, x, a);
    }
    memcpy(r, x, sizeof x);
}

static void mont_setup(mont *M, const uint8_t *mod, int bytes)
{
    M->n = (bytes + LB / 8 - 1) / (LB / 8);
    bn_from_be(M->m, ML, mod, bytes);
    limb x = 1; /* Newton: x = m0^-1 mod 2^64 */
    for (int i = 0; i < 6; i++)
        x *= 2 - M->m[0] * x;
    M->inv = 0 - x;
    limb r[ML] = {1};
    for (int i = 0; i < 2 * LB * M->n; i++) /* 2^(2*LB*n) mod m by doubling */
        m_add(M, r, r, r);
    memcpy(M->r2, r, sizeof r);
    limb one[ML] = {1};
    m_to(M, M->one, one);
}

/* ---- curves -------------------------------------------------------------------------------- */
static struct aw_curve curves[3];
static pthread_once_t curves_once = PTHREAD_ONCE_INIT;

static void curve_setup(struct aw_curve *c, int bytes, int bits, const uint8_t *p, const uint8_t *b,
                        const uint8_t *gx, const uint8_t *gy, const uint8_t *n)
{
    limb t[ML];
    c->bytes = bytes;
    c->bits = bits;
    mont_setup(&c->p, p, bytes);
    mont_setup(&c->n, n, bytes);
    bn_from_be(t, ML, b, bytes);
    m_to(&c->p, c->b, t);
    bn_from_be(t, ML, gx, bytes);
    m_to(&c->p, c->gx, t);
    bn_from_be(t, ML, gy, bytes);
    m_to(&c->p, c->gy, t);
}

static void curves_init(void)
{
    curve_setup(&curves[AW_P256], 32, 256, p256_p, p256_b, p256_gx, p256_gy, p256_n);
    curve_setup(&curves[AW_P384], 48, 384, p384_p, p384_b, p384_gx, p384_gy, p384_n);
    curve_setup(&curves[AW_P521], 66, 521, p521_p, p521_b, p521_gx, p521_gy, p521_n);
}

const aw_curve *aw_curve_get(int which)
{
    if (which < AW_P256 || which > AW_P521)
        return NULL;
    pthread_once(&curves_once, curves_init);
    return &curves[which];
}

unsigned aw_curve_bytes(const aw_curve *c) { return (unsigned)c->bytes; }

/* ---- points (Jacobian, Montgomery form; Z = 0 is the point at infinity) -------------------- */
typedef struct {
    limb x[ML], y[ML], z[ML];
} pt;

static void pt_dbl(const aw_curve *c, pt *r, const pt *a) /* dbl-2001-b, a = -3; infinity stays */
{
    const mont *P = &c->p;
    limb delta[ML], gamma[ML], beta[ML], alpha[ML], t1[ML], t2[ML];
    m_sqr(P, delta, a->z);
    m_sqr(P, gamma, a->y);
    m_mul(P, beta, a->x, gamma);
    m_sub(P, t1, a->x, delta);
    m_add(P, t2, a->x, delta);
    m_mul(P, alpha, t1, t2);
    m_add(P, t1, alpha, alpha);
    m_add(P, alpha, t1, alpha); /* 3(x-d)(x+d) */
    m_add(P, t1, a->y, a->z);
    m_sqr(P, t1, t1);
    m_sub(P, t1, t1, gamma);
    m_sub(P, r->z, t1, delta);
    m_add(P, t2, beta, beta);
    m_add(P, t2, t2, t2); /* 4 beta */
    m_sqr(P, t1, alpha);
    m_sub(P, t1, t1, t2);
    m_sub(P, r->x, t1, t2); /* alpha^2 - 8 beta */
    m_sub(P, t2, t2, r->x);
    m_mul(P, t2, alpha, t2);
    m_sqr(P, gamma, gamma);
    m_add(P, gamma, gamma, gamma);
    m_add(P, gamma, gamma, gamma);
    m_add(P, gamma, gamma, gamma); /* 8 gamma^2 */
    m_sub(P, r->y, t2, gamma);
}

static void pt_select(const aw_curve *c, pt *r, const pt *a, const pt *b, limb mask)
{
    int n = c->p.n;
    bn_select(r->x, a->x, b->x, mask, n);
    bn_select(r->y, a->y, b->y, mask, n);
    bn_select(r->z, a->z, b->z, mask, n);
}

/* r = a + b for any a, b (infinity, equal or opposite points included), without branching on them */
static void pt_add(const aw_curve *c, pt *r, const pt *a, const pt *b)
{
    const mont *P = &c->p;
    int n = P->n;
    limb z1z1[ML], z2z2[ML], u1[ML], u2[ML], s1[ML], s2[ML], h[ML], rr[ML], hh[ML], hhh[ML], v[ML], t[ML];
    pt sum, dbl;
    m_sqr(P, z1z1, a->z);
    m_sqr(P, z2z2, b->z);
    m_mul(P, u1, a->x, z2z2);
    m_mul(P, u2, b->x, z1z1);
    m_mul(P, s1, a->y, b->z);
    m_mul(P, s1, s1, z2z2);
    m_mul(P, s2, b->y, a->z);
    m_mul(P, s2, s2, z1z1);
    m_sub(P, h, u2, u1);
    m_sub(P, rr, s2, s1);
    m_sqr(P, hh, h);
    m_mul(P, hhh, h, hh);
    m_mul(P, v, u1, hh);
    m_sqr(P, t, rr);
    m_sub(P, t, t, hhh);
    m_sub(P, t, t, v);
    m_sub(P, sum.x, t, v);
    m_sub(P, t, v, sum.x);
    m_mul(P, t, rr, t);
    m_mul(P, s1, s1, hhh);
    m_sub(P, sum.y, t, s1);
    m_mul(P, t, a->z, b->z);
    m_mul(P, sum.z, t, h); /* 0 when h = 0: opposite points give infinity */
    pt_dbl(c, &dbl, a);
    limb ainf = 0 - (limb)bn_is_zero(a->z, n), binf = 0 - (limb)bn_is_zero(b->z, n);
    limb same = 0 - (limb)(bn_is_zero(h, n) & bn_is_zero(rr, n));
    pt_select(c, &sum, &dbl, &sum, same & ~ainf & ~binf);
    pt_select(c, &sum, b, &sum, ainf);
    pt_select(c, r, a, &sum, binf & ~ainf);
}

/* r = k * a, k < 2^(64 * limbs of n); a fixed sequence for every k */
static void pt_mul(const aw_curve *c, pt *r, const limb *k, const pt *a)
{
    pt r0, r1, t;
    memset(&r0, 0, sizeof r0);
    memcpy(r0.x, c->p.one, sizeof r0.x);
    memcpy(r0.y, c->p.one, sizeof r0.y); /* (1, 1, 0): infinity */
    r1 = *a;
    for (int i = LB * c->n.n - 1; i >= 0; i--) {
        limb bit = 0 - ((k[i / LB] >> (i % LB)) & 1);
        t = r0;
        pt_select(c, &r0, &r1, &r0, bit);
        pt_select(c, &r1, &t, &r1, bit);
        pt_add(c, &r1, &r0, &r1);
        pt_dbl(c, &r0, &r0);
        t = r0;
        pt_select(c, &r0, &r1, &r0, bit);
        pt_select(c, &r1, &t, &r1, bit);
    }
    *r = r0;
}

/* affine coordinates, plain integers; 0 for infinity */
static int pt_affine(const aw_curve *c, const pt *a, limb *x, limb *y)
{
    const mont *P = &c->p;
    if (bn_is_zero(a->z, P->n))
        return 0;
    limb zi[ML], zi2[ML], t[ML];
    m_inv(P, zi, a->z);
    m_sqr(P, zi2, zi);
    m_mul(P, t, a->x, zi2);
    m_from(P, x, t);
    if (y) {
        m_mul(P, zi2, zi2, zi);
        m_mul(P, t, a->y, zi2);
        m_from(P, y, t);
    }
    return 1;
}

static void pt_base(const aw_curve *c, pt *g)
{
    memcpy(g->x, c->gx, sizeof g->x);
    memcpy(g->y, c->gy, sizeof g->y);
    memcpy(g->z, c->p.one, sizeof g->z);
}

/* load an affine point given as bytes and check it is on the curve */
static int pt_load(const aw_curve *c, pt *r, const uint8_t *x, const uint8_t *y)
{
    const mont *P = &c->p;
    limb ax[ML], ay[ML], lhs[ML], rhs[ML], t[ML];
    bn_from_be(ax, ML, x, c->bytes);
    bn_from_be(ay, ML, y, c->bytes);
    for (int i = P->n; i < ML; i++)
        if (ax[i] | ay[i])
            return 0;
    if (!bn_lt(ax, P->m, P->n) || !bn_lt(ay, P->m, P->n))
        return 0;
    m_to(P, r->x, ax);
    m_to(P, r->y, ay);
    memcpy(r->z, P->one, sizeof r->z);
    m_sqr(P, lhs, r->y); /* y^2 = x^3 - 3x + b */
    m_sqr(P, t, r->x);
    m_mul(P, rhs, t, r->x);
    m_sub(P, rhs, rhs, r->x);
    m_sub(P, rhs, rhs, r->x);
    m_sub(P, rhs, rhs, r->x);
    m_add(P, rhs, rhs, c->b);
    return memcmp(lhs, rhs, sizeof(limb) * (size_t)P->n) == 0;
}

/* a scalar given as bytes, in [1, n-1] */
static int scalar_load(const aw_curve *c, limb *k, const uint8_t *b)
{
    bn_from_be(k, ML, b, c->bytes);
    for (int i = c->n.n; i < ML; i++)
        if (k[i])
            return 0;
    return !bn_is_zero(k, c->n.n) && bn_lt(k, c->n.m, c->n.n);
}

static int random_scalar(const aw_curve *c, limb *k)
{
    uint8_t b[AW_ECC_MAX_BYTES];
    for (int tries = 0; tries < 64; tries++) {
        for (int off = 0; off < c->bytes;) {
            ssize_t r = getrandom(b + off, (size_t)(c->bytes - off), 0);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                return 0;
            off += (int)r;
        }
        if (c->bits % 8)
            b[0] &= (uint8_t)((1u << (c->bits % 8)) - 1);
        if (scalar_load(c, k, b)) {
            memset(b, 0, sizeof b);
            return 1;
        }
    }
    return 0;
}

/* ---- public operations --------------------------------------------------------------------- */
int aw_ecc_public(const aw_curve *c, const uint8_t *d, uint8_t *x, uint8_t *y)
{
    limb k[ML], ax[ML], ay[ML];
    pt g, q;
    if (!scalar_load(c, k, d))
        return 0;
    pt_base(c, &g);
    pt_mul(c, &q, k, &g);
    if (!pt_affine(c, &q, ax, ay))
        return 0;
    bn_to_be(x, c->bytes, ax, c->p.n);
    bn_to_be(y, c->bytes, ay, c->p.n);
    return 1;
}

int aw_ecc_keygen(const aw_curve *c, uint8_t *d, uint8_t *x, uint8_t *y)
{
    limb k[ML];
    if (!random_scalar(c, k))
        return 0;
    bn_to_be(d, c->bytes, k, c->n.n);
    return aw_ecc_public(c, d, x, y);
}

int aw_ecc_point_valid(const aw_curve *c, const uint8_t *x, const uint8_t *y)
{
    pt q;
    return pt_load(c, &q, x, y); /* the cofactor is 1: every curve point is in the group */
}

int aw_ecc_ecdh(const aw_curve *c, const uint8_t *d, const uint8_t *px, const uint8_t *py, uint8_t *z)
{
    limb k[ML], ax[ML];
    pt q, s;
    if (!scalar_load(c, k, d) || !pt_load(c, &q, px, py))
        return 0;
    pt_mul(c, &s, k, &q);
    if (!pt_affine(c, &s, ax, NULL))
        return 0;
    bn_to_be(z, c->bytes, ax, c->p.n);
    return 1;
}

/* the hash as an integer mod n: its leftmost bits(n) bits */
static void hash_to_scalar(const aw_curve *c, limb *e, const uint8_t *hash, size_t hashlen)
{
    int len = hashlen < (size_t)c->bytes ? (int)hashlen : c->bytes;
    bn_from_be(e, ML, hash, len);
    int extra = 8 * len - c->bits;
    if (extra > 0)
        for (int i = 0; i < ML; i++)
            e[i] = e[i] >> extra | (i + 1 < ML ? e[i + 1] << (LB - extra) : 0);
    limb t[ML];
    if (!bn_sub(t, e, c->n.m, c->n.n)) /* e < 2^bits < 2n */
        memcpy(e, t, sizeof t);
}

/* an x coordinate (mod p) reduced mod n: x < p < 2n */
static void x_mod_n(const aw_curve *c, limb *x)
{
    limb t[ML];
    if (!bn_sub(t, x, c->n.m, c->n.n))
        memcpy(x, t, sizeof t);
}

int aw_ecc_sign(const aw_curve *c, const uint8_t *d, const uint8_t *hash, size_t hashlen, uint8_t *r, uint8_t *s)
{
    const mont *N = &c->n;
    limb dk[ML], e[ML], k[ML], x[ML], rm[ML], dm[ML], em[ML], km[ML], t[ML];
    pt g, p;
    if (!scalar_load(c, dk, d))
        return 0;
    hash_to_scalar(c, e, hash, hashlen);
    pt_base(c, &g);
    for (int tries = 0; tries < 64; tries++) {
        if (!random_scalar(c, k))
            return 0;
        pt_mul(c, &p, k, &g);
        memset(x, 0, sizeof x);
        if (!pt_affine(c, &p, x, NULL))
            continue;
        x_mod_n(c, x);
        if (bn_is_zero(x, N->n))
            continue;
        m_to(N, rm, x);
        m_to(N, dm, dk);
        m_to(N, em, e);
        m_to(N, km, k);
        m_mul(N, t, rm, dm);
        m_add(N, t, t, em);
        m_inv(N, km, km);
        m_mul(N, t, t, km);
        m_from(N, t, t);
        if (bn_is_zero(t, N->n))
            continue;
        bn_to_be(r, c->bytes, x, N->n);
        bn_to_be(s, c->bytes, t, N->n);
        memset(k, 0, sizeof k);
        memset(dk, 0, sizeof dk);
        return 1;
    }
    return 0;
}

int aw_ecc_verify(const aw_curve *c, const uint8_t *qx, const uint8_t *qy, const uint8_t *hash, size_t hashlen,
                  const uint8_t *r, const uint8_t *s)
{
    const mont *N = &c->n;
    limb rr[ML], ss[ML], e[ML], w[ML], u1[ML], u2[ML], t[ML], x[ML];
    pt q, g, a, b;
    if (!pt_load(c, &q, qx, qy) || !scalar_load(c, rr, r) || !scalar_load(c, ss, s))
        return 0;
    hash_to_scalar(c, e, hash, hashlen);
    m_to(N, w, ss);
    m_inv(N, w, w);
    m_to(N, t, e);
    m_mul(N, u1, t, w);
    m_from(N, u1, u1);
    m_to(N, t, rr);
    m_mul(N, u2, t, w);
    m_from(N, u2, u2);
    pt_base(c, &g);
    pt_mul(c, &a, u1, &g);
    pt_mul(c, &b, u2, &q);
    pt_add(c, &a, &a, &b);
    memset(x, 0, sizeof x);
    if (!pt_affine(c, &a, x, NULL))
        return 0;
    x_mod_n(c, x);
    return memcmp(x, rr, sizeof(limb) * (size_t)N->n) == 0;
}
