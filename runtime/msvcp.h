/* anywin runtime - msvcp140 (MSVC C++ standard library, x64 and x86) internal header.
 *
 * Object layouts follow the MSVC STL of Visual Studio 2015-2022 (github.com/microsoft/STL,
 * stl/inc/xiosbase, ios, streambuf, istream, ostream), because the program's inlined header code
 * touches the fields directly. Only char-based (narrow) streams are provided.
 *
 *                x64   x86
 *   ios_base      72    56  vptr, _Stdstr (size_t), _Mystate, _Except, _Fmtfl, _Prec, _Wide (streamsize =
 *                           long long, 8-aligned on x86 too), _Arr, _Calls, _Ploc. On x86 the fields
 *                           start at +8 (the vfptr is padded to the class alignment, see below)
 *   basic_ios     96    72  ios_base, _Mystrbuf, _Tiestr, _Fillch
 *   streambuf    104    56  vptr, six buffer pointers reached through indirection pointers, _Plocale
 *   istream      vbptr, _Chcount, [virtual basic_ios]
 *   ostream      vbptr, [virtual basic_ios]
 *   iostream     istream part (vbptr, _Chcount), ostream part (vbptr), [virtual basic_ios]
 *
 * x86 (libanywin32.o): member functions are __thiscall (this in ecx, callee pops), free functions and the
 * C functions of the library (_Mtx_*, _Cnd_*, _Thrd_*) are __cdecl, and every export has its x86
 * decorated name (`QAE` for `QEAA`, no `E` pointer markers, `I` for size_t): each export gives both
 * names, MN(x64, x86) picks the one of the build. tools/x86/check_cxx_names.py checks the x86 names
 * against the export tables of real 32-bit DLLs.
 */
#ifndef AW_MSVCP_H
#define AW_MSVCP_H
#include "aw.h"

/* ---- stream state / format flags ------------------------------------------------------------- */
enum { IOS_GOOD = 0, IOS_EOF = 1, IOS_FAIL = 2, IOS_BAD = 4, IOS_STATMASK = 0x17 };
enum {
    FMT_SKIPWS = 0x1, FMT_UNITBUF = 0x2, FMT_UPPERCASE = 0x4, FMT_SHOWBASE = 0x8, FMT_SHOWPOINT = 0x10,
    FMT_SHOWPOS = 0x20, FMT_LEFT = 0x40, FMT_RIGHT = 0x80, FMT_INTERNAL = 0x100, FMT_DEC = 0x200,
    FMT_OCT = 0x400, FMT_HEX = 0x800, FMT_SCIENTIFIC = 0x1000, FMT_FIXED = 0x2000, FMT_BOOLALPHA = 0x4000,
    FMT_ADJUSTFIELD = 0x1c0, FMT_BASEFIELD = 0xe00, FMT_FLOATFIELD = 0x3000
};

typedef struct msvcp_streambuf msvcp_streambuf;

typedef struct {
    void **vptr;
#if AW_X86
    /* the MS ABI injects the vfptr in front of the fields and pushes them back by the pointer size
     * rounded up to the class alignment, which is 8 here (streamsize): the fields start at +8, as
     * clang's Microsoft record layout builder has it */
    uint32_t vptr_pad;
#endif
    size_t stdstr;
    int mystate, except, fmtfl;
    LONGLONG prec, wide; /* streamsize, 8-aligned (also on x86) */
    void *arr, *calls, *ploc;
} msvcp_ios_base; /* 72 (x64), 56 (x86) */

typedef struct {
    msvcp_ios_base base;
    msvcp_streambuf *strbuf;
    void *tie; /* basic_ostream* (the ostream subobject) */
    char fillch;
} msvcp_basic_ios; /* 96 (x64), 72 (x86) */

struct msvcp_streambuf {
    void **vptr;
    char *gfirst, *pfirst, **igfirst, **ipfirst;
    char *gnext, *pnext, **ignext, **ipnext;
    int gcount, pcount;
    int *igcount, *ipcount;
    void *plocale;
}; /* 104 (x64), 56 (x86) */

_Static_assert(sizeof(msvcp_ios_base) == (AW_X86 ? 56 : 72), "ios_base layout");
_Static_assert(offsetof(msvcp_ios_base, stdstr) == 8, "ios_base::_Stdstr");
_Static_assert(offsetof(msvcp_ios_base, mystate) == (AW_X86 ? 12 : 16), "ios_base::_Mystate");
_Static_assert(offsetof(msvcp_ios_base, fmtfl) == (AW_X86 ? 20 : 24), "ios_base::_Fmtfl");
_Static_assert(offsetof(msvcp_ios_base, prec) == (AW_X86 ? 24 : 32), "ios_base::_Prec");
_Static_assert(offsetof(msvcp_ios_base, ploc) == (AW_X86 ? 48 : 64), "ios_base::_Ploc");
_Static_assert(sizeof(msvcp_basic_ios) == (AW_X86 ? 72 : 96), "basic_ios layout");
_Static_assert(sizeof(msvcp_streambuf) == (AW_X86 ? 56 : 104), "basic_streambuf layout");
_Static_assert(offsetof(msvcp_basic_ios, strbuf) == (AW_X86 ? 56 : 72), "basic_ios::_Mystrbuf");
_Static_assert(offsetof(msvcp_basic_ios, fillch) == (AW_X86 ? 64 : 88), "basic_ios::_Fillch");
_Static_assert(offsetof(msvcp_streambuf, plocale) == (AW_X86 ? 52 : 96), "basic_streambuf::_Plocale");

/* virtual slots of basic_streambuf */
enum {
    SB_DTOR, SB_LOCK, SB_UNLOCK, SB_OVERFLOW, SB_PBACKFAIL, SB_SHOWMANYC, SB_UNDERFLOW, SB_UFLOW, SB_XSGETN,
    SB_XSPUTN, SB_SEEKOFF, SB_SEEKPOS, SB_SETBUF, SB_SYNC, SB_IMBUE, SB_NSLOTS
};

/* ---- C++ exceptions (msvcp_exc.c) -------------------------------------------------------------- */
enum {
    MX_EXCEPTION, MX_BAD_ALLOC, MX_LOGIC_ERROR, MX_LENGTH_ERROR, MX_OUT_OF_RANGE, MX_BAD_FUNCTION_CALL,
    MX_RUNTIME_ERROR, MX_SYSTEM_ERROR, MX_IOS_FAILURE, MX_INVALID_ARGUMENT, MX_BAD_CAST, MX_BAD_TYPEID,
    /* Concurrency Runtime exceptions (msvcrt_concrt.c): each derives directly from std::exception */
    MX_CR_IMPROPER_LOCK, MX_CR_INVALID_OPERATION, MX_CR_OPERATION_TIMED_OUT, MX_CR_INVALID_LINK_TARGET,
    MX_CR_MESSAGE_NOT_FOUND, MX_CR_BAD_TARGET, MX_CR_TASK_CANCELED, MX_CR_INVALID_MULTIPLE_SCHEDULING,
    MX_COUNT
};
/* The vftable (scalar deleting destructor, what; complete object locator in front) of class `cls`:
 * for constructors exported by the runtime, so objects they build have real RTTI. */
void *const *msvcp_exc_vtable(int cls);

/* Queues a C++ exception of class `cls` (message `msg`, error value `code` for system_error) on this
 * thread. It is raised when the exported entry point that is running returns to its stub (see
 * MSVCP_THROWING): the exception is raised from the stub, once the C implementation has finished and
 * released what it held. The first queued exception of a call wins. */
#define MX_RETHROW (-1) /* msvcp_throw_later(MX_RETHROW, ...) is `throw;` */
void msvcp_throw_later(int cls, const char *msg, int code);
const char *msvcp_syserror_msg(int errc_value);
void *WINAPI msvcp_pending_take(void);
/* Set while an exception is queued on this thread; read directly by the MSVCP_THROWING stubs. */
extern __thread int msvcp_pend_flag;
/* Saves and clears / restores the queued exception around a call into program code, which may run
 * throwing entry points of its own that would otherwise take (and raise) ours. */
typedef struct {
    int flag;
    ULONG_PTR args[4];
} msvcp_pend_save_t;
void msvcp_pend_save(msvcp_pend_save_t *s);
void msvcp_pend_restore(const msvcp_pend_save_t *s);
BYTE AWCDECL msvcp_uncaught_exception(void);

/* ---- export names and conventions ---------------------------------------------------------------
 * MN(x64, x86): the decorated export name of this build. The two spellings differ in the function
 * class (`QEAA` / `QAE`: x86 member functions are __thiscall), in the `E` (__ptr64) of every pointer
 * and reference, and in `_K` / `I` where the type is size_t. On x86 a member function is compiled as
 * AW_THISCALL (this in ecx, callee pops) and a free function as __cdecl; on x64 everything is ms_abi.
 *
 *   AW_EXPORT_MEMBER(mod, n64, n86, ret, cname, args) { ... }   a member function (this first)
 *   AW_EXPORT_FN(mod, n64, n86, ret, cname, args) { ... }       a free or static function
 *   MSVCP_MEMBER / MSVCP_FN                                     the same for module msvcp140
 * The *_THROWING forms (below) are the same for entry points that may throw. */
#if AW_X86
#define MN(n64, n86) n86
#else
#define MN(n64, n86) n64
#endif

#define AW_EXPORT_MEMBER(mod, n64, n86, ret, cname, args)                                                 \
    ret AW_THISCALL cname args;                                                                           \
    AW_EXPORT_ASM(mod, MN(n64, n86), cname);                                                              \
    ret AW_THISCALL cname args
#define AW_EXPORT_FN(mod, n64, n86, ret, cname, args)                                                     \
    ret AWCDECL cname args;                                                                               \
    AW_EXPORT_ASM(mod, MN(n64, n86), cname);                                                              \
    ret AWCDECL cname args
#define MSVCP_MEMBER(n64, n86, ret, cname, args) AW_EXPORT_MEMBER(msvcp140, n64, n86, ret, cname, args)
#define MSVCP_FN(n64, n86, ret, cname, args) AW_EXPORT_FN(msvcp140, n64, n86, ret, cname, args)

/* ---- throwing entry points ---------------------------------------------------------------------
 * An exported entry point that may throw: `impl` is a C function with the same signature and calling
 * convention, called by a small stub that raises the queued exception, if any, as if the stub's caller
 * had called RaiseException. `fn` is the exported symbol (declared with the export's convention
 * before). The stub returns what impl returned (eax:edx / rax) otherwise, after one thread-local flag
 * test (initial-exec TLS access, valid in both the static and the dynamic -no-pie link); entry points
 * that return floating point or structs in xmm registers (x64) must not use it.
 *
 * x64: the SEH walk cannot cross C frames of the runtime, so the stub calls impl, then tail-jumps to
 * RaiseException so that the context it captures is the PE caller's.
 *
 * x86: the SEH chain is the fs:[0] list, which RaiseException walks from any frame, so the stub only has
 * to keep the impl's argument handling intact without knowing the signature. It builds a frame,
 * copies MSVCP_X86_ARGCOPY bytes of the caller's arguments below it (reading a few bytes past the real
 * ones is harmless: they are stack), calls impl with `this` still in ecx, and lets impl pop whatever its
 * convention pops from the copy. The size the impl popped is then the difference of esp before and
 * after the call, so the stub returns with exactly that many bytes of the caller's arguments removed
 * (`ret N` for N = 0, 4, 8, ...) whatever the signature. Registers eax, edx and st(0) are untouched on
 * that path. With an exception queued it raises RaiseException(0xE06D7363, NONCONTINUABLE, 3, args).
 * An export may have up to MSVCP_X86_ARGCOPY bytes of arguments. */
#define MSVCP_X86_ARGCOPY 64
#if AW_X86
#define MSVCP_THROWING(fn, impl)                                                                          \
    __asm__(".text\n\t.p2align 4\n\t.globl " #fn "\n" #fn ":\n"                                            \
            "\tpushl %ebp\n"                                                                              \
            "\tmovl %esp, %ebp\n"                                                                         \
            "\tsubl $64, %esp\n"                                                                          \
            "\tmovups 8(%ebp), %xmm0\n\tmovups %xmm0, (%esp)\n"                                           \
            "\tmovups 24(%ebp), %xmm0\n\tmovups %xmm0, 16(%esp)\n"                                        \
            "\tmovups 40(%ebp), %xmm0\n\tmovups %xmm0, 32(%esp)\n"                                        \
            "\tmovups 56(%ebp), %xmm0\n\tmovups %xmm0, 48(%esp)\n"                                        \
            "\tcall " #impl "\n"                                                                          \
            "\tmovl msvcp_pend_flag@indntpoff, %ecx\n"                                                    \
            "\tcmpl $0, %gs:(%ecx)\n"                                                                     \
            "\tjne 1f\n"                                                                                  \
            "2:\tleal 72(%esp), %ecx\n" /* ebp + 8 + N: esp once the caller's args are popped */          \
            "\tpushl 4(%ebp)\n"         /* the return address goes to the last argument slot */           \
            "\tpopl -4(%ecx)\n"                                                                           \
            "\tmovl (%ebp), %ebp\n"                                                                       \
            "\tleal -4(%ecx), %esp\n"                                                                     \
            "\tret\n"                                                                                     \
            "1:\tcall msvcp_pending_take\n"                                                               \
            "\tpushl %eax\n"                                                                              \
            "\tpushl $3\n"                                                                                \
            "\tpushl $1\n"                                                                                \
            "\tpushl $0xE06D7363\n"                                                                       \
            "\tcall __aw_kernel32_RaiseException\n"                                                       \
            "\tjmp 2b\n")
#else
#define MSVCP_THROWING(fn, impl)                                                                          \
    __asm__(".text\n\t.p2align 4\n\t.globl " #fn "\n" #fn ":\n"                                            \
            "\tsub $40, %rsp\n"                                                                           \
            "\tcall " #impl "\n"                                                                          \
            "\tmov msvcp_pend_flag@gottpoff(%rip), %rcx\n"                                                \
            "\tcmpl $0, %fs:(%rcx)\n"                                                                     \
            "\tjne 1f\n"                                                                                  \
            "\tadd $40, %rsp\n"                                                                           \
            "\tret\n"                                                                                     \
            "1:\tcall msvcp_pending_take\n"                                                               \
            "\tadd $40, %rsp\n"                                                                           \
            "\tmov %rax, %r9\n"                                                                           \
            "\tmov $0xE06D7363, %ecx\n"                                                                   \
            "\tmov $1, %edx\n"                                                                            \
            "\tmov $4, %r8d\n"                                                                            \
            "\tjmp __aw_kernel32_RaiseException\n")
#endif

/* Defines an exported, possibly throwing function of module `mod`, with convention `cc` (the export's
 * own, also for impl): AW_EXPORT_THROWING_CC(msvcrt, AWCDECL, "?f@@YAXXZ", void, name, (args)) { body } */
#define AW_EXPORT_THROWING_CC(mod, cc, expname, ret, cname, args)                                         \
    ret cc cname args;                                                                                    \
    __attribute__((used)) ret cc cname##_impl args;                                                       \
    MSVCP_THROWING(cname, cname##_impl);                                                                  \
    AW_EXPORT_ASM(mod, expname, cname);                                                                   \
    __attribute__((used)) ret cc cname##_impl args
/* the module's own convention: __cdecl for msvcrt and msvcp140 on x86 (see AW_MODCC) */
#define AW_EXPORT_THROWING(mod, expname, ret, cname, args)                                                \
    AW_EXPORT_THROWING_CC(mod, AW_MODCC(mod), expname, ret, cname, args)
#define AW_EXPORT_MEMBER_THROWING(mod, n64, n86, ret, cname, args)                                        \
    AW_EXPORT_THROWING_CC(mod, AW_THISCALL, MN(n64, n86), ret, cname, args)
#define AW_EXPORT_FN_THROWING(mod, n64, n86, ret, cname, args)                                            \
    AW_EXPORT_THROWING_CC(mod, AWCDECL, MN(n64, n86), ret, cname, args)
#define MSVCP_EXPORT_THROWING(expname, ret, cname, args) AW_EXPORT_THROWING(msvcp140, expname, ret, cname, args)
#define MSVCP_MEMBER_THROWING(n64, n86, ret, cname, args) AW_EXPORT_MEMBER_THROWING(msvcp140, n64, n86, ret, cname, args)
#define MSVCP_FN_THROWING(n64, n86, ret, cname, args) AW_EXPORT_FN_THROWING(msvcp140, n64, n86, ret, cname, args)

/* ---- shared stream helpers (msvcp_ios.c) ------------------------------------------------------- */
void msvcp_ios_setstate(msvcp_basic_ios *ios, int state);

/* ---- std::exception base of the C++ runtime (msvcrt_cxx.c) ---------------------------------------
 * The msvcr110 / msvcrt.dll std::exception is { vptr, what, do_free (a byte) }: 24 bytes on x64, 12 on
 * x86. aw_std_exception_init builds the base subobject of a derived class (the base vptr is set; the
 * derived constructor then replaces it with its own): `what` is copied (do_free set) when `copy` is
 * non-zero, kept as is otherwise. aw_std_exception_destroy releases a copy (the ~exception body). */
void aw_std_exception_init(void *e, const char *what, int copy);
void aw_std_exception_destroy(void *e);
#endif
