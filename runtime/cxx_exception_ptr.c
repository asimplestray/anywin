/* anywin runtime - std::exception_ptr (msvcp140's __ExceptionPtr* functions), x86-64 and x86.
 *
 * std::current_exception, std::rethrow_exception, std::make_exception_ptr and the futures of
 * <future> call these. The program sees an exception_ptr as two pointers it never looks into
 * (MSVC's is a shared_ptr<const EXCEPTION_RECORD>); here the first points at a reference-counted
 * block: a copy of the exception record whose object is a heap copy of the thrown object, owned by
 * the block. Rethrowing raises a fresh copy, so the catch that ends it never touches the block's.
 * A structured (non C++) exception keeps its record only. */
#include "cxx_eh.h"
#include "modules.h"

extern void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);

typedef struct {
    long ref;
    cxx_exception_record rec;
} xp_block;

typedef struct {
    xp_block *blk;
    void *spare;
} exception_ptr;

static void xp_release(xp_block *b)
{
    if (!b || __atomic_sub_fetch(&b->ref, 1, __ATOMIC_ACQ_REL))
        return;
    if (cxx_is_cxx_exception(&b->rec)) {
        cxx_thrown t;
        cxx_thrown_of(&b->rec, &t);
        void *obj = t.object;
        cxx_destroy_object(&t);
        free(obj);
    }
    free(b);
}

static xp_block *xp_retain(xp_block *b)
{
    if (b)
        __atomic_add_fetch(&b->ref, 1, __ATOMIC_RELAXED);
    return b;
}

/* a block for the record: the thrown object of a C++ exception is copied */
static xp_block *xp_new(const cxx_exception_record *rec)
{
    xp_block *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->ref = 1;
    b->rec = *rec;
    b->rec.ExceptionFlags &= ~(EXC_UNWIND_MASK | EXC_TARGET_UNWIND);
    b->rec.ExceptionRecord = NULL;
    if (cxx_is_cxx_exception(rec)) {
        cxx_thrown t;
        cxx_thrown_of(rec, &t);
        void *p = cxx_copy_object(&t);
        if (t.object && !p) {
            free(b);
            return NULL;
        }
        b->rec.ExceptionInformation[1] = (ULONG_PTR)p;
    }
    return b;
}

#if AW_X86
#define XPN(x64, x86) x86
#else
#define XPN(x64, x86) x64
#endif
/* free functions of msvcp140: cdecl on x86 */
#define XP_API(x64name, x86name, ret, cname, args)                                                       \
    ret AWCDECL cname args;                                                                               \
    AW_EXPORT_ASM(msvcp140, XPN(x64name, x86name), cname);                                                \
    ret AWCDECL cname args

XP_API("?__ExceptionPtrCreate@@YAXPEAX@Z", "?__ExceptionPtrCreate@@YAXPAX@Z", void, aw_xp_create,
       (exception_ptr * p))
{
    p->blk = NULL;
    p->spare = NULL;
}

XP_API("?__ExceptionPtrDestroy@@YAXPEAX@Z", "?__ExceptionPtrDestroy@@YAXPAX@Z", void, aw_xp_destroy,
       (exception_ptr * p))
{
    xp_release(p->blk);
    p->blk = NULL;
}

XP_API("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", "?__ExceptionPtrCopy@@YAXPAXPBX@Z", void, aw_xp_copy,
       (exception_ptr * p, const exception_ptr *from))
{
    p->blk = xp_retain(from->blk);
    p->spare = NULL;
}

XP_API("?__ExceptionPtrAssign@@YAXPEAXPEBX@Z", "?__ExceptionPtrAssign@@YAXPAXPBX@Z", void, aw_xp_assign,
       (exception_ptr * p, const exception_ptr *from))
{
    xp_block *old = p->blk;
    p->blk = xp_retain(from->blk);
    xp_release(old);
}

XP_API("?__ExceptionPtrSwap@@YAXPEAX0@Z", "?__ExceptionPtrSwap@@YAXPAX0@Z", void, aw_xp_swap,
       (exception_ptr * a, exception_ptr *b))
{
    exception_ptr t = *a;
    *a = *b;
    *b = t;
}

XP_API("?__ExceptionPtrCompare@@YA_NPEBX0@Z", "?__ExceptionPtrCompare@@YA_NPBX0@Z", BYTE, aw_xp_compare,
       (const exception_ptr *a, const exception_ptr *b))
{
    return a->blk == b->blk;
}

XP_API("?__ExceptionPtrToBool@@YA_NPEBX@Z", "?__ExceptionPtrToBool@@YA_NPBX@Z", BYTE, aw_xp_to_bool,
       (const exception_ptr *p))
{
    return p->blk != NULL;
}

/* std::current_exception(): the exception of the innermost running catch block */
XP_API("?__ExceptionPtrCurrentException@@YAXPEAX@Z", "?__ExceptionPtrCurrentException@@YAXPAX@Z", void,
       aw_xp_current, (exception_ptr * p))
{
    const cxx_exception_record *cur = cxx_rethrow_record();
    p->blk = cur ? xp_new(cur) : NULL;
    p->spare = NULL;
}

/* std::make_exception_ptr(e): object and ThrowInfo of a throw of e */
XP_API("?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z", "?__ExceptionPtrCopyException@@YAXPAXPBX1@Z", void,
       aw_xp_copy_exception, (exception_ptr * p, const void *obj, const void *ti))
{
    cxx_exception_record rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = CXX_EXCEPTION;
    rec.ExceptionFlags = EXC_NONCONTINUABLE;
    rec.NumberParameters = CXX_NPARAMS;
    rec.ExceptionInformation[0] = CXX_MAGIC_VC6;
    rec.ExceptionInformation[1] = (ULONG_PTR)obj;
    rec.ExceptionInformation[2] = (ULONG_PTR)ti;
#if !AW_X86
    int mi = aw_mod_find_addr((uint64_t)(uintptr_t)ti);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    rec.ExceptionInformation[3] = m ? (ULONG_PTR)m->base : 0;
#endif
    p->blk = xp_new(&rec);
    p->spare = NULL;
}

/* ---- rethrowing ------------------------------------------------------------------------------- */
/* the RaiseException arguments of a rethrow: the block's record with a fresh copy of the object */
typedef struct {
    DWORD code, flags, nargs, pad;
    ULONG_PTR args[15];
} raise_args;
static __thread raise_args rargs;

raise_args *WINAPI aw_xp_rethrow_args(const exception_ptr *p, int release) __attribute__((used));
raise_args *WINAPI aw_xp_rethrow_args(const exception_ptr *p, int release)
{
    xp_block *b = p ? p->blk : NULL;
    if (!b) {
        aw_log("std::rethrow_exception of a null exception_ptr");
        cxx_terminate();
    }
    rargs.code = b->rec.ExceptionCode;
    rargs.flags = b->rec.ExceptionFlags & EXC_NONCONTINUABLE;
    rargs.nargs = b->rec.NumberParameters > 15 ? 15 : b->rec.NumberParameters;
    memcpy(rargs.args, b->rec.ExceptionInformation, sizeof rargs.args);
    if (cxx_is_cxx_exception(&b->rec)) {
        cxx_thrown t;
        cxx_thrown_of(&b->rec, &t);
        void *copy = cxx_copy_object(&t);
        if (t.object && (!copy || !cxx_own_heap_object(copy))) {
            free(copy);
            aw_log("std::rethrow_exception: cannot copy the exception object");
            cxx_terminate();
        }
        rargs.args[1] = (ULONG_PTR)copy;
        cxx_throw_counted();
    }
    if (release) /* a by-value exception_ptr parameter: the callee destroys it (MSVC ABI) */
        xp_release(b);
    return &rargs;
}

#if AW_X86
XP_API("?__ExceptionPtrRethrow@@YAXPEBX@Z", "?__ExceptionPtrRethrow@@YAXPBX@Z", void, aw_xp_rethrow,
       (const exception_ptr *p))
{
    raise_args *a = aw_xp_rethrow_args(p, 0);
    __aw_kernel32_RaiseException(a->code, a->flags, a->nargs, a->args);
}

/* _Rethrow_future_exception(exception_ptr): by value, on the stack */
XP_API("?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z", "?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z",
       void, aw_xp_rethrow_future, (exception_ptr p))
{
    raise_args *a = aw_xp_rethrow_args(&p, 1);
    __aw_kernel32_RaiseException(a->code, a->flags, a->nargs, a->args);
}
#else
/* x64: raised from a stub, so the SEH walk starts in the PE caller (see _CxxThrowException) */
#define XP_RETHROW_STUB(sym, release)                                                                    \
    ".text\n\t.p2align 4\n.globl " sym "\n" sym ":\n"                                                     \
    "\tsub $0x28, %rsp\n"                                                                                 \
    "\tmov $" #release ", %edx\n"                                                                         \
    "\tcall aw_xp_rethrow_args\n"                                                                         \
    "\tadd $0x28, %rsp\n"                                                                                 \
    "\tmov %rax, %r11\n"                                                                                  \
    "\tmov 0(%r11), %ecx\n"                                                                               \
    "\tmov 4(%r11), %edx\n"                                                                               \
    "\tmov 8(%r11), %r8d\n"                                                                               \
    "\tlea 16(%r11), %r9\n"                                                                               \
    "\tjmp __aw_kernel32_RaiseException\n"
__asm__(XP_RETHROW_STUB("aw_xp_rethrow", 0) XP_RETHROW_STUB("aw_xp_rethrow_future", 1));
void WINAPI aw_xp_rethrow(const exception_ptr *p);
void WINAPI aw_xp_rethrow_future(exception_ptr *p); /* by value: the caller passes its address */
AW_EXPORT_ASM(msvcp140, "?__ExceptionPtrRethrow@@YAXPEBX@Z", aw_xp_rethrow);
AW_EXPORT_ASM(msvcp140, "?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z", aw_xp_rethrow_future);
#endif

/* std::uncaught_exceptions() */
XP_API("?uncaught_exceptions@std@@YAHXZ", "?uncaught_exceptions@std@@YAHXZ", int, aw_std_uncaught_exceptions, (void))
{
    extern int AWCDECL __aw_msvcrt___uncaught_exceptions(void);
    return __aw_msvcrt___uncaught_exceptions();
}

/* msvcr110 (namespace msvcrt) exports the same functions: a second name for each (the aliases must be
 * made where the functions are defined; the rethrow stub is the one that raises from the caller's frame) */
#define AW_XP_CRT(n64, n86, cname, id)                                                                   \
    __asm__(".globl \"__aw_msvcrt_" XPN(n64, n86) "\"\n\t.set \"__aw_msvcrt_" XPN(n64, n86) "\", " #cname "\n"); \
    static const struct aw_export __aw_exp_crt_##id                                                      \
        __attribute__((used, section("aw_exports"), aligned(sizeof(void *)))) = {"msvcrt", XPN(n64, n86), (void *)&cname}
AW_XP_CRT("?__ExceptionPtrCreate@@YAXPEAX@Z", "?__ExceptionPtrCreate@@YAXPAX@Z", aw_xp_create, create);
AW_XP_CRT("?__ExceptionPtrDestroy@@YAXPEAX@Z", "?__ExceptionPtrDestroy@@YAXPAX@Z", aw_xp_destroy, destroy);
AW_XP_CRT("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", "?__ExceptionPtrCopy@@YAXPAXPBX@Z", aw_xp_copy, copy);
AW_XP_CRT("?__ExceptionPtrAssign@@YAXPEAXPEBX@Z", "?__ExceptionPtrAssign@@YAXPAXPBX@Z", aw_xp_assign, assign);
AW_XP_CRT("?__ExceptionPtrSwap@@YAXPEAX0@Z", "?__ExceptionPtrSwap@@YAXPAX0@Z", aw_xp_swap, swap);
AW_XP_CRT("?__ExceptionPtrCompare@@YA_NPEBX0@Z", "?__ExceptionPtrCompare@@YA_NPBX0@Z", aw_xp_compare, compare);
AW_XP_CRT("?__ExceptionPtrToBool@@YA_NPEBX@Z", "?__ExceptionPtrToBool@@YA_NPBX@Z", aw_xp_to_bool, to_bool);
AW_XP_CRT("?__ExceptionPtrCurrentException@@YAXPEAX@Z", "?__ExceptionPtrCurrentException@@YAXPAX@Z", aw_xp_current,
          current);
AW_XP_CRT("?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z", "?__ExceptionPtrCopyException@@YAXPAXPBX1@Z",
          aw_xp_copy_exception, copy_exception);
AW_XP_CRT("?__ExceptionPtrRethrow@@YAXPEBX@Z", "?__ExceptionPtrRethrow@@YAXPBX@Z", aw_xp_rethrow, rethrow);
