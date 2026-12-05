/* anywin runtime - msvcp140: C++ exceptions thrown by the standard library (std::length_error,
 * out_of_range, bad_alloc, bad_function_call, system_error, ios_base::failure) and small helpers
 * (_Syserror_map, uncaught_exception, set_new_handler).
 *
 * The exceptions are real MSVC C++ exceptions: code 0xE06D7363 raised through RaiseException.
 *
 * x64: the parameters are (0x19930520, object, ThrowInfo, image base). The tables the language
 * handler reads (ThrowInfo, CatchableTypeArray, CatchableType, TypeDescriptor, class hierarchy and
 * complete object locator) hold 32-bit RVAs relative to an "image base" that is chosen at first use as
 * a page below every address the tables reference; the base travels in ExceptionInformation[3]
 * exactly like the base of a PE image does for MSVC-compiled throw sites.
 *
 * x86: the parameters are (0x19930520, object, ThrowInfo): three, no image base. The very same table
 * structures hold absolute pointers (the RVA type is a 32-bit integer, and 32 bits are a pointer
 * here), the complete object locator has signature 0 and no self pointer, and the copy constructor
 * and destructor the tables name are __thiscall.
 *
 * The x64 SEH walk of the runtime stops at frames that carry no PE unwind data, so these functions
 * cannot call RaiseException from a C frame of their own. Each throwing entry point is a small
 * assembly stub (MSVCP_THROWING) that calls the C implementation; the implementation only queues the
 * exception (msvcp_throw_later), and the stub then raises it once the implementation has returned
 * (x64: tail-jumping to RaiseException, so that the context captured there is the one of the PE code
 * that called the entry point; x86: see msvcp.h). Exception objects live in a per-thread ring of
 * slots because the language handler reads them after the stub is gone. */
#include "msvcp.h"

#define CXX_MAGIC 0x19930520u
#define MAXB 5

extern void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);

/* ---- object layouts ---------------------------------------------------------------------------- */
typedef struct {
    void **vptr;
    const char *what;
    char do_free;
} exc_obj; /* std::exception: vptr + __std_exception_data, 24 bytes (x86: 12) */

typedef struct {
    exc_obj e;
    int val;
    const void *cat;
} sys_obj; /* std::system_error: runtime_error + error_code, 40 bytes (x86: 20) */
_Static_assert(sizeof(exc_obj) == (AW_X86 ? 12 : 24), "std::exception layout");
_Static_assert(sizeof(sys_obj) == (AW_X86 ? 20 : 40), "std::system_error layout");

/* std::error_category: vptr + _Addr (uintptr_t); vtable: dtor, name, message, default_error_condition,
 * 2x equivalent */
typedef struct {
    void **vptr;
    uintptr_t addr;
} category_obj;

/* std::error_condition: { int _Myval; const error_category *_Mycat; } */
typedef struct {
    int val;
    const void *cat;
} errcond_obj;

/* ---- RTTI tables (MSVC layout: x64 32-bit RVAs, x86 absolute pointers) --------------------------- */
typedef struct {
    void *vft;
    void *spare;
    char name[40];
} td_t;
typedef struct {
    uint32_t sig, off, cdoff, ptd, pchd;
#if !AW_X86
    uint32_t pself;
#endif
} col_t; /* x86: signature 0, 5 dwords; x64: signature 1, pSelf */
typedef struct {
    uint32_t ptd, nbases;
    int32_t mdisp, pdisp, vdisp;
    uint32_t attr, pchd;
} bcd_t;
typedef struct {
    uint32_t sig, attr, nbases, pbca;
} chd_t;
typedef struct {
    uint32_t props, ptype;
    int32_t mdisp, pdisp, vdisp;
    int32_t size;
    uint32_t copy;
} ctype_t;
typedef struct {
    uint32_t n, rv[MAXB];
} cta_t;
typedef struct {
    uint32_t attrs, unwind, compat, cta;
} throwinfo_t;

typedef struct {
    td_t td;
    void *vt[3]; /* [0] = complete object locator, [1] = scalar deleting destructor, [2] = what (thiscall) */
    col_t col;
    chd_t chd;
    uint32_t bca[MAXB];
    bcd_t bcd[MAXB];
    ctype_t ct[MAXB];
    cta_t cta;
    throwinfo_t ti;
} cls_t;

static struct {
    void *tinfo_vt[2]; /* stand-in vftable of the type_info objects */
    cls_t c[MX_COUNT];
    category_obj generic, iostream;
    void *cat_vt[8]; /* [0] = locator slot, [1..6] = category vftable */
    uintptr_t base;
} blob __attribute__((aligned(16)));

static const struct {
    const char *name;
    int parent, size;
} clsdef[MX_COUNT] = {
#define SZ_EXC sizeof(exc_obj)
#define SZ_SYS sizeof(sys_obj)
    {".?AVexception@std@@", -1, SZ_EXC},
    {".?AVbad_alloc@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVlogic_error@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVlength_error@std@@", MX_LOGIC_ERROR, SZ_EXC},
    {".?AVout_of_range@std@@", MX_LOGIC_ERROR, SZ_EXC},
    {".?AVbad_function_call@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVruntime_error@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVsystem_error@std@@", MX_RUNTIME_ERROR, SZ_SYS},
    {".?AVfailure@ios_base@std@@", MX_SYSTEM_ERROR, SZ_SYS},
    {".?AVinvalid_argument@std@@", MX_LOGIC_ERROR, SZ_EXC},
    {".?AVbad_cast@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVbad_typeid@std@@", MX_EXCEPTION, SZ_EXC},
    {".?AVimproper_lock@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVinvalid_operation@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVoperation_timed_out@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVinvalid_link_target@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVmessage_not_found@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVbad_target@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVtask_canceled@Concurrency@@", MX_EXCEPTION, SZ_EXC},
    {".?AVinvalid_multiple_scheduling@Concurrency@@", MX_EXCEPTION, SZ_EXC},
};

/* ---- the exception classes' functions (vtable entries and ThrowInfo callbacks: __thiscall on x86) ---- */
static void *AW_THISCALL exc_dtor(void *p)
{
    exc_obj *e = p;
    if (e->do_free)
        free((void *)e->what);
    e->what = NULL;
    e->do_free = 0;
    return p;
}

static void *AW_THISCALL exc_sdd(void *p, unsigned flags)
{
    exc_dtor(p);
    if (flags & 1)
        free(p);
    return p;
}

static const char *AW_THISCALL exc_what(const void *p)
{
    const exc_obj *e = p;
    return e->what ? e->what : "Unknown exception";
}

static void exc_copy(void *dst, const void *src, int size, void **vptr)
{
    memcpy(dst, src, (size_t)size);
    exc_obj *d = dst;
    const exc_obj *s = src;
    d->vptr = vptr;
    if (s->do_free && s->what) {
        d->what = strdup(s->what);
        d->do_free = d->what != NULL;
    }
}

#define COPYFN(id, sz)                                                                                    \
    static void AW_THISCALL exc_copy_##id(void *d, const void *s) { exc_copy(d, s, sz, &blob.c[id].vt[1]); }
COPYFN(MX_EXCEPTION, SZ_EXC)
COPYFN(MX_BAD_ALLOC, SZ_EXC)
COPYFN(MX_LOGIC_ERROR, SZ_EXC)
COPYFN(MX_LENGTH_ERROR, SZ_EXC)
COPYFN(MX_OUT_OF_RANGE, SZ_EXC)
COPYFN(MX_BAD_FUNCTION_CALL, SZ_EXC)
COPYFN(MX_RUNTIME_ERROR, SZ_EXC)
COPYFN(MX_SYSTEM_ERROR, SZ_SYS)
COPYFN(MX_IOS_FAILURE, SZ_SYS)
COPYFN(MX_INVALID_ARGUMENT, SZ_EXC)
COPYFN(MX_BAD_CAST, SZ_EXC)
COPYFN(MX_BAD_TYPEID, SZ_EXC)
COPYFN(MX_CR_IMPROPER_LOCK, SZ_EXC)
COPYFN(MX_CR_INVALID_OPERATION, SZ_EXC)
COPYFN(MX_CR_OPERATION_TIMED_OUT, SZ_EXC)
COPYFN(MX_CR_INVALID_LINK_TARGET, SZ_EXC)
COPYFN(MX_CR_MESSAGE_NOT_FOUND, SZ_EXC)
COPYFN(MX_CR_BAD_TARGET, SZ_EXC)
COPYFN(MX_CR_TASK_CANCELED, SZ_EXC)
COPYFN(MX_CR_INVALID_MULTIPLE_SCHEDULING, SZ_EXC)
static void (*AW_THISCALL const copyfn[MX_COUNT])(void *, const void *) = {
    exc_copy_MX_EXCEPTION,      exc_copy_MX_BAD_ALLOC,     exc_copy_MX_LOGIC_ERROR,
    exc_copy_MX_LENGTH_ERROR,   exc_copy_MX_OUT_OF_RANGE,  exc_copy_MX_BAD_FUNCTION_CALL,
    exc_copy_MX_RUNTIME_ERROR,  exc_copy_MX_SYSTEM_ERROR,  exc_copy_MX_IOS_FAILURE,   exc_copy_MX_INVALID_ARGUMENT,
    exc_copy_MX_BAD_CAST,       exc_copy_MX_BAD_TYPEID,
    exc_copy_MX_CR_IMPROPER_LOCK, exc_copy_MX_CR_INVALID_OPERATION, exc_copy_MX_CR_OPERATION_TIMED_OUT,
    exc_copy_MX_CR_INVALID_LINK_TARGET, exc_copy_MX_CR_MESSAGE_NOT_FOUND, exc_copy_MX_CR_BAD_TARGET,
    exc_copy_MX_CR_TASK_CANCELED, exc_copy_MX_CR_INVALID_MULTIPLE_SCHEDULING};

/* ---- error categories (what an error_code of a system_error points at) --------------------------- */
static void *AW_THISCALL cat_dtor(void *p, unsigned flags) { (void)flags; return p; }

static const char *AW_THISCALL generic_name(const void *p)
{
    (void)p;
    return "generic";
}
static const char *AW_THISCALL iostream_name(const void *p)
{
    (void)p;
    return "iostream";
}

/* std::string: a 16-byte buffer or pointer, size (size_t), capacity (size_t): 32 bytes on x64, 24 on
 * x86; small when capacity < 16 */
typedef struct {
    union {
        char buf[16];
        char *ptr;
    } u;
    size_t size, res;
} string_obj;
_Static_assert(sizeof(string_obj) == (AW_X86 ? 24 : 32), "std::string layout");

static void make_string(void *out, const char *s)
{
    size_t n = strlen(s);
    string_obj *o = out;
    if (n < 16) {
        memcpy(o->u.buf, s, n + 1);
        o->size = n;
        o->res = 15;
    } else {
        char *b = malloc(n + 1);
        if (b)
            memcpy(b, s, n + 1);
        o->u.ptr = b;
        memset(o->u.buf + sizeof(char *), 0, 16 - sizeof(char *));
        o->size = n;
        o->res = n;
    }
}

/* message(int) returns a std::string through a hidden pointer that follows `this` */
static void *AW_THISCALL generic_message(const void *p, void *ret, int code)
{
    (void)p;
    make_string(ret, msvcp_syserror_msg(code));
    return ret;
}
static void *AW_THISCALL iostream_message(const void *p, void *ret, int code)
{
    (void)p;
    make_string(ret, code == 1 ? "iostream error" : "unknown error");
    return ret;
}
/* default_error_condition(int) -> error_condition {value, category}; equivalent(...) -> false */
static void *AW_THISCALL cat_default_cond(const void *p, void *ret, int code)
{
    errcond_obj *e = ret;
    e->val = code;
    e->cat = p;
    return ret;
}
static int AW_THISCALL cat_equiv(const void *p, int a, const void *b)
{
    (void)p, (void)a, (void)b;
    return 0;
}

/* ---- tables ------------------------------------------------------------------------------------- */
/* x64: an RVA from the base; x86: base is 0, so the address itself */
static uint32_t rva(const void *p) { return (uint32_t)((uintptr_t)p - blob.base); }

static int blob_state; /* 0 = unbuilt, 1 = building, 2 = ready */

static void blob_init(void)
{
    if (__atomic_load_n(&blob_state, __ATOMIC_ACQUIRE) == 2)
        return;
    int expect = 0;
    if (!__atomic_compare_exchange_n(&blob_state, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&blob_state, __ATOMIC_ACQUIRE) != 2)
            __builtin_ia32_pause();
        return;
    }
    /* x64: the base is a 4 KiB page at or below the table storage and every function it references;
     * x86: the tables hold absolute pointers (base 0) */
    uintptr_t lo = (uintptr_t)&blob, hi = (uintptr_t)&blob + sizeof blob;
    const void *fns[] = {exc_dtor, exc_sdd, exc_what, cat_dtor, generic_name, iostream_name, generic_message,
                         iostream_message, cat_default_cond, cat_equiv};
    for (size_t i = 0; i < sizeof fns / sizeof *fns; i++) {
        if ((uintptr_t)fns[i] < lo)
            lo = (uintptr_t)fns[i];
        if ((uintptr_t)fns[i] > hi)
            hi = (uintptr_t)fns[i];
    }
    for (int i = 0; i < MX_COUNT; i++) {
        if ((uintptr_t)copyfn[i] < lo)
            lo = (uintptr_t)copyfn[i];
        if ((uintptr_t)copyfn[i] > hi)
            hi = (uintptr_t)copyfn[i];
    }
    blob.base = AW_X86 ? 0 : lo & ~(uintptr_t)0xfff;
    if (!AW_X86 && hi - blob.base >= 0xffff0000ull)
        aw_fatal("msvcp140: runtime image too large for 32-bit RVAs");

    blob.tinfo_vt[0] = NULL;
    blob.tinfo_vt[1] = (void *)exc_dtor;
    for (int i = 0; i < MX_COUNT; i++) {
        cls_t *c = &blob.c[i];
        c->td.vft = &blob.tinfo_vt[0];
        snprintf(c->td.name, sizeof c->td.name, "%s", clsdef[i].name);
        c->vt[0] = &c->col;
        c->vt[1] = (void *)exc_sdd;
        c->vt[2] = (void *)exc_what;
        /* the chain self, parent, grandparent ... */
        int chain[MAXB], n = 0;
        for (int k = i; k >= 0; k = clsdef[k].parent)
            chain[n++] = k;
        c->col.sig = AW_X86 ? 0 : 1;
        c->col.off = 0;
        c->col.cdoff = 0;
        c->col.ptd = rva(&c->td);
        c->col.pchd = rva(&c->chd);
#if !AW_X86
        c->col.pself = rva(&c->col);
#endif
        c->chd.sig = 0;
        c->chd.attr = 0;
        c->chd.nbases = (uint32_t)n;
        c->chd.pbca = rva(c->bca);
        c->cta.n = (uint32_t)n;
        for (int k = 0; k < n; k++) {
            cls_t *b = &blob.c[chain[k]];
            bcd_t *d = &c->bcd[k];
            d->ptd = rva(&b->td);
            d->nbases = (uint32_t)(n - 1 - k);
            d->mdisp = 0;
            d->pdisp = -1;
            d->vdisp = 0;
            d->attr = 0;
            d->pchd = rva(&c->chd);
            c->bca[k] = rva(d);
            ctype_t *t = &c->ct[k];
            t->props = 0;
            t->ptype = rva(&b->td);
            t->mdisp = 0;
            t->pdisp = -1;
            t->vdisp = 0;
            t->size = clsdef[chain[k]].size;
            t->copy = rva((const void *)copyfn[chain[k]]);
            c->cta.rv[k] = rva(t);
        }
        c->ti.attrs = 0;
        c->ti.unwind = rva((const void *)exc_dtor);
        c->ti.compat = 0;
        c->ti.cta = rva(&c->cta);
    }
    /* error categories: a vftable with a locator slot in front, like every MSVC class */
    blob.cat_vt[0] = NULL;
    blob.cat_vt[1] = (void *)cat_dtor;
    blob.cat_vt[2] = (void *)generic_name;
    blob.cat_vt[3] = (void *)generic_message;
    blob.cat_vt[4] = (void *)cat_default_cond;
    blob.cat_vt[5] = (void *)cat_equiv;
    blob.cat_vt[6] = (void *)cat_equiv;
    blob.generic.vptr = &blob.cat_vt[1];
    blob.generic.addr = ~(uintptr_t)0;
    /* the iostream category shares the layout but needs its own name/message */
    static void *iostream_vt[8];
    memcpy(iostream_vt, blob.cat_vt, sizeof iostream_vt);
    iostream_vt[2] = (void *)iostream_name;
    iostream_vt[3] = (void *)iostream_message;
    blob.iostream.vptr = &iostream_vt[1];
    blob.iostream.addr = ~(uintptr_t)0 - 1;
    __atomic_store_n(&blob_state, 2, __ATOMIC_RELEASE);
}

void *const *msvcp_exc_vtable(int cls)
{
    blob_init();
    return (void *const *)&blob.c[cls].vt[1];
}

/* ---- queued exceptions ----------------------------------------------------------------------------- */
static __thread sys_obj ring[16];
static __thread unsigned ring_pos;
static __thread ULONG_PTR pend_args[4]; /* RaiseException's parameters: 4 on x64, 3 (no base) on x86 */
__thread int msvcp_pend_flag; /* read by the MSVCP_THROWING stubs */
#define pend_flag msvcp_pend_flag

extern void cxx_throw_counted(void); /* cxx_except.c: std::uncaught_exceptions */
void *WINAPI msvcp_pending_take(void)
{
    if (!pend_flag)
        return NULL;
    pend_flag = 0;
    cxx_throw_counted(); /* raised by the stub that called this */
    return pend_args;
}

void msvcp_pend_save(msvcp_pend_save_t *s)
{
    s->flag = pend_flag;
    if (pend_flag) {
        memcpy(s->args, pend_args, sizeof s->args);
        pend_flag = 0;
    }
}

void msvcp_pend_restore(const msvcp_pend_save_t *s)
{
    if (!s->flag)
        return;
    memcpy(pend_args, s->args, sizeof pend_args);
    pend_flag = 1;
}

/* code: errc value of a system_error (generic category); for ios_base::failure the iostream
 * category (io_errc::stream = 1) is used */
void msvcp_throw_later(int cls, const char *msg, int code)
{
    if (pend_flag)
        return;
    blob_init();
    if (cls < 0) { /* `throw;`: the language handler re-raises the exception being handled */
        pend_args[0] = CXX_MAGIC;
        pend_args[1] = pend_args[2] = 0;
        pend_args[3] = blob.base;
        pend_flag = 1;
        return;
    }
    sys_obj *o = &ring[ring_pos++ & 15];
    exc_dtor(o); /* a reused slot: release the message of the exception it held */
    memset(o, 0, sizeof *o);
    o->e.vptr = &blob.c[cls].vt[1];
    if (cls == MX_BAD_ALLOC || cls == MX_BAD_FUNCTION_CALL) {
        o->e.what = cls == MX_BAD_ALLOC ? "bad allocation" : "bad function call";
    } else if (cls == MX_SYSTEM_ERROR || cls == MX_IOS_FAILURE) {
        const char *cm = cls == MX_IOS_FAILURE ? "iostream error" : msvcp_syserror_msg(code);
        char *s;
        if (msg && *msg) {
            size_t n = strlen(msg) + 2 + strlen(cm) + 1;
            s = malloc(n);
            if (s)
                snprintf(s, n, "%s: %s", msg, cm);
        } else {
            s = strdup(cm);
        }
        o->e.what = s;
        o->e.do_free = s != NULL;
        o->val = cls == MX_IOS_FAILURE ? 1 : code;
        o->cat = cls == MX_IOS_FAILURE ? (const void *)&blob.iostream : (const void *)&blob.generic;
    } else {
        char *s = msg ? strdup(msg) : NULL;
        o->e.what = s;
        o->e.do_free = s != NULL;
    }
    pend_args[0] = CXX_MAGIC;
    pend_args[1] = (ULONG_PTR)o;
    pend_args[2] = (ULONG_PTR)&blob.c[cls].ti;
    pend_args[3] = blob.base;
    pend_flag = 1;
}

/* ---- error messages ------------------------------------------------------------------------------- */
static const struct {
    int code;
    const char *msg;
} errtab[] = {
    {0, "success"}, {102, "address family not supported"}, {100, "address in use"},
    {101, "address not available"}, {113, "already connected"}, {7, "argument list too long"},
    {33, "argument out of domain"}, {14, "bad address"}, {9, "bad file descriptor"}, {104, "bad message"},
    {32, "broken pipe"}, {106, "connection aborted"}, {103, "connection already in progress"},
    {107, "connection refused"}, {108, "connection reset"}, {18, "cross device link"},
    {109, "destination address required"}, {16, "device or resource busy"}, {41, "directory not empty"},
    {8, "executable format error"}, {17, "file exists"}, {27, "file too large"}, {38, "filename too long"},
    {40, "function not supported"}, {110, "host unreachable"}, {111, "identifier removed"},
    {42, "illegal byte sequence"}, {25, "inappropriate io control operation"}, {4, "interrupted"},
    {22, "invalid argument"}, {29, "invalid seek"}, {5, "io error"}, {21, "is a directory"},
    {115, "message size"}, {116, "network down"}, {117, "network reset"}, {118, "network unreachable"},
    {119, "no buffer space"}, {10, "no child process"}, {121, "no link"}, {39, "no lock available"},
    {120, "no message available"}, {122, "no message"}, {123, "no protocol option"},
    {28, "no space on device"}, {124, "no stream resources"}, {6, "no such device or address"},
    {19, "no such device"}, {2, "no such file or directory"}, {3, "no such process"}, {20, "not a directory"},
    {128, "not a socket"}, {125, "not a stream"}, {126, "not connected"}, {12, "not enough memory"},
    {129, "not supported"}, {105, "operation canceled"}, {112, "operation in progress"},
    {1, "operation not permitted"}, {130, "operation not supported"}, {140, "operation would block"},
    {133, "owner dead"}, {13, "permission denied"}, {134, "protocol error"}, {135, "protocol not supported"},
    {30, "read only file system"}, {36, "resource deadlock would occur"},
    {11, "resource unavailable try again"}, {34, "result out of range"}, {127, "state not recoverable"},
    {137, "stream timeout"}, {139, "text file busy"}, {138, "timed out"},
    {23, "too many files open in system"}, {24, "too many files open"}, {31, "too many links"},
    {114, "too many symbolic link levels"}, {132, "value too large"}, {136, "wrong protocol type"},
};

const char *msvcp_syserror_msg(int code)
{
    for (size_t i = 0; i < sizeof errtab / sizeof *errtab; i++)
        if (errtab[i].code == code)
            return errtab[i].msg;
    return "unknown error";
}

MSVCP_FN("?_Syserror_map@std@@YAPEBDH@Z",
         "?_Syserror_map@std@@YAPBDH@Z",
         const char *, msvcp_Syserror_map, (int code))
{
    return msvcp_syserror_msg(code);
}

/* ---- std::_X* and _Throw_* ---------------------------------------------------------------------------- */
MSVCP_FN_THROWING("?_Xbad_alloc@std@@YAXXZ", "?_Xbad_alloc@std@@YAXXZ", void, msvcp_Xbad_alloc, (void))
{
    msvcp_throw_later(MX_BAD_ALLOC, NULL, 0);
}

MSVCP_FN_THROWING("?_Xbad_function_call@std@@YAXXZ",
                  "?_Xbad_function_call@std@@YAXXZ",
                  void, msvcp_Xbad_function_call, (void))
{
    msvcp_throw_later(MX_BAD_FUNCTION_CALL, NULL, 0);
}

MSVCP_FN_THROWING("?_Xinvalid_argument@std@@YAXPEBD@Z",
                  "?_Xinvalid_argument@std@@YAXPBD@Z",
                  void, msvcp_Xinvalid_argument, (const char *msg))
{
    msvcp_throw_later(MX_INVALID_ARGUMENT, msg, 0);
}

MSVCP_FN_THROWING("?_Xlength_error@std@@YAXPEBD@Z",
                  "?_Xlength_error@std@@YAXPBD@Z",
                  void, msvcp_Xlength_error, (const char *msg))
{
    msvcp_throw_later(MX_LENGTH_ERROR, msg, 0);
}

MSVCP_FN_THROWING("?_Xout_of_range@std@@YAXPEBD@Z",
                  "?_Xout_of_range@std@@YAXPBD@Z",
                  void, msvcp_Xout_of_range, (const char *msg))
{
    msvcp_throw_later(MX_OUT_OF_RANGE, msg, 0);
}

/* _Throw_Cpp_error(code): system_error(errc, generic_category(), message), code indexes the tables
 * of <xthreads.h> (device_or_resource_busy, invalid_argument, no_such_process, not_enough_memory,
 * operation_not_permitted, resource_deadlock_would_occur, resource_unavailable_try_again) */
static void throw_cpp_error(int code)
{
    static const char *const msgs[7] = {"device or resource busy", "invalid argument", "no such process",
                                        "not enough memory", "operation not permitted",
                                        "resource deadlock would occur", "resource unavailable try again"};
    static const int codes[7] = {16, 22, 3, 12, 1, 36, 11};
    if (code < 0 || code > 6)
        code = 1;
    msvcp_throw_later(MX_SYSTEM_ERROR, msgs[code], codes[code]);
}

MSVCP_FN_THROWING("?_Throw_Cpp_error@std@@YAXH@Z",
                  "?_Throw_Cpp_error@std@@YAXH@Z",
                  void, msvcp_Throw_Cpp_error, (int code))
{
    throw_cpp_error(code);
}

/* _Throw_C_error(_Thrd_result): nomem/timedout -> try again, busy -> busy, error -> invalid argument */
MSVCP_FN_THROWING("?_Throw_C_error@std@@YAXH@Z",
                  "?_Throw_C_error@std@@YAXH@Z",
                  void, msvcp_Throw_C_error, (int code))
{
    switch (code) {
    case 1:
    case 2:
        throw_cpp_error(6);
        break;
    case 3:
        throw_cpp_error(0);
        break;
    case 4:
        throw_cpp_error(1);
        break;
    default:
        abort();
    }
}

/* ---- uncaught_exception, set_new_handler --------------------------------------------------------------- */
extern int AWCDECL __aw_msvcrt___uncaught_exceptions(void);
typedef void(AWCDECL *new_handler_t)(void);
typedef int(AWCDECL *crt_new_handler_t)(size_t);
extern crt_new_handler_t AWCDECL __aw_msvcrt__set_new_handler(crt_new_handler_t fn);

MSVCP_FN("?uncaught_exception@std@@YA_NXZ",
         "?uncaught_exception@std@@YA_NXZ",
         BYTE, msvcp_uncaught_exception, (void))
{
    return __aw_msvcrt___uncaught_exceptions() > 0;
}

/* std::set_new_handler: like MSVC's msvcp140, the std handler is called through the CRT's new
 * handler (_callnewh, used by operator new), which retries the allocation after it returns */
static new_handler_t new_handler;
static int AWCDECL new_handler_bridge(size_t size)
{
    (void)size;
    new_handler_t h = __atomic_load_n(&new_handler, __ATOMIC_ACQUIRE);
    if (!h)
        return 0;
    h();
    return 1;
}

MSVCP_FN("?set_new_handler@std@@YAP6AXXZP6AXXZ@Z",
         "?set_new_handler@std@@YAP6AXXZP6AXXZ@Z",
         new_handler_t, msvcp_set_new_handler, (new_handler_t h))
{
    new_handler_t old = __atomic_exchange_n(&new_handler, h, __ATOMIC_ACQ_REL);
    __aw_msvcrt__set_new_handler(h ? new_handler_bridge : NULL);
    return old;
}
