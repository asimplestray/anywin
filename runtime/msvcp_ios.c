/* anywin runtime - msvcp140: narrow iostreams (ios_base, basic_ios<char>, basic_streambuf<char>,
 * basic_istream<char>, basic_ostream<char>, basic_iostream<char>).
 *
 * Layouts: see msvcp.h. Everything is locale-free: the classic "C" locale behaviour is built in
 * (characters are bytes, space is isspace, numbers are formatted with printf and parsed with
 * strtod/strtoll), the `locale` objects the library hands out are inert 8-byte blocks.
 *
 * Constructors of classes with a virtual base (basic_istream/ostream/iostream) take a hidden last
 * argument `virt_init` in the MSVC x64 ABI: when set, the constructor is the most-derived one and
 * sets up its own vbptr(s) and constructs the virtual basic_ios; when clear, the caller already
 * did and the vbptr is read as it stands. The virtual base is always located through the vbptr
 * (vbtable[1] = offset of basic_ios from the vbptr's subobject).
 *
 * Calls into program code (streambuf virtuals) use the MS x64 convention. Exceptions: the stream
 * state functions throw ios_base::failure when the exception mask asks for it, through the stubs
 * of msvcp.h; exceptions thrown by a program's streambuf virtuals cannot unwind through the C
 * frames of this file. */
#include "msvcp.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>

#define EOF_ (-1)

#define SBN "?$basic_streambuf@DU?$char_traits@D@std@@@std@@"
#define OSN "?$basic_ostream@DU?$char_traits@D@std@@@std@@"
#define ISN "?$basic_istream@DU?$char_traits@D@std@@@std@@"
#define IOSN "?$basic_ios@DU?$char_traits@D@std@@@std@@"
#define IOSTRN "?$basic_iostream@DU?$char_traits@D@std@@@std@@"
#define SBPTR1 "PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@"
#define SBPTR2 "PEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@"

typedef msvcp_streambuf SB;
typedef msvcp_basic_ios BI;
typedef msvcp_ios_base IB;

/* ---- vftables ------------------------------------------------------------------------------------- */
/* each vftable has a slot in front for the RTTI locator, like MSVC's; the exported symbol is the
 * address of slot 0 */
#define VFTABLE_EXPORT(expname, var)                                                                      \
    __asm__(".globl \"__aw_msvcp140_" expname "\"\n\t.set \"__aw_msvcp140_" expname "\", " #var "+8\n");   \
    static const struct aw_export __aw_exp_##var __attribute__((used, section("aw_exports"), aligned(sizeof(void *)))) = \
        {"msvcp140", expname, (void *)((char *)&var + 8)}

static void *WINAPI ios_base_sdd(IB *p, unsigned flags);
static void *WINAPI basic_ios_sdd(BI *p, unsigned flags);
static void *WINAPI ostream_sdd(BI *p, unsigned flags);
static void *WINAPI istream_sdd(BI *p, unsigned flags);
static void *WINAPI iostream_sdd(BI *p, unsigned flags);

typedef struct {
    void *locator;
    void *slot[1];
} vt1_t;
vt1_t msvcp_vt_ios_base = {NULL, {(void *)ios_base_sdd}};
vt1_t msvcp_vt_basic_ios = {NULL, {(void *)basic_ios_sdd}};
static vt1_t vt_ostream = {NULL, {(void *)ostream_sdd}};
static vt1_t vt_istream = {NULL, {(void *)istream_sdd}};
static vt1_t vt_iostream = {NULL, {(void *)iostream_sdd}};
VFTABLE_EXPORT("??_7ios_base@std@@6B@", msvcp_vt_ios_base);
VFTABLE_EXPORT("??_7" IOSN "6B@", msvcp_vt_basic_ios);

/* ---- locale facets -------------------------------------------------------------------------------
 * The library has no locale machinery of its own: the "C" locale is one inert _Locimp whose facet
 * vector is empty, plus a codecvt<char,char,_Mbstatet> facet built on demand by _Getcat (the
 * use_facet path of <locale>: a miss in the vector calls the category function, which allocates the
 * facet and hands it back). The objects follow the x64 layout of <xlocale>:
 *
 *   _Facet_base / facet   vptr, _Myrefs (4 bytes at +8)
 *   codecvt_base          no data; vtable adds do_always_noconv, do_max_length, do_encoding
 *   codecvt<Elem,Byte,..> no data; vtable adds do_in, do_out, do_unshift, do_length
 *   locale::_Locimp       facet, _Facetvec (+16), _Facetcount (+24), _Catmask (+32),
 *                         _Xparent (+36), _Yarn<char> _Name (+40)
 *
 * char<->char conversion is the identity, so the facet's do_in/do_out/do_unshift report noconv
 * like _Is_codecvt_do_always_noconv_v<char, char> does in the headers. */
typedef struct {
    void *vft;
    void *spare;
    char name[64];
} msvcp_type_descriptor;
typedef struct {
    uint32_t signature, offset, cdOffset;
    int32_t ptd, pchd, pself;
} msvcp_col;
typedef struct {
    uint32_t signature, attributes, numBaseClasses;
    int32_t pbca;
} msvcp_chd;
typedef struct {
    int32_t ptd;
    uint32_t numContainedBases;
    int32_t mdisp, pdisp, vdisp;
    uint32_t attributes;
    int32_t pchd;
} msvcp_bcd;

typedef struct {
    void *vptr;
    uint32_t refs;
    uint32_t pad;
    void **facetvec;
    uint64_t facetcount;
    int32_t catmask;
    uint8_t xparent;
    uint8_t pad2[3];
    const char *name;
    uint8_t yarn[8];
} msvcp_locimp;
_Static_assert(sizeof(msvcp_locimp) == 56, "locale::_Locimp layout");
_Static_assert(offsetof(msvcp_locimp, facetvec) == 16, "_Locimp::_Facetvec");
_Static_assert(offsetof(msvcp_locimp, facetcount) == 24, "_Locimp::_Facetcount");
_Static_assert(offsetof(msvcp_locimp, xparent) == 36, "_Locimp::_Xparent");
_Static_assert(offsetof(msvcp_locimp, name) == 40, "_Locimp::_Name");

enum {
    FACET_DTOR, FACET_INCREF, FACET_DECREF,
    CV_ALWAYS_NOCONV, CV_MAX_LENGTH, CV_ENCODING, CV_IN, CV_OUT, CV_UNSHIFT, CV_LENGTH, FACET_NSLOTS
};

static void *WINAPI facet_dtor(void *p, unsigned flags)
{
    if (flags & 1)
        free(p);
    return p;
}

static void WINAPI facet_inc(void *p)
{
    __atomic_add_fetch((uint32_t *)((char *)p + 8), 1, __ATOMIC_RELAXED);
}

static msvcp_locimp msvcp_global_locimp; /* the C locale, defined below */

static void *WINAPI facet_dec(void *p)
{
    uint32_t now = __atomic_sub_fetch((uint32_t *)((char *)p + 8), 1, __ATOMIC_ACQ_REL);
    if (p == (void *)&msvcp_global_locimp)
        return NULL; /* the C locale lives forever */
    return now == 0 ? p : NULL;
}

static BYTE WINAPI cv_always_noconv(const void *p) { (void)p; return 1; }
static int WINAPI cv_max_length(const void *p) { (void)p; return 1; }
static int WINAPI cv_encoding(const void *p) { (void)p; return 1; }

/* result = {ok, partial, error, noconv}; identity conversion is noconv and leaves the mids at the
 * start of their ranges, exactly like the header implementation for char<->char. */
static int WINAPI cv_in(const void *p, void *state, const char *f1, const char *l1, const char **mid1, char *f2,
                        char *l2, char **mid2)
{
    (void)p, (void)state, (void)l1, (void)l2;
    *mid1 = f1;
    *mid2 = f2;
    return 3;
}
static int WINAPI cv_out(const void *p, void *state, const char *f1, const char *l1, const char **mid1, char *f2,
                         char *l2, char **mid2)
{
    (void)p, (void)state, (void)l1, (void)l2;
    *mid1 = f1;
    *mid2 = f2;
    return 3;
}
static int WINAPI cv_unshift(const void *p, void *state, char *f2, char *l2, char **mid2)
{
    (void)p, (void)state, (void)l2;
    *mid2 = f2;
    return 3;
}
static int WINAPI cv_length(const void *p, void *state, const char *f1, const char *l1, size_t count)
{
    (void)p, (void)state;
    size_t n = (size_t)(l1 - f1);
    return (int)(n < count ? n : count);
}

static void *facet_vt[FACET_NSLOTS + 1] = {
    NULL, /* RTTI locator, filled in by the constructor below */
    (void *)facet_dtor,        (void *)facet_inc,       (void *)facet_dec,
    (void *)cv_always_noconv,  (void *)cv_max_length,   (void *)cv_encoding,
    (void *)cv_in,             (void *)cv_out,          (void *)cv_unshift,
    (void *)cv_length,
};

static struct {
    msvcp_type_descriptor td;
    msvcp_col col;
    msvcp_chd chd;
    uint32_t bca[1];
    msvcp_bcd bcd[1];
} codecvt_rtti;

/* RTTI of the codecvt facet: a complete object locator with 32-bit RVAs from a page base below the
 * tables, so a dynamic_cast or typeid on the facet sees a normal MSVC class. */
__attribute__((constructor)) static void codecvt_rtti_init(void)
{
    uintptr_t base = (uintptr_t)&codecvt_rtti & ~(uintptr_t)0xfff;
    facet_vt[0] = &codecvt_rtti.col;
    memset(&codecvt_rtti, 0, sizeof codecvt_rtti);
    strcpy(codecvt_rtti.td.name, ".?AV?$codecvt@DDU_Mbstatet@@@std@@");
    codecvt_rtti.col.signature = 1;
    codecvt_rtti.col.ptd = (int32_t)((uintptr_t)&codecvt_rtti.td - base);
    codecvt_rtti.col.pchd = (int32_t)((uintptr_t)&codecvt_rtti.chd - base);
    codecvt_rtti.col.pself = (int32_t)((uintptr_t)&codecvt_rtti.col - base);
    codecvt_rtti.chd.numBaseClasses = 1;
    codecvt_rtti.chd.pbca = (int32_t)((uintptr_t)codecvt_rtti.bca - base);
    codecvt_rtti.bca[0] = (uint32_t)((uintptr_t)codecvt_rtti.bcd - base);
    codecvt_rtti.bcd[0].ptd = (int32_t)((uintptr_t)&codecvt_rtti.td - base);
    codecvt_rtti.bcd[0].pdisp = -1;
    codecvt_rtti.bcd[0].attributes = 0x40; /* BCD_HASPCHD */
    codecvt_rtti.bcd[0].pchd = (int32_t)((uintptr_t)&codecvt_rtti.chd - base);
}

static msvcp_locimp msvcp_global_locimp = {
    .vptr = &facet_vt[1],
    .refs = 1,
    .facetvec = NULL,
    .facetcount = 0,
    .catmask = 0,
    .xparent = 0,
    .name = "*",
};

static void *msvcp_facet_new(void)
{
    char *p = calloc(1, 16);
    if (p)
        *(void ***)p = &facet_vt[1];
    return p;
}

/* a locale value (8 bytes: just the _Locimp pointer) for ios_base::_Ploc / streambuf::_Plocale.
 * The C locale is immortal, so the stored reference needs no counting. */
static void *msvcp_locale_alloc(void)
{
    void **l = malloc(sizeof *l);
    if (l)
        *l = &msvcp_global_locimp;
    return l;
}

/* locale::_Getgloballocale: the classic "C" locale implementation */
API_ASM(msvcp140, "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", void *, msvcp_Getgloballocale, (void))
{
    return &msvcp_global_locimp;
}

APIDATA_ASM(msvcp140, "?_Id_cnt@id@locale@std@@0HA", int, msvcp_locale_Id_cnt) = 0;
APIDATA_ASM(msvcp140, "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A", uint64_t, msvcp_codecvt_id) = 0;

/* codecvt<char,char,_Mbstatet>::_Getcat(const facet**, const locale*): build the facet on demand
 * and report the C category it stands for (LC_CTYPE). */
API_ASM(msvcp140, "?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", size_t,
        msvcp_codecvt_Getcat, (const void **ppfacet, const void *ploc))
{
    (void)ploc;
    if (ppfacet && !*ppfacet)
        *ppfacet = msvcp_facet_new();
    return 2; /* LC_CTYPE */
}

/* the non-virtual facet wrappers call the object's virtual do_* slot (a program may derive from
 * codecvt and override them, so this cannot be the identity implementation unconditionally) */
static void *facet_slot(const void *p, int slot)
{
    return (*(void *const *const *)p)[slot];
}

API_ASM(msvcp140, "?always_noconv@codecvt_base@std@@QEBA_NXZ", BYTE, msvcp_codecvt_always_noconv, (const void *p))
{
    return ((BYTE(WINAPI *)(const void *))facet_slot(p, CV_ALWAYS_NOCONV))(p);
}

#define CODECVT_WRAPPER(expname, cname, slot, args, call)                                                 \
    API_ASM(msvcp140, expname, int, cname, args)                                                          \
    {                                                                                                     \
        return ((int(WINAPI *)(const void *, void *, const char *, const char *, const char **, char *,    \
                               char *, char **))facet_slot(p, slot)) call;                                \
    }

CODECVT_WRAPPER("?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z",
                msvcp_codecvt_in, CV_IN,
                (const void *p, void *state, const char *f1, const char *l1, const char **mid1, char *f2, char *l2,
                 char **mid2),
                (p, state, f1, l1, mid1, f2, l2, mid2))
CODECVT_WRAPPER("?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z",
                msvcp_codecvt_out, CV_OUT,
                (const void *p, void *state, const char *f1, const char *l1, const char **mid1, char *f2, char *l2,
                 char **mid2),
                (p, state, f1, l1, mid1, f2, l2, mid2))

API_ASM(msvcp140, "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", int,
        msvcp_codecvt_unshift, (const void *p, void *state, char *f2, char *l2, char **mid2))
{
    return ((int(WINAPI *)(const void *, void *, char *, char *, char **))facet_slot(p, CV_UNSHIFT))(p, state, f2, l2,
                                                                                                    mid2);
}

/* ---- the runtime's private _Lockit mutexes --------------------------------------------------------- */
enum { LOCKIT_LOCALE = 0, LOCKIT_MAX = 8 };
static pthread_mutex_t lockit_mtx[LOCKIT_MAX] = {
    PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP, PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP,
    PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP, PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP,
    PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP, PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP,
    PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP, PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP,
};
extern void AWCDECL __aw_msvcrt__lock_locales(void);
extern void AWCDECL __aw_msvcrt__unlock_locales(void);

static void lockit_lock(int kind)
{
    if (kind == LOCKIT_LOCALE)
        __aw_msvcrt__lock_locales();
    else if (kind > LOCKIT_LOCALE && kind < LOCKIT_MAX)
        pthread_mutex_lock(&lockit_mtx[kind]);
}
static void lockit_unlock(int kind)
{
    if (kind == LOCKIT_LOCALE)
        __aw_msvcrt__unlock_locales();
    else if (kind > LOCKIT_LOCALE && kind < LOCKIT_MAX)
        pthread_mutex_unlock(&lockit_mtx[kind]);
}

API_ASM(msvcp140, "??0_Lockit@std@@QEAA@H@Z", void *, msvcp_Lockit_ctor_kind, (int *p, int kind))
{
    *p = kind;
    lockit_lock(kind);
    return p;
}

API_ASM(msvcp140, "??0_Lockit@std@@QEAA@XZ", void *, msvcp_Lockit_ctor, (int *p))
{
    *p = LOCKIT_LOCALE;
    lockit_lock(LOCKIT_LOCALE);
    return p;
}

API_ASM(msvcp140, "??1_Lockit@std@@QEAA@XZ", void, msvcp_Lockit_dtor, (int *p))
{
    if (p)
        lockit_unlock(*p);
}

/* ---- ios_base -------------------------------------------------------------------------------------- */
typedef struct fnnode {
    struct fnnode *next;
    int index;
    void(WINAPI *pfn)(int event, IB *ios, int index);
} fnnode;
typedef struct arrnode {
    struct arrnode *next;
    int index;
    long lo;
    void *vp;
} arrnode;

static void ios_base_tidy(IB *b)
{
    while (b->calls) { /* erase_event callbacks, then the storage */
        fnnode *n = b->calls;
        b->calls = n->next;
        if (n->pfn)
            n->pfn(0, b, n->index);
        free(n);
    }
    while (b->arr) {
        arrnode *n = b->arr;
        b->arr = n->next;
        free(n);
    }
}

static void ios_base_destroy(IB *b)
{
    if (b->stdstr == 0) {
        ios_base_tidy(b);
        free(b->ploc);
        b->ploc = NULL;
    }
}

API_ASM(msvcp140, "?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z", void, msvcp_Ios_base_dtor, (IB * b))
{
    ios_base_destroy(b);
}

static void *WINAPI ios_base_sdd(IB *p, unsigned flags)
{
    p->vptr = &msvcp_vt_ios_base.slot[0];
    ios_base_destroy(p);
    if (flags & 1)
        free(p);
    return p;
}

API_ASM(msvcp140, "?flags@ios_base@std@@QEBAHXZ", int, msvcp_ios_flags, (const IB *b)) { return b->fmtfl; }
API_ASM(msvcp140, "?flags@ios_base@std@@QEAAHH@Z", int, msvcp_ios_set_flags, (IB * b, int f))
{
    int old = b->fmtfl;
    b->fmtfl = f & 0xffff;
    return old;
}
API_ASM(msvcp140, "?setf@ios_base@std@@QEAAHH@Z", int, msvcp_ios_setf1, (IB * b, int f))
{
    int old = b->fmtfl;
    b->fmtfl |= f & 0xffff;
    return old;
}
API_ASM(msvcp140, "?setf@ios_base@std@@QEAAHHH@Z", int, msvcp_ios_setf2, (IB * b, int f, int mask))
{
    int old = b->fmtfl;
    b->fmtfl = (old & ~(mask & 0xffff)) | (f & mask & 0xffff);
    return old;
}
API_ASM(msvcp140, "?unsetf@ios_base@std@@QEAAXH@Z", void, msvcp_ios_unsetf, (IB * b, int f)) { b->fmtfl &= ~f; }
/* ios_base::operator bool(): true unless failbit or badbit is set */
API_ASM(msvcp140, "??Bios_base@std@@QEBA_NXZ", BYTE, msvcp_ios_bool, (const IB *b))
{
    return (b->mystate & (IOS_FAIL | IOS_BAD)) == 0;
}
API_ASM(msvcp140, "?good@ios_base@std@@QEBA_NXZ", BYTE, msvcp_ios_good, (const IB *b)) { return b->mystate == 0; }
API_ASM(msvcp140, "?eof@ios_base@std@@QEBA_NXZ", BYTE, msvcp_ios_eof, (const IB *b)) { return (b->mystate & IOS_EOF) != 0; }
API_ASM(msvcp140, "?fail@ios_base@std@@QEBA_NXZ", BYTE, msvcp_ios_fail, (const IB *b))
{
    return (b->mystate & (IOS_FAIL | IOS_BAD)) != 0;
}
API_ASM(msvcp140, "?bad@ios_base@std@@QEBA_NXZ", BYTE, msvcp_ios_bad, (const IB *b)) { return (b->mystate & IOS_BAD) != 0; }
API_ASM(msvcp140, "?rdstate@ios_base@std@@QEBAHXZ", int, msvcp_ios_rdstate, (const IB *b)) { return b->mystate; }
API_ASM(msvcp140, "?width@ios_base@std@@QEBA_JXZ", int64_t, msvcp_ios_width_get, (const IB *b)) { return b->wide; }
API_ASM(msvcp140, "?width@ios_base@std@@QEAA_J_J@Z", int64_t, msvcp_ios_width_set, (IB * b, int64_t w))
{
    int64_t old = b->wide;
    b->wide = w;
    return old;
}
API_ASM(msvcp140, "?precision@ios_base@std@@QEBA_JXZ", int64_t, msvcp_ios_prec_get, (const IB *b)) { return b->prec; }
API_ASM(msvcp140, "?precision@ios_base@std@@QEAA_J_J@Z", int64_t, msvcp_ios_prec_set, (IB * b, int64_t p))
{
    int64_t old = b->prec;
    b->prec = p;
    return old;
}
API_ASM(msvcp140, "?exceptions@ios_base@std@@QEBAHXZ", int, msvcp_ios_except_get, (const IB *b)) { return b->except; }

/* ---- stream state ------------------------------------------------------------------------------- */
/* queues ios_base::failure (or `throw;`) when the exception mask selects a set state bit */
static void ios_raise(IB *b, int reraise)
{
    int hit = b->mystate & b->except;
    if (!hit)
        return;
    if (reraise)
        msvcp_throw_later(MX_RETHROW, NULL, 0);
    else if (hit & IOS_BAD)
        msvcp_throw_later(MX_IOS_FAILURE, "ios_base::badbit set", 0);
    else if (hit & IOS_FAIL)
        msvcp_throw_later(MX_IOS_FAILURE, "ios_base::failbit set", 0);
    else
        msvcp_throw_later(MX_IOS_FAILURE, "ios_base::eofbit set", 0);
}

static void ios_clear(BI *ios, int state, int reraise)
{
    int st = state;
    if (!ios->strbuf)
        st |= IOS_BAD;
    ios->base.mystate = st & IOS_STATMASK;
    ios_raise(&ios->base, reraise);
}

void msvcp_ios_setstate(BI *ios, int state) { ios_clear(ios, ios->base.mystate | state, 0); }

MSVCP_EXPORT_THROWING("?clear@ios_base@std@@QEAAXH_N@Z", void, msvcp_ios_base_clear, (IB * b, int state, BYTE reraise))
{
    b->mystate = state & IOS_STATMASK;
    ios_raise(b, reraise != 0);
}

/* ios_base::exceptions(iostate): the new mask is checked against the current state at once */
MSVCP_EXPORT_THROWING("?exceptions@ios_base@std@@QEAAXH@Z", void, msvcp_ios_except_set, (IB * b, int mask))
{
    b->except = mask & IOS_STATMASK;
    ios_raise(b, 0);
}

MSVCP_EXPORT_THROWING("?clear@" IOSN "QEAAXH_N@Z", void, msvcp_basic_ios_clear, (BI * ios, int state, BYTE reraise))
{
    ios_clear(ios, state, reraise != 0);
}

MSVCP_EXPORT_THROWING("?setstate@" IOSN "QEAAXH_N@Z", void, msvcp_basic_ios_setstate, (BI * ios, int state, BYTE reraise))
{
    ios_clear(ios, ios->base.mystate | state, reraise != 0);
}

/* ---- basic_ios ----------------------------------------------------------------------------------- */
static void basic_ios_init(BI *ios, SB *sb, int isstd)
{
    ios->base.ploc = msvcp_locale_alloc(); /* new locale */
    ios->base.except = 0;
    ios->base.fmtfl = FMT_SKIPWS | FMT_DEC;
    ios->base.prec = 6;
    ios->base.wide = 0;
    ios->base.arr = ios->base.calls = NULL;
    ios->base.stdstr = isstd ? 1 : 0;
    ios->strbuf = sb;
    ios->tie = NULL;
    ios->fillch = ' ';
    ios->base.mystate = sb ? IOS_GOOD : IOS_BAD;
}

API_ASM(msvcp140, "??0" IOSN "IEAA@XZ", void *, msvcp_basic_ios_ctor, (BI * ios))
{
    memset(ios, 0, sizeof *ios);
    ios->base.vptr = &msvcp_vt_basic_ios.slot[0];
    return ios;
}

API_ASM(msvcp140, "??1" IOSN "UEAA@XZ", void, msvcp_basic_ios_dtor, (BI * ios))
{
    ios->base.vptr = &msvcp_vt_basic_ios.slot[0];
    ios_base_destroy(&ios->base);
}

static void *WINAPI basic_ios_sdd(BI *p, unsigned flags)
{
    msvcp_basic_ios_dtor(p);
    if (flags & 1)
        free(p);
    return p;
}

API_ASM(msvcp140, "?init@" IOSN "IEAAXPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@_N@Z", void,
        msvcp_basic_ios_init, (BI * ios, SB *sb, BYTE isstd))
{
    basic_ios_init(ios, sb, isstd != 0);
}

API_ASM(msvcp140, "?rdbuf@" IOSN "QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ", SB *, msvcp_basic_ios_rdbuf,
        (const BI *ios))
{
    return ios->strbuf;
}

MSVCP_EXPORT_THROWING("?rdbuf@" IOSN "QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@PEAV32@@Z", SB *,
                      msvcp_basic_ios_set_rdbuf, (BI * ios, SB *sb))
{
    SB *old = ios->strbuf;
    ios->strbuf = sb;
    ios_clear(ios, 0, 0);
    return old;
}

API_ASM(msvcp140, "?fill@" IOSN "QEBADXZ", char, msvcp_basic_ios_fill, (const BI *ios)) { return ios->fillch; }
API_ASM(msvcp140, "?fill@" IOSN "QEAADD@Z", char, msvcp_basic_ios_set_fill, (BI * ios, char c))
{
    char old = ios->fillch;
    ios->fillch = c;
    return old;
}
API_ASM(msvcp140, "?tie@" IOSN "QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@2@XZ", void *, msvcp_basic_ios_tie,
        (const BI *ios))
{
    return ios->tie;
}

/* basic_ios<wchar_t>: same layout as the narrow base (ios_base, stream buffer, tie, fill) */
MSVCP_EXPORT_THROWING("?clear@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", void, msvcp_basic_ios_W_clear,
                      (BI * ios, int state, BYTE reraise))
{
    ios_clear(ios, state, reraise != 0);
}

/* ---- streambuf helpers ------------------------------------------------------------------------------ */
#define SBV(sb, slot) ((sb)->vptr[slot])

static int sb_gnavail(SB *sb) { return *sb->ignext ? *sb->igcount : 0; }
static int sb_pnavail(SB *sb) { return *sb->ipnext ? *sb->ipcount : 0; }
static int sb_underflow(SB *sb) { return ((int(WINAPI *)(SB *))SBV(sb, SB_UNDERFLOW))(sb); }
static int sb_uflow(SB *sb) { return ((int(WINAPI *)(SB *))SBV(sb, SB_UFLOW))(sb); }
static int sb_overflow(SB *sb, int c) { return ((int(WINAPI *)(SB *, int))SBV(sb, SB_OVERFLOW))(sb, c); }
/* these three run after an exception may have been queued: program code called from them must not
 * see (and raise) it, so the queued state is set aside around the call */
static int sb_sync(SB *sb)
{
    msvcp_pend_save_t sv;
    msvcp_pend_save(&sv);
    int r = ((int(WINAPI *)(SB *))SBV(sb, SB_SYNC))(sb);
    msvcp_pend_restore(&sv);
    return r;
}
static void sb_lock(SB *sb)
{
    msvcp_pend_save_t sv;
    msvcp_pend_save(&sv);
    ((void(WINAPI *)(SB *))SBV(sb, SB_LOCK))(sb);
    msvcp_pend_restore(&sv);
}
static void sb_unlock(SB *sb)
{
    msvcp_pend_save_t sv;
    msvcp_pend_save(&sv);
    ((void(WINAPI *)(SB *))SBV(sb, SB_UNLOCK))(sb);
    msvcp_pend_restore(&sv);
}
static int64_t sb_xsputn(SB *sb, const char *p, int64_t n)
{
    return ((int64_t(WINAPI *)(SB *, const char *, int64_t))SBV(sb, SB_XSPUTN))(sb, p, n);
}
static int64_t sb_xsgetn(SB *sb, char *p, int64_t n)
{
    return ((int64_t(WINAPI *)(SB *, char *, int64_t))SBV(sb, SB_XSGETN))(sb, p, n);
}
static int sb_sgetc(SB *sb) { return sb_gnavail(sb) > 0 ? (unsigned char)**sb->ignext : sb_underflow(sb); }
static int sb_sbumpc(SB *sb)
{
    if (sb_gnavail(sb) > 0) {
        --*sb->igcount;
        return (unsigned char)*(*sb->ignext)++;
    }
    return sb_uflow(sb);
}
static int sb_snextc(SB *sb) { return sb_sbumpc(sb) == EOF_ ? EOF_ : sb_sgetc(sb); }
static int sb_sputc(SB *sb, char c)
{
    if (sb_pnavail(sb) > 0) {
        --*sb->ipcount;
        return (unsigned char)(*(*sb->ipnext)++ = c);
    }
    return sb_overflow(sb, (unsigned char)c);
}

/* ---- basic_streambuf ---------------------------------------------------------------------------------- */
static void *WINAPI sb_sdd(SB *sb, unsigned flags);
static void WINAPI sb_nop(SB *sb) { (void)sb; }
static int WINAPI sb_ret_eof1(SB *sb, int c) { (void)sb, (void)c; return EOF_; }
static int WINAPI sb_ret_eof0(SB *sb) { (void)sb; return EOF_; }
static int64_t WINAPI sb_zero64(SB *sb) { (void)sb; return 0; }
static int WINAPI sb_zero(SB *sb) { (void)sb; return 0; }
static void WINAPI sb_imbue_nop(SB *sb, const void *loc) { (void)sb, (void)loc; }
static SB *WINAPI sb_setbuf_def(SB *sb, char *p, int64_t n) { (void)p, (void)n; return sb; }

/* fpos<mbstate_t>: {streamoff _Myoff; fpos_t _Fpos; _Mbstatet _Mystate;} = 24 bytes, returned through
 * a hidden pointer (the second argument of a member) */
static void *WINAPI sb_seekoff_def(SB *sb, void *ret, int64_t off, int dir, int mode)
{
    (void)sb, (void)off, (void)dir, (void)mode;
    memset(ret, 0, 24);
    *(int64_t *)ret = -1;
    return ret;
}
static void *WINAPI sb_seekpos_def(SB *sb, void *ret, const void *pos, int mode)
{
    (void)sb, (void)pos, (void)mode;
    memset(ret, 0, 24);
    *(int64_t *)ret = -1;
    return ret;
}

static int WINAPI sb_uflow_def(SB *sb)
{
    return sb_underflow(sb) == EOF_ ? EOF_ : (--*sb->igcount, (unsigned char)*(*sb->ignext)++);
}

static int64_t WINAPI sb_xsgetn_def(SB *sb, char *p, int64_t n)
{
    int64_t got = 0;
    while (got < n) {
        int avail = sb_gnavail(sb);
        if (avail > 0) {
            int64_t k = n - got < avail ? n - got : avail;
            memcpy(p, *sb->ignext, (size_t)k);
            p += k;
            got += k;
            *sb->ignext += k;
            *sb->igcount -= (int)k;
        } else {
            int c = sb_uflow(sb);
            if (c == EOF_)
                break;
            *p++ = (char)c;
            got++;
        }
    }
    return got;
}

static int64_t WINAPI sb_xsputn_def(SB *sb, const char *p, int64_t n)
{
    int64_t put = 0;
    while (put < n) {
        int avail = sb_pnavail(sb);
        if (avail > 0) {
            int64_t k = n - put < avail ? n - put : avail;
            memcpy(*sb->ipnext, p, (size_t)k);
            p += k;
            put += k;
            *sb->ipnext += k;
            *sb->ipcount -= (int)k;
        } else {
            if (sb_overflow(sb, (unsigned char)*p) == EOF_)
                break;
            p++;
            put++;
        }
    }
    return put;
}

/* the base class's vftable: a locator slot, then the 15 virtual slots */
static void *sb_vtbl[1 + SB_NSLOTS] = {
    NULL,
    (void *)sb_sdd,         /* SB_DTOR */
    (void *)sb_nop,         /* SB_LOCK */
    (void *)sb_nop,         /* SB_UNLOCK */
    (void *)sb_ret_eof1,    /* SB_OVERFLOW */
    (void *)sb_ret_eof1,    /* SB_PBACKFAIL */
    (void *)sb_zero64,      /* SB_SHOWMANYC */
    (void *)sb_ret_eof0,    /* SB_UNDERFLOW */
    (void *)sb_uflow_def,   /* SB_UFLOW */
    (void *)sb_xsgetn_def,  /* SB_XSGETN */
    (void *)sb_xsputn_def,  /* SB_XSPUTN */
    (void *)sb_seekoff_def, /* SB_SEEKOFF */
    (void *)sb_seekpos_def, /* SB_SEEKPOS */
    (void *)sb_setbuf_def,  /* SB_SETBUF */
    (void *)sb_zero,        /* SB_SYNC */
    (void *)sb_imbue_nop,   /* SB_IMBUE */
};
#define sb_vt() (sb_vtbl + 1)

static void sb_init(SB *sb)
{
    sb->vptr = sb_vt();
    sb->igfirst = &sb->gfirst;
    sb->ipfirst = &sb->pfirst;
    sb->ignext = &sb->gnext;
    sb->ipnext = &sb->pnext;
    sb->igcount = &sb->gcount;
    sb->ipcount = &sb->pcount;
    sb->gfirst = sb->pfirst = sb->gnext = sb->pnext = NULL;
    sb->gcount = sb->pcount = 0;
    sb->plocale = msvcp_locale_alloc(); /* new locale */
}

static void sb_destroy(SB *sb)
{
    sb->vptr = sb_vt();
    free(sb->plocale);
    sb->plocale = NULL;
}

static void *WINAPI sb_sdd(SB *sb, unsigned flags)
{
    sb_destroy(sb);
    if (flags & 1)
        free(sb);
    return sb;
}

API_ASM(msvcp140, "??0" SBN "IEAA@XZ", void *, msvcp_sb_ctor, (SB * sb))
{
    sb_init(sb);
    return sb;
}
API_ASM(msvcp140, "??1" SBN "UEAA@XZ", void, msvcp_sb_dtor, (SB * sb)) { sb_destroy(sb); }

/* _Pninc: advance the put pointer by one and return where it was */
API_ASM(msvcp140, "?_Pninc@" SBN "IEAAPEADXZ", char *, msvcp_sb_Pninc, (SB * sb))
{
    --*sb->ipcount;
    return (*sb->ipnext)++;
}

API_ASM(msvcp140, "?gptr@" SBN "IEBAPEADXZ", char *, msvcp_sb_gptr, (const SB *sb)) { return *sb->ignext; }
API_ASM(msvcp140, "?pptr@" SBN "IEBAPEADXZ", char *, msvcp_sb_pptr, (const SB *sb)) { return *sb->ipnext; }
API_ASM(msvcp140, "?eback@" SBN "IEBAPEADXZ", char *, msvcp_sb_eback, (const SB *sb)) { return *sb->igfirst; }
API_ASM(msvcp140, "?pbase@" SBN "IEBAPEADXZ", char *, msvcp_sb_pbase, (const SB *sb)) { return *sb->ipfirst; }
API_ASM(msvcp140, "?egptr@" SBN "IEBAPEADXZ", char *, msvcp_sb_egptr, (const SB *sb))
{
    return *sb->ignext + *sb->igcount;
}
API_ASM(msvcp140, "?epptr@" SBN "IEBAPEADXZ", char *, msvcp_sb_epptr, (const SB *sb))
{
    return *sb->ipnext + *sb->ipcount;
}
API_ASM(msvcp140, "?gbump@" SBN "IEAAXH@Z", void, msvcp_sb_gbump, (SB * sb, int off))
{
    *sb->igcount -= off;
    *sb->ignext += off;
}
API_ASM(msvcp140, "?pbump@" SBN "IEAAXH@Z", void, msvcp_sb_pbump, (SB * sb, int off))
{
    *sb->ipcount -= off;
    *sb->ipnext += off;
}
API_ASM(msvcp140, "?setg@" SBN "IEAAXPEAD00@Z", void, msvcp_sb_setg, (SB * sb, char *first, char *next, char *last))
{
    *sb->igfirst = first;
    *sb->ignext = next;
    *sb->igcount = (int)(last - next);
}
API_ASM(msvcp140, "?setp@" SBN "IEAAXPEAD0@Z", void, msvcp_sb_setp, (SB * sb, char *first, char *last))
{
    *sb->ipfirst = first;
    *sb->ipnext = first;
    *sb->ipcount = (int)(last - first);
}
API_ASM(msvcp140, "?setp@" SBN "IEAAXPEAD00@Z", void, msvcp_sb_setp3, (SB * sb, char *first, char *next, char *last))
{
    *sb->ipfirst = first;
    *sb->ipnext = next;
    *sb->ipcount = (int)(last - next);
}

API_ASM(msvcp140, "?sputc@" SBN "QEAAHD@Z", int, msvcp_sb_sputc, (SB * sb, char c)) { return sb_sputc(sb, c); }
API_ASM(msvcp140, "?sputn@" SBN "QEAA_JPEBD_J@Z", int64_t, msvcp_sb_sputn, (SB * sb, const char *p, int64_t n))
{
    return sb_xsputn(sb, p, n);
}
API_ASM(msvcp140, "?sgetc@" SBN "QEAAHXZ", int, msvcp_sb_sgetc, (SB * sb)) { return sb_sgetc(sb); }
API_ASM(msvcp140, "?sbumpc@" SBN "QEAAHXZ", int, msvcp_sb_sbumpc, (SB * sb)) { return sb_sbumpc(sb); }
API_ASM(msvcp140, "?snextc@" SBN "QEAAHXZ", int, msvcp_sb_snextc, (SB * sb)) { return sb_snextc(sb); }
API_ASM(msvcp140, "?sgetn@" SBN "QEAA_JPEAD_J@Z", int64_t, msvcp_sb_sgetn, (SB * sb, char *p, int64_t n))
{
    return sb_xsgetn(sb, p, n);
}
API_ASM(msvcp140, "?in_avail@" SBN "QEAA_JXZ", int64_t, msvcp_sb_in_avail, (SB * sb))
{
    int n = sb_gnavail(sb);
    return n > 0 ? n : ((int64_t(WINAPI *)(SB *))SBV(sb, SB_SHOWMANYC))(sb);
}
API_ASM(msvcp140, "?pubsync@" SBN "QEAAHXZ", int, msvcp_sb_pubsync, (SB * sb)) { return sb_sync(sb); }

/* _Init: point the six indirection slots at the members (and clear the buffers), or at the caller's
 * parallel storage; the protected member functions below are the ones inlined header code imports. */
API_ASM(msvcp140, "?_Init@" SBN "IEAAXXZ", void, msvcp_sb_Init, (SB * sb))
{
    sb->igfirst = &sb->gfirst;
    sb->ipfirst = &sb->pfirst;
    sb->ignext = &sb->gnext;
    sb->ipnext = &sb->pnext;
    sb->igcount = &sb->gcount;
    sb->ipcount = &sb->pcount;
    sb->pfirst = sb->pnext = NULL;
    sb->pcount = 0;
    sb->gfirst = sb->gnext = NULL;
    sb->gcount = 0;
}

API_ASM(msvcp140, "?_Init@" SBN "IEAAXPEAPEAD0PEAH001@Z", void, msvcp_sb_Init6,
        (SB * sb, char **gf, char **gn, int *gc, char **pf, char **pn, int *pc))
{
    sb->igfirst = gf;
    sb->ipfirst = pf;
    sb->ignext = gn;
    sb->ipnext = pn;
    sb->igcount = gc;
    sb->ipcount = pc;
}

API_ASM(msvcp140, "?_Gnavail@" SBN "IEBA_JXZ", int64_t, msvcp_sb_Gnavail, (const SB *sb))
{
    return *sb->ignext ? *sb->igcount : 0;
}

API_ASM(msvcp140, "?_Pnavail@" SBN "IEBA_JXZ", int64_t, msvcp_sb_Pnavail, (const SB *sb))
{
    return *sb->ipnext ? *sb->ipcount : 0;
}

API_ASM(msvcp140, "?_Gninc@" SBN "IEAAPEADXZ", char *, msvcp_sb_Gninc, (SB * sb))
{
    --*sb->igcount;
    return (*sb->ignext)++;
}

API_ASM(msvcp140, "?_Gndec@" SBN "IEAAPEADXZ", char *, msvcp_sb_Gndec, (SB * sb))
{
    ++*sb->igcount;
    return --(*sb->ignext);
}

/* basic_streambuf::getloc() returns * _Plocale by value. A class with a copy constructor and
 * destructor is returned through a hidden buffer (rcx), with `this` in rdx; the returned locale
 * owns a reference to the _Locimp, as locale's copy constructor makes one. */
API_ASM(msvcp140, "?getloc@" SBN "QEBA?AVlocale@2@XZ", void *, msvcp_sb_getloc, (void *ret, const SB *sb))
{
    void *imp = sb->plocale ? *(void *const *)sb->plocale : (void *)&msvcp_global_locimp;
    facet_inc(imp);
    *(void **)ret = imp;
    return ret;
}

/* the protected virtuals' default implementations (programs derive from the class and import the
 * ones they do not override) */
API_ASM(msvcp140, "?_Lock@" SBN "UEAAXXZ", void, msvcp_sb_Lock, (SB * sb)) { (void)sb; }
API_ASM(msvcp140, "?_Unlock@" SBN "UEAAXXZ", void, msvcp_sb_Unlock, (SB * sb)) { (void)sb; }
API_ASM(msvcp140, "?overflow@" SBN "MEAAHH@Z", int, msvcp_sb_overflow, (SB * sb, int c)) { return sb_ret_eof1(sb, c); }
API_ASM(msvcp140, "?pbackfail@" SBN "MEAAHH@Z", int, msvcp_sb_pbackfail, (SB * sb, int c)) { return sb_ret_eof1(sb, c); }
API_ASM(msvcp140, "?showmanyc@" SBN "MEAA_JXZ", int64_t, msvcp_sb_showmanyc, (SB * sb)) { return sb_zero64(sb); }
API_ASM(msvcp140, "?underflow@" SBN "MEAAHXZ", int, msvcp_sb_underflow, (SB * sb)) { return sb_ret_eof0(sb); }
API_ASM(msvcp140, "?uflow@" SBN "MEAAHXZ", int, msvcp_sb_uflow, (SB * sb)) { return sb_uflow_def(sb); }
API_ASM(msvcp140, "?xsgetn@" SBN "MEAA_JPEAD_J@Z", int64_t, msvcp_sb_xsgetn, (SB * sb, char *p, int64_t n))
{
    return sb_xsgetn_def(sb, p, n);
}
API_ASM(msvcp140, "?xsputn@" SBN "MEAA_JPEBD_J@Z", int64_t, msvcp_sb_xsputn, (SB * sb, const char *p, int64_t n))
{
    return sb_xsputn_def(sb, p, n);
}
API_ASM(msvcp140, "?seekoff@" SBN "MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", void *, msvcp_sb_seekoff,
        (SB * sb, void *ret, int64_t off, int dir, int mode))
{
    return sb_seekoff_def(sb, ret, off, dir, mode);
}
API_ASM(msvcp140, "?seekpos@" SBN "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", void *, msvcp_sb_seekpos,
        (SB * sb, void *ret, const void *pos, int mode))
{
    return sb_seekpos_def(sb, ret, pos, mode);
}
API_ASM(msvcp140, "?setbuf@" SBN "MEAAPEAV12@PEAD_J@Z", SB *, msvcp_sb_setbuf, (SB * sb, char *p, int64_t n))
{
    return sb_setbuf_def(sb, p, n);
}
API_ASM(msvcp140, "?sync@" SBN "MEAAHXZ", int, msvcp_sb_sync, (SB * sb)) { return sb_zero(sb); }
API_ASM(msvcp140, "?imbue@" SBN "MEAAXAEBVlocale@2@@Z", void, msvcp_sb_imbue, (SB * sb, const void *loc))
{
    sb_imbue_nop(sb, loc);
}

APIDATA_ASM(msvcp140, "?_BADOFF@std@@3_JB", const int64_t, msvcp_BADOFF) = -1;

/* ---- basic_ostream -------------------------------------------------------------------------------------- */
static BI *ios_of(void *strm)
{
    const int *vbt = *(const int *const *)strm;
    return (BI *)((char *)strm + vbt[1]);
}

/* vbtables of the standalone (most-derived) streams: {offset of vbptr, offset of basic_ios} */
static const int vbt_ostream[2] = {0, 8};
static const int vbt_istream[2] = {0, 16};
static const int vbt_iostream_i[2] = {0, 24};
static const int vbt_iostream_o[2] = {0, 8};

typedef struct {
    BI *ios;
    SB *sb;
    int ok;
} sentry_t;

static void ostream_flush_impl(void *os);

static void osentry_begin(sentry_t *s, void *os)
{
    s->ios = ios_of(os);
    s->sb = s->ios->strbuf;
    if (s->sb)
        sb_lock(s->sb);
    if (s->ios->base.mystate == 0 && s->ios->tie)
        ostream_flush_impl(s->ios->tie);
    s->ok = s->ios->base.mystate == 0; /* like the STL: a stream that is not good just skips the output */
}

static int uncaught(void) { return msvcp_uncaught_exception(); }

static void osfx(void *os)
{
    BI *ios = ios_of(os);
    if (ios->base.fmtfl & FMT_UNITBUF)
        ostream_flush_impl(os);
}

static void osentry_end(sentry_t *s, void *os)
{
    if (!uncaught())
        osfx(os);
    if (s->sb)
        sb_unlock(s->sb);
}

MSVCP_EXPORT_THROWING("?_Osfx@" OSN "QEAAXXZ", void, msvcp_ostream_Osfx, (void *os)) { osfx(os); }

static void ostream_flush_impl(void *os)
{
    BI *ios = ios_of(os);
    if (ios->strbuf && !(ios->base.mystate & (IOS_FAIL | IOS_BAD)) && sb_sync(ios->strbuf) == -1)
        msvcp_ios_setstate(ios, IOS_BAD);
}

MSVCP_EXPORT_THROWING("?flush@" OSN "QEAAAEAV12@XZ", void *, msvcp_ostream_flush, (void *os))
{
    ostream_flush_impl(os);
    return os;
}

MSVCP_EXPORT_THROWING("??0" OSN "QEAA@" SBPTR1 "_N@Z", void *, msvcp_ostream_ctor,
                      (void *os, SB *sb, BYTE isstd, BYTE virt_init))
{
    char *p = os;
    if (virt_init) {
        *(const int **)p = vbt_ostream;
        msvcp_basic_ios_ctor((BI *)(p + 8));
    }
    BI *ios = ios_of(os);
    basic_ios_init(ios, sb, isstd != 0);
    ios->base.vptr = &vt_ostream.slot[0];
    return os;
}

/* the base-object destructors have nothing to release: the virtual basic_ios is destroyed by the
 * most-derived destructor */
API_ASM(msvcp140, "??1" OSN "UEAA@XZ", void, msvcp_ostream_dtor, (void *p)) { (void)p; }
API_ASM(msvcp140, "??1" ISN "UEAA@XZ", void, msvcp_istream_dtor, (void *p)) { (void)p; }

static void *WINAPI ostream_sdd(BI *ios, unsigned flags)
{
    msvcp_basic_ios_dtor(ios);
    if (flags & 1)
        free((char *)ios - 8);
    return (char *)ios - 8;
}

/* number output: sentry, padding by width/fill/adjustfield, width reset */
static void put_padded(SB *sb, BI *ios, const char *s, int n, int signlen, int *state)
{
    int64_t w = ios->base.wide;
    int pad = w > n ? (int)(w - n) : 0;
    int adj = ios->base.fmtfl & FMT_ADJUSTFIELD;
    int before = 0, mid = 0, after = 0;
    if (adj == FMT_LEFT)
        after = pad;
    else if (adj == FMT_INTERNAL)
        mid = pad;
    else
        before = pad;
    char fill = ios->fillch;
    for (int i = 0; i < before; i++)
        if (sb_sputc(sb, fill) == EOF_) {
            *state |= IOS_BAD;
            return;
        }
    if (signlen && sb_xsputn(sb, s, signlen) != signlen) {
        *state |= IOS_BAD;
        return;
    }
    for (int i = 0; i < mid; i++)
        if (sb_sputc(sb, fill) == EOF_) {
            *state |= IOS_BAD;
            return;
        }
    if (n > signlen && sb_xsputn(sb, s + signlen, n - signlen) != n - signlen) {
        *state |= IOS_BAD;
        return;
    }
    for (int i = 0; i < after; i++)
        if (sb_sputc(sb, fill) == EOF_) {
            *state |= IOS_BAD;
            return;
        }
}

static void out_text(void *os, const char *s, int n, int signlen)
{
    sentry_t se;
    osentry_begin(&se, os);
    if (se.ok) {
        int state = 0;
        if (se.sb)
            put_padded(se.sb, se.ios, s, n, signlen, &state);
        se.ios->base.wide = 0;
        if (state)
            msvcp_ios_setstate(se.ios, state);
    }
    osentry_end(&se, os);
}

/* integers: mag is the value (already masked to its type's width for hex/oct), neg its sign */
static void out_integer(void *os, uint64_t mag, int neg, int is_signed)
{
    BI *ios = ios_of(os);
    int fl = ios->base.fmtfl, base = fl & FMT_BASEFIELD;
    char buf[80];
    int n = 0, signlen = 0;
    if (base == FMT_OCT || base == FMT_HEX) {
        const char *f;
        if (base == FMT_OCT)
            f = "%llo";
        else
            f = (fl & FMT_UPPERCASE) ? "%llX" : "%llx";
        char digits[40];
        snprintf(digits, sizeof digits, f, (unsigned long long)mag);
        if ((fl & FMT_SHOWBASE) && mag) {
            if (base == FMT_OCT) {
                buf[n++] = '0';
                signlen = 1;
            } else {
                buf[n++] = '0';
                buf[n++] = (fl & FMT_UPPERCASE) ? 'X' : 'x';
                signlen = 2;
            }
        }
        n += snprintf(buf + n, sizeof buf - (size_t)n, "%s", digits);
    } else {
        if (is_signed && neg)
            buf[n++] = '-', signlen = 1;
        else if (is_signed && (fl & FMT_SHOWPOS))
            buf[n++] = '+', signlen = 1;
        n += snprintf(buf + n, sizeof buf - (size_t)n, "%llu", (unsigned long long)mag);
    }
    out_text(os, buf, n, signlen);
}

static void out_signed(void *os, int64_t v, int bits)
{
    BI *ios = ios_of(os);
    int base = ios->base.fmtfl & FMT_BASEFIELD;
    if (base == FMT_OCT || base == FMT_HEX) {
        uint64_t u = (uint64_t)v;
        if (bits < 64)
            u &= (1ull << bits) - 1;
        out_integer(os, u, 0, 0);
    } else {
        out_integer(os, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, v < 0, 1);
    }
}

#define OSOP(mangled_arg, cname, ctype, body)                                                               \
    MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@" mangled_arg "@Z", void *, cname, (void *os, ctype v))     \
    {                                                                                                       \
        body;                                                                                               \
        return os;                                                                                          \
    }

OSOP("G", msvcp_ostream_ushort, uint16_t, out_integer(os, v, 0, 0)) /* operator<<(unsigned short) */
OSOP("F", msvcp_ostream_short, int16_t, out_signed(os, (int64_t)v, 16))
OSOP("H", msvcp_ostream_int, int32_t, out_signed(os, (int64_t)v, 32))
OSOP("I", msvcp_ostream_uint, uint32_t, out_integer(os, v, 0, 0))
OSOP("J", msvcp_ostream_long, int32_t, out_signed(os, (int64_t)v, 32))
OSOP("K", msvcp_ostream_ulong, uint32_t, out_integer(os, v, 0, 0))
OSOP("_J", msvcp_ostream_llong, int64_t, out_signed(os, v, 64))
OSOP("_K", msvcp_ostream_ullong, uint64_t, out_integer(os, v, 0, 0))

MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@_N@Z", void *, msvcp_ostream_bool, (void *os, BYTE v))
{
    if (ios_of(os)->base.fmtfl & FMT_BOOLALPHA)
        out_text(os, v ? "true" : "false", v ? 4 : 5, 0);
    else
        out_integer(os, v != 0, 0, 1);
    return os;
}

MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@PEBX@Z", void *, msvcp_ostream_ptr, (void *os, const void *v))
{
    char buf[24];
    int n = snprintf(buf, sizeof buf, "%016llX", (unsigned long long)(uintptr_t)v);
    out_text(os, buf, n, 0);
    return os;
}

/* manipulators taking ios_base&: ostream& operator<<(ios_base& (*pf)(ios_base&)) */
MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", void *, msvcp_ostream_manip,
                      (void *os, void *(WINAPI *pf)(void *)))
{
    pf(ios_of(os));
    return os;
}

static int fmt_double(BI *ios, double v, char *buf, size_t cap, int *signlen)
{
    int fl = ios->base.fmtfl;
    int up = (fl & FMT_UPPERCASE) != 0;
    *signlen = 0;
    if (isnan(v) || isinf(v)) {
        int neg = signbit(v) != 0, n = 0;
        if (neg)
            buf[n++] = '-', *signlen = 1;
        else if (fl & FMT_SHOWPOS)
            buf[n++] = '+', *signlen = 1;
        if (isinf(v))
            n += snprintf(buf + n, cap - (size_t)n, up ? "INF" : "inf");
        else
            n += snprintf(buf + n, cap - (size_t)n, neg ? (up ? "NAN(IND)" : "nan(ind)") : (up ? "NAN" : "nan"));
        return n;
    }
    char f[16];
    int k = 0;
    f[k++] = '%';
    if (fl & FMT_SHOWPOS)
        f[k++] = '+';
    if (fl & FMT_SHOWPOINT)
        f[k++] = '#';
    int ff = fl & FMT_FLOATFIELD;
    int64_t prec = ios->base.prec;
    int n;
    if (ff == (FMT_FIXED | FMT_SCIENTIFIC)) {
        f[k++] = up ? 'A' : 'a';
        f[k] = 0;
        n = snprintf(buf, cap, f, v);
    } else {
        f[k++] = '.';
        f[k++] = '*';
        f[k++] = ff == FMT_FIXED ? (up ? 'F' : 'f') : ff == FMT_SCIENTIFIC ? (up ? 'E' : 'e') : (up ? 'G' : 'g');
        f[k] = 0;
        n = snprintf(buf, cap, f, (int)(prec < 0 ? 6 : prec > 400 ? 400 : prec), v);
    }
    if (n >= (int)cap)
        n = (int)cap - 1;
    if (buf[0] == '-' || buf[0] == '+')
        *signlen = 1;
    if (n > 2 && buf[*signlen] == '0' && (buf[*signlen + 1] == 'x' || buf[*signlen + 1] == 'X'))
        *signlen += 2;
    return n;
}

static void out_double(void *os, double v)
{
    char buf[512];
    int signlen;
    int n = fmt_double(ios_of(os), v, buf, sizeof buf, &signlen);
    out_text(os, buf, n, signlen);
}

MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@N@Z", void *, msvcp_ostream_double, (void *os, double v))
{
    out_double(os, v);
    return os;
}
MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@M@Z", void *, msvcp_ostream_float, (void *os, float v))
{
    out_double(os, v);
    return os;
}
MSVCP_EXPORT_THROWING("??6" OSN "QEAAAEAV01@O@Z", void *, msvcp_ostream_ldouble, (void *os, double v))
{
    out_double(os, v);
    return os;
}

MSVCP_EXPORT_THROWING("?put@" OSN "QEAAAEAV12@D@Z", void *, msvcp_ostream_put, (void *os, char c))
{
    sentry_t se;
    osentry_begin(&se, os);
    if (se.ok && se.sb && sb_sputc(se.sb, c) == EOF_)
        msvcp_ios_setstate(se.ios, IOS_BAD);
    osentry_end(&se, os);
    return os;
}

MSVCP_EXPORT_THROWING("?write@" OSN "QEAAAEAV12@PEBD_J@Z", void *, msvcp_ostream_write,
                      (void *os, const char *p, int64_t n))
{
    sentry_t se;
    osentry_begin(&se, os);
    if (se.ok && se.sb && sb_xsputn(se.sb, p, n) != n)
        msvcp_ios_setstate(se.ios, IOS_BAD);
    osentry_end(&se, os);
    return os;
}

/* ---- basic_istream ---------------------------------------------------------------------------------------- */
#define CHCOUNT(is) (*(int64_t *)((char *)(is) + 8))

MSVCP_EXPORT_THROWING("??0" ISN "QEAA@" SBPTR1 "_N@Z", void *, msvcp_istream_ctor,
                      (void *is, SB *sb, BYTE isstd, BYTE virt_init))
{
    char *p = is;
    if (virt_init) {
        *(const int **)p = vbt_istream;
        msvcp_basic_ios_ctor((BI *)(p + 16));
    }
    CHCOUNT(is) = 0;
    BI *ios = ios_of(is);
    basic_ios_init(ios, sb, isstd != 0);
    ios->base.vptr = &vt_istream.slot[0];
    return is;
}

static void *WINAPI istream_sdd(BI *ios, unsigned flags)
{
    msvcp_basic_ios_dtor(ios);
    if (flags & 1)
        free((char *)ios - 16);
    return (char *)ios - 16;
}

/* sentry: lock, flush the tie, skip white space; returns whether extraction may proceed.
 * *state collects the bits the caller must set (the sentry sets failbit itself when it fails) */
static int isentry_begin(sentry_t *s, void *is, int noskip)
{
    int state = 0;
    s->ios = ios_of(is);
    s->sb = s->ios->strbuf;
    if (s->sb)
        sb_lock(s->sb);
    if (s->ios->base.mystate == 0 && s->sb) {
        if (s->ios->tie)
            ostream_flush_impl(s->ios->tie);
        if (!noskip && (s->ios->base.fmtfl & FMT_SKIPWS)) {
            int c = sb_sgetc(s->sb);
            while (c != EOF_ && isspace(c))
                c = sb_snextc(s->sb);
            if (c == EOF_)
                state |= IOS_EOF | IOS_FAIL;
        }
    }
    s->ok = s->ios->base.mystate == 0 && state == 0;
    if (!s->ok)
        msvcp_ios_setstate(s->ios, state | IOS_FAIL);
    return s->ok;
}

static void isentry_end(sentry_t *s)
{
    if (s->sb)
        sb_unlock(s->sb);
}

/* basic_istream::_Ipfx(bool noskip): the body of the inline sentry, exported for code that calls
 * it directly. A set state bit fails the sentry (setstate(failbit)); end of input after skipping
 * white space sets eofbit too. */
MSVCP_EXPORT_THROWING("?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", BYTE, msvcp_istream_Ipfx,
                      (void *is, BYTE noskip))
{
    BI *ios = ios_of(is);
    if (ios->base.mystate != 0) {
        ios_clear(ios, ios->base.mystate | IOS_FAIL, 0);
        return 0;
    }
    if (ios->tie)
        ostream_flush_impl(ios->tie);
    int eof = 0;
    if (!noskip && (ios->base.fmtfl & FMT_SKIPWS) && ios->strbuf) {
        int c = sb_sgetc(ios->strbuf);
        for (;; c = sb_snextc(ios->strbuf)) {
            if (c == EOF_) {
                eof = 1;
                break;
            }
            if (!isspace(c))
                break;
        }
    }
    if (eof)
        ios_clear(ios, ios->base.mystate | IOS_EOF | IOS_FAIL, 0);
    return ios->base.mystate == 0;
}

MSVCP_EXPORT_THROWING("?peek@" ISN "QEAAHXZ", int, msvcp_istream_peek, (void *is))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int meta = EOF_, state = 0;
    if (isentry_begin(&se, is, 1)) {
        meta = sb_sgetc(se.sb);
        if (meta == EOF_)
            state |= IOS_EOF;
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return meta;
}

MSVCP_EXPORT_THROWING("?get@" ISN "QEAAHXZ", int, msvcp_istream_get, (void *is))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int meta = EOF_, state = 0;
    if (isentry_begin(&se, is, 1)) {
        meta = sb_sbumpc(se.sb);
        if (meta == EOF_)
            state |= IOS_EOF | IOS_FAIL;
        else
            CHCOUNT(is) = 1;
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return meta;
}

MSVCP_EXPORT_THROWING("?get@" ISN "QEAAAEAV12@AEAD@Z", void *, msvcp_istream_get_char, (void *is, char *out))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1)) {
        int meta = sb_sbumpc(se.sb);
        if (meta == EOF_)
            state |= IOS_EOF | IOS_FAIL;
        else {
            *out = (char)meta;
            CHCOUNT(is) = 1;
        }
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return is;
}

static void get_delim(void *is, char *s, int64_t n, int delim)
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1) && n > 1) {
        int meta = sb_sgetc(se.sb);
        for (; --n > 0; meta = sb_snextc(se.sb)) {
            if (meta == EOF_) {
                state |= IOS_EOF;
                break;
            } else if ((char)meta == (char)delim) {
                break;
            }
            *s++ = (char)meta;
            CHCOUNT(is)++;
        }
    }
    msvcp_ios_setstate(se.ios, CHCOUNT(is) == 0 ? state | IOS_FAIL : state);
    *s = 0;
    isentry_end(&se);
}

MSVCP_EXPORT_THROWING("?get@" ISN "QEAAAEAV12@PEAD_J@Z", void *, msvcp_istream_get_str, (void *is, char *s, int64_t n))
{
    if (n > 0)
        get_delim(is, s, n, '\n');
    else
        msvcp_ios_setstate(ios_of(is), IOS_FAIL);
    return is;
}

MSVCP_EXPORT_THROWING("?get@" ISN "QEAAAEAV12@PEAD_JD@Z", void *, msvcp_istream_get_delim,
                      (void *is, char *s, int64_t n, char delim))
{
    if (n > 0)
        get_delim(is, s, n, delim);
    else
        msvcp_ios_setstate(ios_of(is), IOS_FAIL);
    return is;
}

MSVCP_EXPORT_THROWING("?read@" ISN "QEAAAEAV12@PEAD_J@Z", void *, msvcp_istream_read, (void *is, char *s, int64_t n))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1)) {
        CHCOUNT(is) = sb_xsgetn(se.sb, s, n);
        if (CHCOUNT(is) != n)
            state |= IOS_EOF | IOS_FAIL;
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return is;
}

MSVCP_EXPORT_THROWING("?ignore@" ISN "QEAAAEAV12@_JH@Z", void *, msvcp_istream_ignore, (void *is, int64_t n, int delim))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1)) {
        for (;;) {
            if (n != INT64_MAX && n <= 0)
                break;
            int meta = sb_sbumpc(se.sb);
            if (meta == EOF_) {
                state |= IOS_EOF;
                break;
            }
            CHCOUNT(is)++;
            if (n != INT64_MAX)
                n--;
            if (meta == delim)
                break;
        }
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return is;
}

API_ASM(msvcp140, "?gcount@" ISN "QEBA_JXZ", int64_t, msvcp_istream_gcount, (const void *is)) { return CHCOUNT(is); }

/* ---- formatted extraction ------------------------------------------------------------------------------- */
typedef struct {
    char buf[400];
    int n;
} tok_t;

static void tok_add(tok_t *t, int c)
{
    if (t->n < (int)sizeof t->buf - 1)
        t->buf[t->n++] = (char)c;
}

static int tok_digits(SB *sb, tok_t *t, int *c, int (*pred)(int))
{
    int any = 0;
    while (*c != EOF_ && pred(*c)) {
        tok_add(t, *c);
        *c = sb_snextc(sb);
        any = 1;
    }
    return any;
}
static int is_dec(int c) { return c >= '0' && c <= '9'; }
static int is_oct(int c) { return c >= '0' && c <= '7'; }
static int is_hex(int c) { return isxdigit(c); }

/* floating point: [sign] digits [. digits] [e [sign] digits] */
static void in_double(void *is, double *out)
{
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 0)) {
        tok_t t = {{0}, 0};
        int c = sb_sgetc(se.sb), any = 0, bad = 0;
        if (c == '+' || c == '-') {
            tok_add(&t, c);
            c = sb_snextc(se.sb);
        }
        any = tok_digits(se.sb, &t, &c, is_dec);
        if (c == '.') {
            tok_add(&t, c);
            c = sb_snextc(se.sb);
            any |= tok_digits(se.sb, &t, &c, is_dec);
        }
        if (any && (c == 'e' || c == 'E')) {
            tok_add(&t, c);
            c = sb_snextc(se.sb);
            if (c == '+' || c == '-') {
                tok_add(&t, c);
                c = sb_snextc(se.sb);
            }
            if (!tok_digits(se.sb, &t, &c, is_dec))
                bad = 1;
        }
        if (c == EOF_)
            state |= IOS_EOF;
        if (!any || bad) {
            *out = 0;
            state |= IOS_FAIL;
        } else {
            t.buf[t.n] = 0;
            errno = 0;
            double v = strtod(t.buf, NULL);
            if (errno == ERANGE && isinf(v))
                state |= IOS_FAIL;
            *out = v;
        }
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
}

/* integers: [sign] digits in the base of the basefield (none set: 0x/0 prefixes decide) */
static void in_integer(void *is, void *out, int bits, int is_signed)
{
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 0)) {
        tok_t t = {{0}, 0};
        int bf = se.ios->base.fmtfl & FMT_BASEFIELD;
        int base = bf == FMT_OCT ? 8 : bf == FMT_HEX ? 16 : bf == FMT_DEC ? 10 : 0;
        int c = sb_sgetc(se.sb), any = 0, neg = 0;
        if (c == '+' || c == '-') {
            neg = c == '-';
            tok_add(&t, c);
            c = sb_snextc(se.sb);
        }
        if (c == '0' && (base == 0 || base == 16 || base == 8)) {
            tok_add(&t, c);
            any = 1;
            c = sb_snextc(se.sb);
            if ((c == 'x' || c == 'X') && (base == 0 || base == 16)) {
                tok_add(&t, c);
                c = sb_snextc(se.sb);
                base = 16;
                any = 0;
            } else if (base == 0) {
                base = 8;
            }
        }
        if (base == 0)
            base = 10;
        any |= tok_digits(se.sb, &t, &c, base == 16 ? is_hex : base == 8 ? is_oct : is_dec);
        if (c == EOF_)
            state |= IOS_EOF;
        uint64_t u = 0;
        if (!any) {
            state |= IOS_FAIL;
        } else {
            t.buf[t.n] = 0;
            errno = 0;
            const char *digits = t.buf + (t.buf[0] == '+' || t.buf[0] == '-');
            if (is_signed) {
                long long v = strtoll(t.buf, NULL, base);
                long long lo = bits == 64 ? INT64_MIN : -(1ll << (bits - 1)), hi = bits == 64 ? INT64_MAX : (1ll << (bits - 1)) - 1;
                if (errno == ERANGE || v < lo || v > hi) {
                    state |= IOS_FAIL;
                    v = v < 0 ? lo : hi;
                }
                u = (uint64_t)v;
            } else {
                /* the magnitude is range-checked on its own; a minus sign then wraps it */
                unsigned long long v = strtoull(digits, NULL, base);
                unsigned long long hi = bits == 64 ? UINT64_MAX : (1ull << bits) - 1;
                if (errno == ERANGE || v > hi) {
                    state |= IOS_FAIL;
                    v = hi;
                } else if (neg) {
                    v = ((unsigned long long)0 - v) & hi;
                }
                u = v;
            }
        }
        if (any || (state & IOS_FAIL)) {
            if (bits == 16)
                *(uint16_t *)out = (uint16_t)u;
            else if (bits == 32)
                *(uint32_t *)out = (uint32_t)u;
            else
                *(uint64_t *)out = u;
        } else {
            memset(out, 0, (size_t)bits / 8);
        }
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
}

MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAN@Z", void *, msvcp_istream_double, (void *is, double *v))
{
    in_double(is, v);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAM@Z", void *, msvcp_istream_float, (void *is, float *v))
{
    double d = *v; /* a failed sentry leaves the value alone */
    in_double(is, &d);
    *v = (float)d;
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAG@Z", void *, msvcp_istream_ushort, (void *is, uint16_t *v))
{
    in_integer(is, v, 16, 0);
    return is;
}
/* basic_istream& operator>>(basic_istream& (*pf)(basic_istream&)) */
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", void *, msvcp_istream_manip,
                      (void *is, void *(WINAPI *pf)(void *)))
{
    return pf(is);
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAH@Z", void *, msvcp_istream_int, (void *is, int32_t *v))
{
    in_integer(is, v, 32, 1);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAI@Z", void *, msvcp_istream_uint, (void *is, uint32_t *v))
{
    in_integer(is, v, 32, 0);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAJ@Z", void *, msvcp_istream_long, (void *is, int32_t *v))
{
    in_integer(is, v, 32, 1);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAK@Z", void *, msvcp_istream_ulong, (void *is, uint32_t *v))
{
    in_integer(is, v, 32, 0);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEA_J@Z", void *, msvcp_istream_llong, (void *is, int64_t *v))
{
    in_integer(is, v, 64, 1);
    return is;
}
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEA_K@Z", void *, msvcp_istream_ullong, (void *is, uint64_t *v))
{
    in_integer(is, v, 64, 0);
    return is;
}

/* ---- basic_iostream ----------------------------------------------------------------------------------------- */
/* layout: istream part (vbptr, _Chcount) at 0, ostream part (vbptr) at 16, basic_ios at 24 */
MSVCP_EXPORT_THROWING("??0" IOSTRN "QEAA@" SBPTR1 "@Z", void *, msvcp_iostream_ctor, (void *ios_, SB *sb, BYTE virt_init))
{
    char *p = ios_;
    if (virt_init) {
        *(const int **)p = vbt_iostream_i;
        *(const int **)(p + 16) = vbt_iostream_o;
        msvcp_basic_ios_ctor((BI *)(p + 24));
    }
    CHCOUNT(p) = 0;
    BI *ios = ios_of(p);
    basic_ios_init(ios, sb, 0);
    ios->base.vptr = &vt_iostream.slot[0];
    return ios_;
}

/* the base-object destructor: the members and non-virtual bases have nothing to release; the
 * virtual basic_ios is destroyed by the most-derived destructor */
API_ASM(msvcp140, "??1" IOSTRN "UEAA@XZ", void, msvcp_iostream_dtor, (void *p)) { (void)p; }

static void *WINAPI iostream_sdd(BI *ios, unsigned flags)
{
    msvcp_basic_ios_dtor(ios);
    if (flags & 1)
        free((char *)ios - 24);
    return (char *)ios - 24;
}

/* ---- short extraction and ios_base manipulators ------------------------------------------------------- */
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@AEAF@Z", void *, msvcp_istream_short, (void *is, int16_t *v))
{
    in_integer(is, v, 16, 1);
    return is;
}

/* basic_istream& operator>>(ios_base& (*pf)(ios_base&)): std::hex, std::dec, std::fixed, ... */
MSVCP_EXPORT_THROWING("??5" ISN "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", void *, msvcp_istream_manip_ios,
                      (void *is, void *(WINAPI *pf)(void *)))
{
    pf(ios_of(is));
    return is;
}

/* ---- wide (wchar_t, 2-byte elements) stream members ---------------------------------------------------- */
/* The virtual functions of basic_streambuf<wchar_t> take wchar_t* / streamsize; everything else
 * (the object layout, the ios_base part, the sentry logic) is shared with the narrow streams. */
static int64_t sbw_gnavail(SB *sb) { return *sb->ignext ? *sb->igcount : 0; }
static int sbw_underflow(SB *sb) { return ((int(WINAPI *)(SB *))SBV(sb, SB_UNDERFLOW))(sb); }
static int sbw_uflow(SB *sb) { return ((int(WINAPI *)(SB *))SBV(sb, SB_UFLOW))(sb); }
static int64_t sbw_xsgetn(SB *sb, uint16_t *p, int64_t n)
{
    return ((int64_t(WINAPI *)(SB *, uint16_t *, int64_t))SBV(sb, SB_XSGETN))(sb, p, n);
}
static int64_t sbw_xsputn(SB *sb, const uint16_t *p, int64_t n)
{
    return ((int64_t(WINAPI *)(SB *, const uint16_t *, int64_t))SBV(sb, SB_XSPUTN))(sb, p, n);
}
static int sbw_sgetc(SB *sb) { return sbw_gnavail(sb) > 0 ? *(const uint16_t *)*sb->ignext : sbw_underflow(sb); }
static int sbw_snextc(SB *sb)
{
    int c = sbw_gnavail(sb) > 0 ? (--*sb->igcount, *(const uint16_t *)(*sb->ignext)++) : sbw_uflow(sb);
    return c == EOF_ ? EOF_ : sbw_sgetc(sb);
}

MSVCP_EXPORT_THROWING("?write@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEB_W_J@Z", void *,
                      msvcp_ostream_W_write, (void *os, const uint16_t *p, int64_t n))
{
    sentry_t se;
    osentry_begin(&se, os);
    if (se.ok && se.sb && n > 0 && sbw_xsputn(se.sb, p, n) != n)
        msvcp_ios_setstate(se.ios, IOS_BAD);
    osentry_end(&se, os);
    return os;
}

MSVCP_EXPORT_THROWING("?read@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z", void *,
                      msvcp_istream_W_read, (void *is, uint16_t *p, int64_t n))
{
    CHCOUNT(is) = 0;
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1) && n > 0) {
        int64_t got = sbw_xsgetn(se.sb, p, n);
        CHCOUNT(is) = got;
        if (got != n)
            state |= IOS_EOF | IOS_FAIL;
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return is;
}

API_ASM(msvcp140, "?gcount@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEBA_JXZ", int64_t, msvcp_istream_W_gcount,
        (const void *is))
{
    return CHCOUNT(is);
}

/* fpos<mbstate_t>: {streamoff; fpos_t; _Mbstatet} = 24 bytes, returned through a hidden pointer */
typedef struct {
    int64_t off;
    int64_t pos;
    int32_t state;
    int32_t pad;
} msvcp_fpos;
_Static_assert(sizeof(msvcp_fpos) == 24, "fpos<mbstate_t>");

static void sb_seekoff_fp(SB *sb, msvcp_fpos *ret, int64_t off, int dir, int mode)
{
    ((void(WINAPI *)(SB *, void *, int64_t, int, int))SBV(sb, SB_SEEKOFF))(sb, ret, off, dir, mode);
}
static void sb_seekpos_fp(SB *sb, msvcp_fpos *ret, const void *pos, int mode)
{
    ((void(WINAPI *)(SB *, void *, const void *, int))SBV(sb, SB_SEEKPOS))(sb, ret, pos, mode);
}

/* seekg/tellg: clear eofbit, run the sentry with noskip, then pubseekpos/pubseekoff(mode = in).
 * A returned offset of -1 is the failure marker the STL checks. */
static void *istream_seek_is(void *is, const void *pos, int64_t off, int dir, int by_pos)
{
    BI *ios = ios_of(is);
    msvcp_fpos fp = {-1, 0, 0, 0};
    ios_clear(ios, ios->base.mystate & ~IOS_EOF, 0);
    sentry_t se;
    int state = 0;
    if (isentry_begin(&se, is, 1)) {
        if (se.sb) {
            if (by_pos)
                sb_seekpos_fp(se.sb, &fp, pos, 1);
            else
                sb_seekoff_fp(se.sb, &fp, off, dir, 1);
        }
        if (fp.off == -1)
            state |= IOS_FAIL;
    }
    msvcp_ios_setstate(se.ios, state);
    isentry_end(&se);
    return is;
}

MSVCP_EXPORT_THROWING("?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@_JH@Z", void *,
                      msvcp_istream_seekg_off, (void *is, int64_t off, int dir))
{
    return istream_seek_is(is, NULL, off, dir, 0);
}

MSVCP_EXPORT_THROWING("?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",
                      void *, msvcp_istream_seekg_pos, (void *is, const void *pos))
{
    return istream_seek_is(is, pos, 0, 0, 1);
}

MSVCP_EXPORT_THROWING("?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z", void *,
                      msvcp_istream_W_seekg_off, (void *is, int64_t off, int dir))
{
    return istream_seek_is(is, NULL, off, dir, 0);
}

MSVCP_EXPORT_THROWING("?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",
                      void *, msvcp_istream_W_seekg_pos, (void *is, const void *pos))
{
    return istream_seek_is(is, pos, 0, 0, 1);
}

static void *istream_tell_is(void *ret, void *is)
{
    msvcp_fpos *fp = ret;
    memset(fp, 0, sizeof *fp);
    fp->off = -1;
    sentry_t se;
    if (isentry_begin(&se, is, 1)) {
        if (se.sb)
            sb_seekoff_fp(se.sb, fp, 0, 1 /*cur*/, 1 /*in*/);
    }
    isentry_end(&se);
    return ret;
}

MSVCP_EXPORT_THROWING("?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", void *,
                      msvcp_istream_tellg, (void *ret, void *is))
{
    return istream_tell_is(ret, is);
}

MSVCP_EXPORT_THROWING("?tellg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", void *,
                      msvcp_istream_W_tellg, (void *ret, void *is))
{
    return istream_tell_is(ret, is);
}

/* ---- std::_Fiopen: the std::filebuf open helper -------------------------------------------------------- */
/* ios_base::openmode bits (MSVC <ios>) */
enum {
    OM_IN = 0x01, OM_OUT = 0x02, OM_ATE = 0x04, OM_APP = 0x08, OM_TRUNC = 0x10, OM_BINARY = 0x20,
    OM_NOCREATE = 0x40, OM_NOREPLACE = 0x80
};

extern void *AWCDECL __aw_msvcrt__fsopen(const char *path, const char *mode, int shflag);
extern void *AWCDECL __aw_msvcrt__wfsopen(const WCHAR *path, const WCHAR *mode, int shflag);
extern int AWCDECL __aw_msvcrt_fseek(void *f, int32_t off, int whence);
extern int AWCDECL __aw_msvcrt_fclose(void *f);
extern int AWCDECL __aw_msvcrt__access(const char *path, int mode);
extern int AWCDECL __aw_msvcrt__waccess(const WCHAR *path, int mode);

/* the mode index table of <fstream>'s _Xfiopen, with the mode strings of _Xfsopen */
static void *fiopen_impl(const void *filename, int mode, int prot, int wide)
{
    static const char *const mods[20] = {"r",  "w",  "w",   "a",   "rb",  "wb",  "wb",   "ab",
                                         "r+", "w+", "a+",  "r+b", "w+b", "a+b", "wx",   "wx",
                                         "w+x", "wbx", "wbx", "w+bx"};
    static const int valid[20] = {
        OM_IN,
        OM_OUT,
        OM_OUT | OM_TRUNC,
        OM_OUT | OM_APP,
        OM_IN | OM_BINARY,
        OM_OUT | OM_BINARY,
        OM_OUT | OM_TRUNC | OM_BINARY,
        OM_OUT | OM_APP | OM_BINARY,
        OM_IN | OM_OUT,
        OM_IN | OM_OUT | OM_TRUNC,
        OM_IN | OM_OUT | OM_APP,
        OM_IN | OM_OUT | OM_BINARY,
        OM_IN | OM_OUT | OM_TRUNC | OM_BINARY,
        OM_IN | OM_OUT | OM_APP | OM_BINARY,
        OM_OUT | OM_NOREPLACE,
        OM_OUT | OM_TRUNC | OM_NOREPLACE,
        OM_OUT | OM_IN | OM_TRUNC | OM_NOREPLACE,
        OM_OUT | OM_BINARY | OM_NOREPLACE,
        OM_OUT | OM_BINARY | OM_TRUNC | OM_NOREPLACE,
        OM_OUT | OM_IN | OM_TRUNC | OM_BINARY | OM_NOREPLACE,
    };
    int at_end = (mode & OM_ATE) != 0;
    int noreplace = (mode & OM_NOREPLACE) != 0;
    if (mode & OM_NOCREATE)
        mode |= OM_IN;
    if (mode & OM_APP)
        mode |= OM_OUT;
    mode &= ~(OM_ATE | OM_NOCREATE);
    int n = -1;
    for (int i = 0; i < 20; i++)
        if (valid[i] == mode) {
            n = i;
            break;
        }
    if (n < 0) {
        errno = EINVAL;
        return NULL;
    }
    char m[8];
    snprintf(m, sizeof m, "%s", mods[n]);
    char *x = strchr(m, 'x'); /* our fopen has no exclusive-create mode; checked below instead */
    if (x)
        memmove(x, x + 1, strlen(x + 1) + 1);
    if (noreplace && (wide ? __aw_msvcrt__waccess((const WCHAR *)filename, 0) : __aw_msvcrt__access(filename, 0)) == 0) {
        errno = EEXIST;
        return NULL;
    }
    void *fp;
    if (wide) {
        WCHAR wm[8];
        for (int i = 0; i < 8; i++)
            wm[i] = (WCHAR)m[i];
        fp = __aw_msvcrt__wfsopen((const WCHAR *)filename, wm, prot);
    } else {
        fp = __aw_msvcrt__fsopen(filename, m, prot);
    }
    if (!fp)
        return NULL;
    if (at_end && __aw_msvcrt_fseek(fp, 0, 2) != 0) {
        __aw_msvcrt_fclose(fp);
        return NULL;
    }
    return fp;
}

API_ASM(msvcp140, "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", void *, msvcp_Fiopen, (const char *name, int mode, int prot))
{
    return fiopen_impl(name, mode, prot, 0);
}

API_ASM(msvcp140, "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", void *, msvcp_Fiopen_W, (const WCHAR *name, int mode, int prot))
{
    return fiopen_impl(name, mode, prot, 1);
}

/* TRANSITION, ABI: the unsigned short* spelling is another name for the wide form */
API_ASM(msvcp140, "?_Fiopen@std@@YAPEAU_iobuf@@PEBGHH@Z", void *, msvcp_Fiopen_U,
        (const uint16_t *name, int mode, int prot))
{
    return fiopen_impl(name, mode, prot, 1);
}
