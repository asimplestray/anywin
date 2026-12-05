/* UCRT math, floating-point environment and complex functions (namespace msvcrt).
 * Windows x64 ABI at the boundary; the numerics come from libm. MSVC `long double` is `double`, so the
 * `l` variants take and return doubles. Windows `long` is 32 bits (lrint, lround, ...). */
#include "aw.h"
#include <errno.h>
#include <math.h>
#include <complex.h>
#include <fenv.h>
#include <float.h>

/* ---- real functions ------------------------------------------------------ */

#define D1(n) API(msvcrt, double, n, (double x)) { return n(x); }
#define F1(n) API(msvcrt, float, n##f, (float x)) { return n##f(x); }
#define L1(n) API(msvcrt, double, n##l, (double x)) { return n(x); }
#define D2(n) API(msvcrt, double, n, (double x, double y)) { return n(x, y); }
#define F2(n) API(msvcrt, float, n##f, (float x, float y)) { return n##f(x, y); }
#define L2(n) API(msvcrt, double, n##l, (double x, double y)) { return n(x, y); }
/* all three variants, or only the float/long double ones when the double one is already exported */
#define M1(n) D1(n) F1(n) L1(n)
#define M1X(n) F1(n) L1(n)
#define M2(n) D2(n) F2(n) L2(n)
#define M2X(n) F2(n) L2(n)

M1(sqrt) M1(cbrt) M1(ceil) M1(floor) M1(fabs) M1(trunc) M1(round) M1(rint) M1(nearbyint)
M1(exp) M1(exp2) M1(expm1) M1(log) M1(log2) M1(log1p) M1(logb)
M1(sin) M1(cos) M1X(tan) M1X(asin) M1X(acos) M1X(atan) M1X(sinh) M1X(cosh) M1X(tanh)
M1(asinh) M1(acosh) M1(atanh) M1(erf) M1(erfc) M1(tgamma) M1(lgamma)
M1X(log10)
M2(atan2) M2(pow) M2(fmod) M2(copysign) M2(nextafter) M2(fmax) M2(fmin) M2(fdim) M2(remainder)
M2(hypot)
M2(nexttoward)

API(msvcrt, double, fma, (double x, double y, double z)) { return fma(x, y, z); }
API(msvcrt, float, fmaf, (float x, float y, float z)) { return fmaf(x, y, z); }
API(msvcrt, double, fmal, (double x, double y, double z)) { return fma(x, y, z); }

API(msvcrt, float, _hypotf, (float x, float y)) { return hypotf(x, y); }
API(msvcrt, double, ldexp, (double x, int e)) { return ldexp(x, e); }
API(msvcrt, float, ldexpf, (float x, int e)) { return ldexpf(x, e); }
API(msvcrt, double, ldexpl, (double x, int e)) { return ldexp(x, e); }
API(msvcrt, double, scalbn, (double x, int e)) { return scalbn(x, e); }
API(msvcrt, float, scalbnf, (float x, int e)) { return scalbnf(x, e); }
API(msvcrt, double, scalbnl, (double x, int e)) { return scalbn(x, e); }
API(msvcrt, int, ilogb, (double x)) { return ilogb(x); }
API(msvcrt, int, ilogbf, (float x)) { return ilogbf(x); }
API(msvcrt, int, ilogbl, (double x)) { return ilogb(x); }
API(msvcrt, double, modf, (double x, double *ip)) { return modf(x, ip); }
API(msvcrt, float, modff, (float x, float *ip)) { return modff(x, ip); }
API(msvcrt, double, modfl, (double x, double *ip)) { return modf(x, ip); }
API(msvcrt, float, frexpf, (float x, int *e)) { return frexpf(x, e); }
API(msvcrt, double, frexpl, (double x, int *e)) { return frexp(x, e); }
API(msvcrt, double, remquo, (double x, double y, int *q)) { return remquo(x, y, q); }
API(msvcrt, float, remquof, (float x, float y, int *q)) { return remquof(x, y, q); }
API(msvcrt, double, remquol, (double x, double y, int *q)) { return remquo(x, y, q); }

/* long results are 32-bit on Windows; out-of-range values give the x86 "integer indefinite" */
static int32_t to_long(long long v)
{
    return (v > INT32_MAX || v < INT32_MIN) ? INT32_MIN : (int32_t)v;
}
API(msvcrt, int32_t, lrint, (double x)) { return to_long(llrint(x)); }
API(msvcrt, int32_t, lrintf, (float x)) { return to_long(llrintf(x)); }
API(msvcrt, int32_t, lrintl, (double x)) { return to_long(llrint(x)); }
API(msvcrt, long long, llrint, (double x)) { return llrint(x); }
API(msvcrt, long long, llrintf, (float x)) { return llrintf(x); }
API(msvcrt, long long, llrintl, (double x)) { return llrint(x); }
API(msvcrt, int32_t, lround, (double x)) { return to_long(llround(x)); }
API(msvcrt, int32_t, lroundf, (float x)) { return to_long(llroundf(x)); }
API(msvcrt, int32_t, lroundl, (double x)) { return to_long(llround(x)); }
API(msvcrt, long long, llround, (double x)) { return llround(x); }
API(msvcrt, long long, llroundf, (float x)) { return llroundf(x); }
API(msvcrt, long long, llroundl, (double x)) { return llround(x); }

/* legacy underscore names */
API(msvcrt, int, _finite, (double x)) { return isfinite(x) != 0; }
API(msvcrt, int, _isnan, (double x)) { return isnan(x) != 0; }
API(msvcrt, int, _isnanf, (float x)) { return isnan(x) != 0; }
API(msvcrt, double, _copysign, (double x, double y)) { return copysign(x, y); }
API(msvcrt, float, _copysignf, (float x, float y)) { return copysignf(x, y); }
API(msvcrt, double, _chgsign, (double x)) { return -x; }
API(msvcrt, double, _nextafter, (double x, double y)) { return nextafter(x, y); }
API(msvcrt, double, _logb, (double x)) { return logb(x); }
API(msvcrt, double, _scalb, (double x, int32_t e)) { return scalbn(x, e); }
API(msvcrt, int, _fpclass, (double x))
{
    /* _FPCLASS_SNAN 1, QNAN 2, NINF 4, NN 8, ND 0x10, NZ 0x20, PZ 0x40, PD 0x80, PN 0x100, PINF 0x200 */
    int neg = signbit(x) != 0;
    switch (fpclassify(x)) {
    case FP_NAN: {
        uint64_t b;
        memcpy(&b, &x, 8);
        return (b & 0x0008000000000000ull) ? 2 : 1;
    }
    case FP_INFINITE: return neg ? 4 : 0x200;
    case FP_ZERO: return neg ? 0x20 : 0x40;
    case FP_SUBNORMAL: return neg ? 0x10 : 0x80;
    default: return neg ? 8 : 0x100;
    }
}

/* ---- classification ------------------------------------------------------- */

static short fpc(int c)
{
    switch (c) {
    case FP_NAN: return 2;
    case FP_INFINITE: return 1;
    case FP_ZERO: return 0;
    case FP_SUBNORMAL: return -2;
    default: return -1;
    }
}
API(msvcrt, short, _dclass, (double x)) { return fpc(fpclassify(x)); }
API(msvcrt, short, _fdclass, (float x)) { return fpc(fpclassify(x)); }
API(msvcrt, short, _ldclass, (double x)) { return fpc(fpclassify(x)); }
API(msvcrt, short, _dsign, (double x)) { return signbit(x) ? (short)0x8000 : 0; }
API(msvcrt, short, _fdsign, (float x)) { return signbit(x) ? (short)0x8000 : 0; }
API(msvcrt, short, _ldsign, (double x)) { return signbit(x) ? (short)0x8000 : 0; }
/* bit 1 = less, 2 = equal, 4 = greater, 0 = unordered (_FP_LT, _FP_EQ, _FP_GT) */
static int cmp3(double x, double y)
{
    if (isnan(x) || isnan(y))
        return 0;
    return x < y ? 1 : x == y ? 2 : 4;
}
API(msvcrt, int, _dpcomp, (double x, double y)) { return cmp3(x, y); }
API(msvcrt, int, _fdpcomp, (float x, float y)) { return cmp3(x, y); }
API(msvcrt, int, _ldpcomp, (double x, double y)) { return cmp3(x, y); }

/* ---- floating-point environment -------------------------------------------- */

#define MSVC_EM_MASK 0x0008001fu /* _MCW_EM: inexact 1, underflow 2, overflow 4, zerodivide 8, invalid 0x10, denormal 0x80000 */
#define MSVC_RC_MASK 0x300u
#define MSVC_PC_MASK 0x30000u
#define MSVC_DN_MASK 0x03000000u
#define MSVC_IC_MASK 0x40000u
#define MSVC_ALL_MASK (MSVC_EM_MASK | MSVC_RC_MASK | MSVC_PC_MASK | MSVC_DN_MASK | MSVC_IC_MASK)

static unsigned fp_pc = 0x10000; /* x64 has no x87 precision control; remember what the program set */
static unsigned fp_ic;

static inline unsigned mxcsr_get(void)
{
    unsigned v;
    __asm__ volatile("stmxcsr %0" : "=m"(v));
    return v;
}
static inline void mxcsr_set(unsigned v)
{
    __asm__ volatile("ldmxcsr %0" ::"m"(v));
}

static unsigned cw_from_mxcsr(unsigned m)
{
    unsigned cw = 0;
    /* mxcsr masks: IM 7, DM 8, ZM 9, OM 10, UM 11, PM 12 */
    if (m & 0x80) cw |= 0x10;
    if (m & 0x100) cw |= 0x80000;
    if (m & 0x200) cw |= 0x08;
    if (m & 0x400) cw |= 0x04;
    if (m & 0x800) cw |= 0x02;
    if (m & 0x1000) cw |= 0x01;
    cw |= ((m >> 13) & 3) << 8;
    if (m & 0x8000) cw |= 0x01000000;
    return cw | fp_pc | fp_ic;
}

static unsigned mxcsr_from_cw(unsigned m, unsigned cw)
{
    m &= ~(0x1f80u | 0x6000u | 0x8000u);
    if (cw & 0x10) m |= 0x80;
    if (cw & 0x80000) m |= 0x100;
    if (cw & 0x08) m |= 0x200;
    if (cw & 0x04) m |= 0x400;
    if (cw & 0x02) m |= 0x800;
    if (cw & 0x01) m |= 0x1000;
    m |= ((cw >> 8) & 3) << 13;
    if (cw & 0x01000000) m |= 0x8000;
    return m;
}

static unsigned control87(unsigned val, unsigned mask)
{
    unsigned cur = cw_from_mxcsr(mxcsr_get());
    mask &= MSVC_ALL_MASK;
    if (mask) {
        unsigned nw = (cur & ~mask) | (val & mask);
        if (mask & MSVC_PC_MASK)
            fp_pc = nw & MSVC_PC_MASK;
        if (mask & MSVC_IC_MASK)
            fp_ic = nw & MSVC_IC_MASK;
        mxcsr_set(mxcsr_from_cw(mxcsr_get(), nw));
        cur = cw_from_mxcsr(mxcsr_get());
    }
    return cur;
}

API(msvcrt, unsigned, _controlfp, (unsigned val, unsigned mask)) { return control87(val, mask); }
API(msvcrt, unsigned, _control87, (unsigned val, unsigned mask)) { return control87(val, mask); }
API(msvcrt, int, _controlfp_s, (unsigned *cur, unsigned val, unsigned mask))
{
    if (val & mask & ~MSVC_ALL_MASK) {
        if (cur)
            *cur = cw_from_mxcsr(mxcsr_get());
        errno = EINVAL;
        return EINVAL;
    }
    unsigned r = control87(val, mask);
    if (cur)
        *cur = r;
    return 0;
}

static unsigned sw_from_mxcsr(unsigned m)
{
    unsigned sw = 0;
    if (m & 1) sw |= 0x10;
    if (m & 2) sw |= 0x80000;
    if (m & 4) sw |= 0x08;
    if (m & 8) sw |= 0x04;
    if (m & 0x10) sw |= 0x02;
    if (m & 0x20) sw |= 0x01;
    return sw;
}
API(msvcrt, unsigned, _statusfp, (void)) { return sw_from_mxcsr(mxcsr_get()); }
API(msvcrt, unsigned, _clearfp, (void))
{
    unsigned m = mxcsr_get();
    mxcsr_set(m & ~0x3fu);
    return sw_from_mxcsr(m);
}

/* UCRT FE_* exception flags equal the _SW_* bits (inexact 1, underflow 2, overflow 4, divbyzero 8, invalid 0x10);
 * the MXCSR sticky flags are invalid 1, denormal 2, divbyzero 4, overflow 8, underflow 0x10, inexact 0x20. */
#define FE_ALLX 0x1f
static unsigned fe_to_mx(int ex)
{
    unsigned m = 0;
    if (ex & 0x01) m |= 0x20;
    if (ex & 0x02) m |= 0x10;
    if (ex & 0x04) m |= 0x08;
    if (ex & 0x08) m |= 0x04;
    if (ex & 0x10) m |= 0x01;
    return m;
}
API(msvcrt, int, feclearexcept, (int ex))
{
    mxcsr_set(mxcsr_get() & ~fe_to_mx(ex & FE_ALLX));
    return 0;
}
API(msvcrt, int, fetestexcept, (int ex)) { return (int)(sw_from_mxcsr(mxcsr_get()) & (unsigned)(ex & FE_ALLX)); }
API(msvcrt, int, feraiseexcept, (int ex))
{
    mxcsr_set(mxcsr_get() | fe_to_mx(ex & FE_ALLX));
    return 0;
}
API(msvcrt, int, fegetround, (void)) { return (int)(((mxcsr_get() >> 13) & 3) << 8); }
API(msvcrt, int, fesetround, (int mode))
{
    if (mode & ~0x300)
        return 1;
    mxcsr_set((mxcsr_get() & ~0x6000u) | (((unsigned)mode >> 8) & 3) << 13);
    return 0;
}
/* FLT_ROUNDS: 0 toward zero, 1 to nearest, 2 upward, 3 downward */
API(msvcrt, int, __fpe_flt_rounds, (void))
{
    switch ((mxcsr_get() >> 13) & 3) {
    case 0: return 1;
    case 1: return 3;
    case 2: return 2;
    default: return 0;
    }
}

/* ---- complex ------------------------------------------------------------------- */

typedef struct { double _Val[2]; } Dc;
typedef struct { float _Val[2]; } Fc;

static inline double complex dc_in(Dc c) { return c._Val[0] + c._Val[1] * I; }
static inline Dc dc_out(double complex z) { Dc c = {{creal(z), cimag(z)}}; return c; }
static inline float complex fc_in(Fc c) { return CMPLXF(c._Val[0], c._Val[1]); }
static inline Fc fc_out(float complex z) { Fc c = {{crealf(z), cimagf(z)}}; return c; }

/* _Dcomplex and _Lcomplex share a layout; every function exists in a d, f and l flavour */
#define CPLX1(n)                                                                                           \
    API(msvcrt, Dc, n, (Dc z)) { return dc_out(n(dc_in(z))); }                                             \
    API(msvcrt, Fc, n##f, (Fc z)) { return fc_out(n##f(fc_in(z))); }                                       \
    API(msvcrt, Dc, n##l, (Dc z)) { return dc_out(n(dc_in(z))); }

CPLX1(ccos) CPLX1(csin) CPLX1(ctan) CPLX1(ccosh) CPLX1(csinh) CPLX1(ctanh) CPLX1(cexp) CPLX1(clog)
CPLX1(csqrt) CPLX1(cacos) CPLX1(casin) CPLX1(catan) CPLX1(cacosh) CPLX1(casinh) CPLX1(catanh)
CPLX1(conj) CPLX1(cproj)

#define CPLXR(n)                                                                                           \
    API(msvcrt, double, n, (Dc z)) { return n(dc_in(z)); }                                                 \
    API(msvcrt, float, n##f, (Fc z)) { return n##f(fc_in(z)); }                                            \
    API(msvcrt, double, n##l, (Dc z)) { return n(dc_in(z)); }
CPLXR(cabs) CPLXR(carg) CPLXR(creal) CPLXR(cimag)

API(msvcrt, Dc, cpow, (Dc a, Dc b)) { return dc_out(cpow(dc_in(a), dc_in(b))); }
API(msvcrt, Fc, cpowf, (Fc a, Fc b)) { return fc_out(cpowf(fc_in(a), fc_in(b))); }
API(msvcrt, Dc, cpowl, (Dc a, Dc b)) { return dc_out(cpow(dc_in(a), dc_in(b))); }

API(msvcrt, double, _cabs, (Dc z)) { return hypot(z._Val[0], z._Val[1]); }

API(msvcrt, Dc, _Cbuild, (double re, double im)) { Dc c = {{re, im}}; return c; }
API(msvcrt, Dc, _LCbuild, (double re, double im)) { Dc c = {{re, im}}; return c; }
API(msvcrt, Fc, _FCbuild, (float re, float im)) { Fc c = {{re, im}}; return c; }
API(msvcrt, Dc, _Cmulcr, (Dc z, double r)) { Dc c = {{z._Val[0] * r, z._Val[1] * r}}; return c; }
API(msvcrt, Dc, _LCmulcr, (Dc z, double r)) { Dc c = {{z._Val[0] * r, z._Val[1] * r}}; return c; }
API(msvcrt, Fc, _FCmulcr, (Fc z, float r)) { Fc c = {{z._Val[0] * r, z._Val[1] * r}}; return c; }
API(msvcrt, Dc, _Cmulcc, (Dc a, Dc b)) { return dc_out(dc_in(a) * dc_in(b)); }
API(msvcrt, Dc, _LCmulcc, (Dc a, Dc b)) { return dc_out(dc_in(a) * dc_in(b)); }
API(msvcrt, Fc, _FCmulcc, (Fc a, Fc b)) { return fc_out(fc_in(a) * fc_in(b)); }
