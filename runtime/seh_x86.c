/* anywin runtime - structured exception handling for x86 (32-bit) programs.
 *
 * Windows x86 SEH is frame based: every function with a handler links an
 * EXCEPTION_REGISTRATION_RECORD {prev, handler} into the list at fs:[0]. Dispatch:
 *   - vectored exception handlers first (AddVectoredExceptionHandler);
 *   - then each registration from fs:[0] outwards: handler(rec, frame, ctx, dispatcher), a cdecl
 *     function returning ExceptionContinueExecution / ContinueSearch / NestedException. A handler
 *     that accepts the exception (MSVC's _except_handler3/4 running a __except block) unwinds with
 *     RtlUnwind and jumps into the program; it never returns to the dispatcher;
 *   - then the top-level filter (SetUnhandledExceptionFilter); unhandled exceptions end the process
 *     with the exception code.
 * A host fault (SIGSEGV, SIGFPE, ...) does not dispatch on the signal stack: the signal handler
 * copies EXCEPTION_RECORD and CONTEXT below the faulting esp and makes the thread resume in the
 * dispatcher there, on its own stack, as Windows' KiUserExceptionDispatcher does. A handled
 * exception resumes by loading the CONTEXT it left (aw_x86_restore_context).
 * Also here: RaiseException, RtlUnwind, RtlCaptureContext, the msvcrt helpers MSVC code imports
 * (_except_handler2/3, _except_handler4_common, _local_unwind2/4, _global_unwind2,
 * _abnormal_termination, _seh_longjmp_unwind/4) and _setjmp / _setjmp3 / longjmp. */
#include "aw.h"
#include "modules.h"
#include "k32.h"
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#if !AW_X86
#error "seh_x86.c is the 32-bit runtime's SEH; the x86-64 runtime uses seh.c"
#endif

extern int aw_msvcrt_fault_signal(int ws);
extern void cxx_seh_caught(const void *rec); /* cxx_except.c */
extern void WINAPI __aw_kernel32_ExitProcess(UINT);

#define EXC_CONTINUE_EXECUTION (-1)
#define EXC_CONTINUE_SEARCH 0
#define EXC_EXECUTE_HANDLER 1
#define EXC_NONCONTINUABLE 0x1
#define EXC_UNWINDING 0x2
#define EXC_EXIT_UNWIND 0x4
#define EXC_STACK_INVALID 0x8
#define EXC_NESTED_CALL 0x10
#define EXC_TARGET_UNWIND 0x20
#define EXC_COLLIDED_UNWIND 0x40
#define EXC_UNWIND_MASK (EXC_UNWINDING | EXC_EXIT_UNWIND)

/* EXCEPTION_DISPOSITION */
#define DISP_CONTINUE_EXECUTION 0
#define DISP_CONTINUE_SEARCH 1
#define DISP_NESTED 2
#define DISP_COLLIDED 3

#define STATUS_ACCESS_VIOLATION 0xC0000005u
#define STATUS_STACK_OVERFLOW 0xC00000FDu
#define STATUS_GUARD_PAGE_VIOLATION 0x80000001u
int aw_stack_fault(uintptr_t addr, uintptr_t pc); /* k32_stack.c */
int aw_vmem_guard_fault(uintptr_t addr);          /* k32_mem.c */
#define STATUS_ILLEGAL_INSTRUCTION 0xC000001Du
#define STATUS_NONCONTINUABLE_EXCEPTION 0xC0000025u
#define STATUS_INVALID_DISPOSITION 0xC0000026u
#define STATUS_UNWIND 0xC0000027u
#define STATUS_STACK_BUFFER_OVERRUN 0xC0000409u
#define STATUS_PRIVILEGED_INSTRUCTION 0xC0000096u

#define CONTEXT_i386 0x10000u
#define CONTEXT_CONTROL (CONTEXT_i386 | 1)
#define CONTEXT_INTEGER (CONTEXT_i386 | 2)
#define CONTEXT_SEGMENTS (CONTEXT_i386 | 4)
#define CONTEXT_FLOATING_POINT (CONTEXT_i386 | 8)
#define CONTEXT_EXTENDED_REGISTERS (CONTEXT_i386 | 0x20)

/* ---- Windows structures (x86 layout) ------------------------------------------------------ */
typedef struct {
    DWORD ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector, DataOffset, DataSelector;
    BYTE RegisterArea[80];
    DWORD Cr0NpxState;
} FLOATING_SAVE_AREA;

typedef struct {
    DWORD ContextFlags;                  /* 0x00 */
    DWORD Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;  /* 0x04 */
    FLOATING_SAVE_AREA FloatSave;        /* 0x1c */
    DWORD SegGs, SegFs, SegEs, SegDs;    /* 0x8c */
    DWORD Edi, Esi, Ebx, Edx, Ecx, Eax;  /* 0x9c */
    DWORD Ebp, Eip, SegCs, EFlags, Esp, SegSs; /* 0xb4 */
    BYTE ExtendedRegisters[512];         /* 0xcc: FXSAVE image */
} CONTEXT;
_Static_assert(sizeof(CONTEXT) == 0x2cc, "x86 CONTEXT size");
_Static_assert(__builtin_offsetof(CONTEXT, Edi) == 0x9c, "x86 CONTEXT.Edi");
_Static_assert(__builtin_offsetof(CONTEXT, Eip) == 0xb8, "x86 CONTEXT.Eip");
_Static_assert(__builtin_offsetof(CONTEXT, Esp) == 0xc4, "x86 CONTEXT.Esp");

typedef struct EXCEPTION_RECORD {
    DWORD ExceptionCode, ExceptionFlags;
    struct EXCEPTION_RECORD *ExceptionRecord;
    void *ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD;
_Static_assert(sizeof(EXCEPTION_RECORD) == 80, "x86 EXCEPTION_RECORD size");

typedef struct {
    EXCEPTION_RECORD *ExceptionRecord;
    CONTEXT *ContextRecord;
} EXCEPTION_POINTERS;

typedef struct REG {
    struct REG *prev;
    void *handler;
} REG;
#define REG_END ((REG *)(intptr_t)-1)

typedef int(AWCDECL *exc_handler_fn)(EXCEPTION_RECORD *, REG *, CONTEXT *, void *);
typedef int32_t(WINAPI *veh_fn)(EXCEPTION_POINTERS *);
typedef int32_t(WINAPI *top_filter_fn)(EXCEPTION_POINTERS *);

static inline REG *fs0_get(void)
{
    REG *r;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(r));
    return r;
}
static inline void fs0_set(REG *r) { __asm__ volatile("movl %0, %%fs:0" : : "r"(r) : "memory"); }

/* ---- assembly helpers ----------------------------------------------------------------------- */
void AWCDECL aw_x86_restore_context(const CONTEXT *c) __attribute__((noreturn));
int AWCDECL aw_x86_call_handler(void *fn, EXCEPTION_RECORD *rec, REG *frame, CONTEXT *ctx, void *dc);
int AWCDECL aw_x86_call_frame(void *fn, void *ebp);        /* call fn with ebp = the frame's ebp */
void AWCDECL aw_x86_jump_frame(void *fn, void *ebp) __attribute__((noreturn));
void AWCDECL aw_x86_seh_signal_entry(void);

/* Load a CONTEXT and continue there: x87 state (FloatSave) when CONTEXT_FLOATING_POINT is set,
 * MXCSR and xmm0-7 when CONTEXT_EXTENDED_REGISTERS is, then the integer registers, eflags, esp,
 * eip. eip, eflags and ecx are staged just below the target esp. */
__asm__(".text\n"
        ".globl aw_x86_restore_context\n"
        ".type aw_x86_restore_context,@function\n"
        "aw_x86_restore_context:\n"
        "\tmov 4(%esp), %ecx\n"
        "\ttestl $8, (%ecx)\n"           /* CONTEXT_FLOATING_POINT */
        "\tjz 1f\n"
        "\tfrstor 0x1c(%ecx)\n"
        "1:\n"
        "\ttestl $0x20, (%ecx)\n"        /* CONTEXT_EXTENDED_REGISTERS */
        "\tjz 2f\n"
        "\tldmxcsr 0xe4(%ecx)\n"         /* FXSAVE + 24 */
        "\tmovups 0x16c(%ecx), %xmm0\n"  /* FXSAVE + 160: xmm0 */
        "\tmovups 0x17c(%ecx), %xmm1\n"
        "\tmovups 0x18c(%ecx), %xmm2\n"
        "\tmovups 0x19c(%ecx), %xmm3\n"
        "\tmovups 0x1ac(%ecx), %xmm4\n"
        "\tmovups 0x1bc(%ecx), %xmm5\n"
        "\tmovups 0x1cc(%ecx), %xmm6\n"
        "\tmovups 0x1dc(%ecx), %xmm7\n"
        "2:\n"
        "\tmov 0xc4(%ecx), %eax\n"       /* Esp */
        "\tsub $12, %eax\n"
        "\tmov 0xb8(%ecx), %edx\n"
        "\tmov %edx, 8(%eax)\n"          /* Eip */
        "\tmov 0xc0(%ecx), %edx\n"
        "\tmov %edx, 4(%eax)\n"          /* EFlags */
        "\tmov 0xac(%ecx), %edx\n"
        "\tmov %edx, 0(%eax)\n"          /* Ecx */
        "\tmov 0x9c(%ecx), %edi\n"
        "\tmov 0xa0(%ecx), %esi\n"
        "\tmov 0xa4(%ecx), %ebx\n"
        "\tmov 0xa8(%ecx), %edx\n"
        "\tmov 0xb4(%ecx), %ebp\n"
        "\tmov %eax, %esp\n"
        "\tmov 0xb0(%ecx), %eax\n"
        "\tpop %ecx\n"
        "\tpopfl\n"
        "\tret\n"
        ".size aw_x86_restore_context, .-aw_x86_restore_context\n"

        /* call a cdecl exception handler; esp is restored whatever convention it really has */
        ".globl aw_x86_call_handler\n"
        ".type aw_x86_call_handler,@function\n"
        "aw_x86_call_handler:\n"
        "\tpush %ebp\n\tmov %esp, %ebp\n"
        "\tpush %ebx\n\tpush %esi\n\tpush %edi\n"
        "\tpush 24(%ebp)\n\tpush 20(%ebp)\n\tpush 16(%ebp)\n\tpush 12(%ebp)\n"
        "\tcall *8(%ebp)\n"
        "\tlea -12(%ebp), %esp\n"
        "\tpop %edi\n\tpop %esi\n\tpop %ebx\n\tpop %ebp\n"
        "\tret\n"
        ".size aw_x86_call_handler, .-aw_x86_call_handler\n"

        /* call a filter or __finally block of an MSVC function: code that runs on the function's
         * own frame (ebp) and returns with ret; every register but ebp may change */
        ".globl aw_x86_call_frame\n"
        ".type aw_x86_call_frame,@function\n"
        "aw_x86_call_frame:\n"
        "\tpush %ebp\n\tmov %esp, %ebp\n"
        "\tpush %ebx\n\tpush %esi\n\tpush %edi\n\tpush %ebp\n"
        "\tmov 8(%ebp), %eax\n"
        "\tmov 12(%ebp), %ebp\n"
        "\tcall *%eax\n"
        "\tpop %ebp\n"
        "\tlea -12(%ebp), %esp\n"
        "\tpop %edi\n\tpop %esi\n\tpop %ebx\n\tpop %ebp\n"
        "\tret\n"
        ".size aw_x86_call_frame, .-aw_x86_call_frame\n"

        /* enter a __except block: ebp = the function's frame; the block reloads esp itself */
        ".globl aw_x86_jump_frame\n"
        ".type aw_x86_jump_frame,@function\n"
        "aw_x86_jump_frame:\n"
        "\tmov 4(%esp), %eax\n"
        "\tmov 8(%esp), %ebp\n"
        "\txor %ebx, %ebx\n\txor %esi, %esi\n\txor %edi, %edi\n"
        "\tjmp *%eax\n"
        ".size aw_x86_jump_frame, .-aw_x86_jump_frame\n");

/* ---- vectored handlers ---------------------------------------------------------------------- */
typedef struct VEH {
    struct VEH *next;
    veh_fn fn;
} VEH;
#define VEH_MAX 64
static VEH *veh_list[2]; /* 0: exception handlers, 1: continue handlers */
static pthread_mutex_t veh_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int veh_count[2];

static void *veh_add(int kind, uint32_t first, void *fn)
{
    VEH *v = malloc(sizeof *v);
    if (!v)
        return NULL;
    v->fn = (veh_fn)fn;
    pthread_mutex_lock(&veh_lock);
    VEH **p = &veh_list[kind];
    if (!first)
        while (*p)
            p = &(*p)->next;
    v->next = *p;
    *p = v;
    veh_count[kind]++;
    pthread_mutex_unlock(&veh_lock);
    return v;
}

static uint32_t veh_remove(int kind, void *h)
{
    pthread_mutex_lock(&veh_lock);
    for (VEH **p = &veh_list[kind]; *p; p = &(*p)->next)
        if (*p == h) {
            VEH *v = *p;
            *p = v->next;
            veh_count[kind]--;
            pthread_mutex_unlock(&veh_lock);
            free(v);
            return 1;
        }
    pthread_mutex_unlock(&veh_lock);
    return 0;
}

static int veh_call(int kind, EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
    if (!veh_count[kind])
        return 0;
    veh_fn fns[VEH_MAX];
    int n = 0;
    pthread_mutex_lock(&veh_lock);
    for (VEH *v = veh_list[kind]; v && n < VEH_MAX; v = v->next)
        fns[n++] = v->fn;
    pthread_mutex_unlock(&veh_lock);
    for (int i = 0; i < n; i++) {
        EXCEPTION_POINTERS ep = {rec, ctx};
        if (fns[i](&ep) == EXC_CONTINUE_EXECUTION)
            return 1;
    }
    return 0;
}

API(kernel32, void *, AddVectoredExceptionHandler, (ULONG first, void *handler)) { return veh_add(0, first, handler); }
API(kernel32, ULONG, RemoveVectoredExceptionHandler, (void *handle)) { return veh_remove(0, handle); }
API(kernel32, void *, AddVectoredContinueHandler, (ULONG first, void *handler)) { return veh_add(1, first, handler); }
API(kernel32, ULONG, RemoveVectoredContinueHandler, (void *handle)) { return veh_remove(1, handle); }
ALIAS(ntdll, RtlAddVectoredExceptionHandler, __aw_kernel32_AddVectoredExceptionHandler)
ALIAS(ntdll, RtlRemoveVectoredExceptionHandler, __aw_kernel32_RemoveVectoredExceptionHandler)
ALIAS(ntdll, RtlAddVectoredContinueHandler, __aw_kernel32_AddVectoredContinueHandler)
ALIAS(ntdll, RtlRemoveVectoredContinueHandler, __aw_kernel32_RemoveVectoredContinueHandler)

/* ---- frame handlers --------------------------------------------------------------------------- */
/* A handler runs under a registration of the dispatcher's own (as in Windows' ExecuteHandler): an
 * exception raised inside the handler finds it and reports which frame was being handled, so the
 * new dispatch skips the frames the first one had already searched (ExceptionNestedException), and
 * an unwind that runs into an unwind in progress resumes beyond it (ExceptionCollidedUnwind). */
typedef struct {
    REG reg;
    REG *frame; /* the frame whose handler runs */
} NESTED;

static int AWCDECL nested_dispatch_handler(EXCEPTION_RECORD *rec, REG *frame, CONTEXT *ctx, void *dc)
{
    (void)ctx;
    if (rec->ExceptionFlags & EXC_UNWIND_MASK)
        return DISP_CONTINUE_SEARCH;
    *(REG **)dc = ((NESTED *)frame)->frame;
    return DISP_NESTED;
}

static int AWCDECL nested_unwind_handler(EXCEPTION_RECORD *rec, REG *frame, CONTEXT *ctx, void *dc)
{
    (void)ctx;
    if (!(rec->ExceptionFlags & EXC_UNWIND_MASK))
        return DISP_CONTINUE_SEARCH;
    *(REG **)dc = ((NESTED *)frame)->frame;
    return DISP_COLLIDED;
}

static int call_handler(REG *frame, EXCEPTION_RECORD *rec, CONTEXT *ctx, REG **dc, int unwind)
{
    NESTED n;
    n.reg.prev = fs0_get();
    n.reg.handler = unwind ? (void *)nested_unwind_handler : (void *)nested_dispatch_handler;
    n.frame = frame;
    fs0_set(&n.reg);
    int r = aw_x86_call_handler(frame->handler, rec, frame, ctx, dc);
    fs0_set(n.reg.prev);
    return r;
}

/* a registration must be a word-aligned record on the thread's stack */
static int frame_ok(const REG *f)
{
    uint8_t *teb = (uint8_t *)aw_teb_current();
    uintptr_t base = *(uintptr_t *)(teb + AW_TEB_STACKBASE), limit = *(uintptr_t *)(teb + AW_TEB_STACKLIMIT);
    uintptr_t a = (uintptr_t)f;
    if (!f || (a & 3))
        return 0;
    if (base && limit && base > limit && (a < limit || a + sizeof *f > base))
        return a >= 0x10000; /* another stack (a fiber, an alternate stack): still followed */
    return 1;
}

/* RtlDispatchException. Returns 1 when ctx is to be resumed. */
static int dispatch(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
    if (veh_call(0, rec, ctx))
        goto resume;
    REG *nested_frame = NULL;
    for (REG *f = fs0_get(); f != REG_END; f = f->prev) {
        if (!frame_ok(f)) {
            rec->ExceptionFlags |= EXC_STACK_INVALID;
            break;
        }
        REG *dc = NULL;
        int r = call_handler(f, rec, ctx, &dc, 0);
        if (f == nested_frame) { /* past the frame of the handler that raised: a fresh search */
            nested_frame = NULL;
            rec->ExceptionFlags &= ~EXC_NESTED_CALL;
        }
        switch (r) {
        case DISP_CONTINUE_EXECUTION:
            if (rec->ExceptionFlags & EXC_NONCONTINUABLE) {
                EXCEPTION_RECORD nr = {STATUS_NONCONTINUABLE_EXCEPTION, EXC_NONCONTINUABLE, rec, NULL, 0, {0}};
                nr.ExceptionAddress = (void *)(uintptr_t)ctx->Eip;
                extern void aw_x86_raise_record(EXCEPTION_RECORD *, CONTEXT *) __attribute__((noreturn));
                aw_x86_raise_record(&nr, ctx);
            }
            goto resume;
        case DISP_CONTINUE_SEARCH:
            break;
        case DISP_NESTED:
            if (!nested_frame || (uintptr_t)dc > (uintptr_t)nested_frame)
                nested_frame = dc;
            rec->ExceptionFlags |= EXC_NESTED_CALL;
            break;
        default:
            break; /* a collided unwind is not a dispatch disposition: keep searching */
        }
    }
    return 0;
resume:
    if (veh_count[1])
        veh_call(1, rec, ctx);
    return 1;
}

/* the program's top-level filter (SetUnhandledExceptionFilter) gets the last word */
static __thread int in_top_filter;

static int32_t top_filter(EXCEPTION_POINTERS *ep)
{
    void *flt = aw_unhandled_filter();
    if (!flt || in_top_filter)
        return EXC_CONTINUE_SEARCH;
    in_top_filter = 1;
    int32_t r = ((top_filter_fn)flt)(ep);
    in_top_filter = 0;
    return r;
}

API(kernel32, int32_t, UnhandledExceptionFilter, (EXCEPTION_POINTERS * ep))
{
    int32_t r = top_filter(ep);
    return r == EXC_CONTINUE_SEARCH ? EXC_EXECUTE_HANDLER : r;
}

/* ---- reports ----------------------------------------------------------------------------------- */
static void print_frame(int i, uintptr_t pc)
{
    int mi = aw_mod_find_addr(pc);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    if (m)
        fprintf(stderr, "[anywin]   #%-2d %#lx %s+%#lx\n", i, (unsigned long)pc, m->name, (unsigned long)(pc - m->base));
    else
        fprintf(stderr, "[anywin]   #%-2d %#lx\n", i, (unsigned long)pc);
}

/* frames by the ebp chain (frame-pointer-omitted code ends it early) */
static void print_backtrace_regs(uintptr_t eip, uintptr_t ebp, uintptr_t esp)
{
    print_frame(0, eip);
    for (int i = 1; i < 32 && ebp && !(ebp & 3) && ebp >= esp && ebp - esp < (64u << 20); i++) {
        uintptr_t next = ((uintptr_t *)ebp)[0], ret = ((uintptr_t *)ebp)[1];
        if (!ret)
            break;
        print_frame(i, ret);
        if (next <= ebp)
            break;
        esp = ebp;
        ebp = next;
    }
}

void aw_seh_print_backtrace(void *uc_)
{
    const greg_t *g = ((ucontext_t *)uc_)->uc_mcontext.gregs;
    fprintf(stderr, "[anywin] backtrace (ebp chain):\n");
    print_backtrace_regs((uintptr_t)g[REG_EIP], (uintptr_t)g[REG_EBP], (uintptr_t)g[REG_ESP]);
}

static void report_unhandled(const EXCEPTION_RECORD *rec, const CONTEXT *c)
{
    int mi = aw_mod_find_addr(c->Eip);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    fprintf(stderr, "[anywin] unhandled exception %#x at %p (eip=%#x%s%s, rva=%#lx)\n", (unsigned)rec->ExceptionCode,
            rec->ExceptionAddress, (unsigned)c->Eip, m ? " in " : " in runtime", m ? m->name : "",
            m ? (unsigned long)(c->Eip - m->base) : 0UL);
    if (rec->ExceptionCode == STATUS_ACCESS_VIOLATION && rec->NumberParameters >= 2)
        fprintf(stderr, "[anywin] %s address %#lx\n",
                rec->ExceptionInformation[0] == 8 ? "executing" : rec->ExceptionInformation[0] ? "writing" : "reading",
                (unsigned long)rec->ExceptionInformation[1]);
    fprintf(stderr, "[anywin] eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x esp=%x ebp=%x\n", (unsigned)c->Eax,
            (unsigned)c->Ebx, (unsigned)c->Ecx, (unsigned)c->Edx, (unsigned)c->Esi, (unsigned)c->Edi,
            (unsigned)c->Esp, (unsigned)c->Ebp);
    fprintf(stderr, "[anywin] backtrace (ebp chain):\n");
    print_backtrace_regs(c->Eip, c->Ebp, c->Esp);
    fflush(stderr);
}

/* ---- raising --------------------------------------------------------------------------------- */
/* Nesting of dispatches on this thread. A handler that accepts an exception jumps into the program
 * and abandons the dispatcher's frames, so a dispatch counts as live only while its frame is still
 * above the stack pointer: entries at or below the current frame were abandoned. */
#define DEPTH_MAX 32
static __thread uintptr_t live_dispatch[DEPTH_MAX];
static __thread int ndispatch;

static int depth_enter(void *frame)
{
    uintptr_t sp = (uintptr_t)frame;
    while (ndispatch && live_dispatch[ndispatch - 1] <= sp)
        ndispatch--;
    if (ndispatch == DEPTH_MAX)
        return DEPTH_MAX + 1;
    live_dispatch[ndispatch++] = sp;
    return ndispatch;
}

static void depth_leave(void)
{
    if (ndispatch)
        ndispatch--;
}

/* dispatch rec/ctx on the current stack; resumes ctx or ends the process */
void aw_x86_raise_record(EXCEPTION_RECORD *rec, CONTEXT *ctx) __attribute__((noreturn));
void aw_x86_raise_record(EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
    volatile int here = 0;
    if (depth_enter((void *)&here) > DEPTH_MAX) {
        fprintf(stderr, "[anywin] exception %#x raised while dispatching %d others: giving up\n",
                (unsigned)rec->ExceptionCode, DEPTH_MAX);
        report_unhandled(rec, ctx);
        _exit((int)rec->ExceptionCode);
    }
    int resumed = dispatch(rec, ctx);
    if (!resumed) {
        EXCEPTION_POINTERS ep = {rec, ctx};
        resumed = top_filter(&ep) == EXC_CONTINUE_EXECUTION;
    }
    depth_leave();
    if (resumed)
        aw_x86_restore_context(ctx);
    report_unhandled(rec, ctx);
    __aw_kernel32_ExitProcess((UINT)rec->ExceptionCode);
    _exit(3);
}

/* RaiseException(code, flags, nargs, args), stdcall: the caller's registers are captured in a
 * CONTEXT that continues right after the call (esp past the 16 bytes of arguments) */
#define CAPTURE_CONTEXT(argbytes)                                                                      \
    "\tpush %ebp\n\tmov %esp, %ebp\n"                                                                  \
    "\tsub $0x2e0, %esp\n\tand $-16, %esp\n"                                                           \
    "\tmovl $0x10007, 0(%esp)\n" /* CONTROL | INTEGER | SEGMENTS */                                     \
    "\tmov %edi, 0x9c(%esp)\n\tmov %esi, 0xa0(%esp)\n\tmov %ebx, 0xa4(%esp)\n"                         \
    "\tmov %edx, 0xa8(%esp)\n\tmov %ecx, 0xac(%esp)\n\tmov %eax, 0xb0(%esp)\n"                         \
    "\tmov 0(%ebp), %eax\n\tmov %eax, 0xb4(%esp)\n" /* Ebp */                                          \
    "\tmov 4(%ebp), %eax\n\tmov %eax, 0xb8(%esp)\n" /* Eip: the return address */                      \
    "\tlea " #argbytes "+8(%ebp), %eax\n\tmov %eax, 0xc4(%esp)\n" /* Esp after the return */            \
    "\tpushfl\n\tpop %eax\n\tmov %eax, 0xc0(%esp)\n"                                                   \
    "\txor %eax, %eax\n"                                                                               \
    "\tmov %gs, %ax\n\tmov %eax, 0x8c(%esp)\n\tmov %fs, %ax\n\tmov %eax, 0x90(%esp)\n"                 \
    "\tmov %es, %ax\n\tmov %eax, 0x94(%esp)\n\tmov %ds, %ax\n\tmov %eax, 0x98(%esp)\n"                 \
    "\tmov %cs, %ax\n\tmov %eax, 0xbc(%esp)\n\tmov %ss, %ax\n\tmov %eax, 0xc8(%esp)\n"                 \
    "\tmov %esp, %eax\n"

void aw_x86_raise_c(CONTEXT *ctx, DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args) __attribute__((used, noreturn));
void aw_x86_raise_c(CONTEXT *ctx, DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args)
{
    EXCEPTION_RECORD rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = code;
    rec.ExceptionFlags = flags & EXC_NONCONTINUABLE;
    rec.ExceptionAddress = (void *)(uintptr_t)ctx->Eip;
    if (nargs > 15)
        nargs = 15;
    if (nargs && args)
        memcpy(rec.ExceptionInformation, args, nargs * sizeof(ULONG_PTR));
    rec.NumberParameters = args ? nargs : 0;
    aw_x86_raise_record(&rec, ctx);
}

__asm__(".text\n"
        ".globl __aw_kernel32_RaiseException\n"
        ".type __aw_kernel32_RaiseException,@function\n"
        "__aw_kernel32_RaiseException:\n" CAPTURE_CONTEXT(16)
        "\tpush 20(%ebp)\n\tpush 16(%ebp)\n\tpush 12(%ebp)\n\tpush 8(%ebp)\n\tpush %eax\n"
        "\tcall aw_x86_raise_c\n"
        "\tint3\n"
        ".size __aw_kernel32_RaiseException, .-__aw_kernel32_RaiseException\n");
void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);
AW_EXPORT_ENTRY(kernel32, "RaiseException", __aw_kernel32_RaiseException)

/* RtlRaiseException(rec), stdcall */
void aw_x86_rtlraise_c(CONTEXT *ctx, EXCEPTION_RECORD *rec) __attribute__((used, noreturn));
void aw_x86_rtlraise_c(CONTEXT *ctx, EXCEPTION_RECORD *rec)
{
    rec->ExceptionAddress = (void *)(uintptr_t)ctx->Eip;
    aw_x86_raise_record(rec, ctx);
}
__asm__(".text\n"
        ".globl __aw_ntdll_RtlRaiseException\n"
        ".type __aw_ntdll_RtlRaiseException,@function\n"
        "__aw_ntdll_RtlRaiseException:\n" CAPTURE_CONTEXT(4)
        "\tpush 8(%ebp)\n\tpush %eax\n"
        "\tcall aw_x86_rtlraise_c\n"
        "\tint3\n"
        ".size __aw_ntdll_RtlRaiseException, .-__aw_ntdll_RtlRaiseException\n");
void WINAPI __aw_ntdll_RtlRaiseException(EXCEPTION_RECORD *rec);
AW_EXPORT_ENTRY(ntdll, "RtlRaiseException", __aw_ntdll_RtlRaiseException)

/* RtlCaptureContext(ctx), stdcall: the context continues after the call */
void aw_x86_capture_c(CONTEXT *cap, CONTEXT *out) __attribute__((used));
void aw_x86_capture_c(CONTEXT *cap, CONTEXT *out) { *out = *cap; }
__asm__(".text\n"
        ".globl __aw_ntdll_RtlCaptureContext\n"
        ".type __aw_ntdll_RtlCaptureContext,@function\n"
        "__aw_ntdll_RtlCaptureContext:\n" CAPTURE_CONTEXT(4)
        "\tpush 8(%ebp)\n\tpush %eax\n"
        "\tcall aw_x86_capture_c\n" /* ebx, esi, edi are callee-saved for it too */
        "\tmov %ebp, %esp\n\tpop %ebp\n"
        "\tret $4\n"
        ".size __aw_ntdll_RtlCaptureContext, .-__aw_ntdll_RtlCaptureContext\n");
void WINAPI __aw_ntdll_RtlCaptureContext(CONTEXT *ctx);
AW_EXPORT_ENTRY(ntdll, "RtlCaptureContext", __aw_ntdll_RtlCaptureContext)
__asm__(".globl __aw_kernel32_RtlCaptureContext\n.set __aw_kernel32_RtlCaptureContext, __aw_ntdll_RtlCaptureContext\n");
extern char __aw_kernel32_RtlCaptureContext[];
AW_EXPORT_ENTRY(kernel32, "RtlCaptureContext", __aw_kernel32_RtlCaptureContext)

API(ntdll, void, RtlRestoreContext, (CONTEXT * ctx, void *rec))
{
    (void)rec;
    aw_x86_restore_context(ctx);
}
API(ntdll, LONG, NtContinue, (CONTEXT * ctx, BOOL alert))
{
    (void)alert;
    aw_x86_restore_context(ctx);
}

/* ---- unwinding ------------------------------------------------------------------------------ */
/* Calls every registration from fs:[0] up to (not including) target with the unwinding flag and
 * unlinks it. target NULL: unwind everything (exit unwind). */
static void unwind_to(REG *target, EXCEPTION_RECORD *rec, CONTEXT *ctx)
{
    EXCEPTION_RECORD local;
    if (!rec) {
        memset(&local, 0, sizeof local);
        local.ExceptionCode = STATUS_UNWIND;
        local.ExceptionAddress = (void *)(uintptr_t)ctx->Eip;
        rec = &local;
    }
    rec->ExceptionFlags |= target ? EXC_UNWINDING : (EXC_UNWINDING | EXC_EXIT_UNWIND);
    REG *f = fs0_get();
    while (f != REG_END && f != target) {
        if (target && (uintptr_t)target < (uintptr_t)f)
            break; /* the target is not in the list (already unwound): stop at the next frame */
        if (!frame_ok(f))
            break;
        REG *dc = NULL;
        int r = call_handler(f, rec, ctx, &dc, 1);
        if (r == DISP_COLLIDED && dc)
            f = dc; /* an unwind in progress already handled the frames up to dc */
        REG *prev = f->prev;
        fs0_set(prev);
        f = prev;
    }
}

void aw_x86_rtlunwind_c(CONTEXT *ctx, REG *target, void *target_ip, EXCEPTION_RECORD *rec, void *retval) __attribute__((used, noreturn));
void aw_x86_rtlunwind_c(CONTEXT *ctx, REG *target, void *target_ip, EXCEPTION_RECORD *rec, void *retval)
{
    unwind_to(target, rec, ctx);
    ctx->Eax = (DWORD)(uintptr_t)retval;
    if (target_ip)
        ctx->Eip = (DWORD)(uintptr_t)target_ip;
    aw_x86_restore_context(ctx);
}

/* RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue), stdcall */
__asm__(".text\n"
        ".globl __aw_ntdll_RtlUnwind\n"
        ".type __aw_ntdll_RtlUnwind,@function\n"
        "__aw_ntdll_RtlUnwind:\n" CAPTURE_CONTEXT(16)
        "\tpush 20(%ebp)\n\tpush 16(%ebp)\n\tpush 12(%ebp)\n\tpush 8(%ebp)\n\tpush %eax\n"
        "\tcall aw_x86_rtlunwind_c\n"
        "\tint3\n"
        ".size __aw_ntdll_RtlUnwind, .-__aw_ntdll_RtlUnwind\n");
void WINAPI __aw_ntdll_RtlUnwind(void *target_frame, void *target_ip, void *rec, void *retval);
AW_EXPORT_ENTRY(ntdll, "RtlUnwind", __aw_ntdll_RtlUnwind)
__asm__(".globl __aw_kernel32_RtlUnwind\n.set __aw_kernel32_RtlUnwind, __aw_ntdll_RtlUnwind\n");
extern char __aw_kernel32_RtlUnwind[];
AW_EXPORT_ENTRY(kernel32, "RtlUnwind", __aw_kernel32_RtlUnwind)

/* ---- MSVC frame handlers (msvcrt) ----------------------------------------------------------- */
/* _except_handler3 / 4 registration, at ebp-0x10 of the function:
 *   [ebp-0x18] esp at the __try   [ebp-0x14] EXCEPTION_POINTERS *   [ebp-0x10] prev
 *   [ebp-0x0c] handler            [ebp-0x08] scope table (EH4: xor __security_cookie)
 *   [ebp-0x04] try level (EH3: -1 = none, EH4: -2) */
typedef struct {
    REG reg;
    void *scopetable;
    int trylevel;
} EH_REG;

typedef struct {
    int prev;
    void *filter; /* NULL: a __finally block */
    void *handler;
} SCOPE;

typedef struct {
    DWORD gs_cookie_offset, gs_cookie_xor_offset, eh_cookie_offset, eh_cookie_xor_offset;
    SCOPE scope[1];
} EH4_TABLE;

#define EH_EBP(r) ((void *)((uint8_t *)(r) + 16))
#define EH_XPOINTERS(r) (((void **)(r))[-1])

/* __finally blocks run from here only on an abnormal exit (exception, longjmp): the normal path
 * calls them inline in the program */
static __thread int in_abnormal_unwind;

static void local_unwind(EH_REG *r, const SCOPE *tab, int stop, int end)
{
    while (r->trylevel != end && r->trylevel != stop && r->trylevel >= 0) {
        const SCOPE *s = &tab[r->trylevel];
        r->trylevel = s->prev;
        if (!s->filter) {
            int was = in_abnormal_unwind;
            in_abnormal_unwind = 1;
            aw_x86_call_frame(s->handler, EH_EBP(r)); /* __finally */
            in_abnormal_unwind = was;
        }
    }
}

static int eh_common(EXCEPTION_RECORD *rec, EH_REG *r, CONTEXT *ctx, const SCOPE *tab, int end)
{
    if (rec->ExceptionFlags & EXC_UNWIND_MASK) {
        local_unwind(r, tab, end, end);
        return DISP_CONTINUE_SEARCH;
    }
    EXCEPTION_POINTERS ep = {rec, ctx};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
    EH_XPOINTERS(r) = &ep; /* read by the filters called below (GetExceptionInformation), while ep lives */
#pragma GCC diagnostic pop
    for (int level = r->trylevel; level != end && level >= 0; level = tab[level].prev) {
        const SCOPE *s = &tab[level];
        if (!s->filter)
            continue;
        int v = aw_x86_call_frame(s->filter, EH_EBP(r));
        if (v < 0)
            return DISP_CONTINUE_EXECUTION;
        if (v > 0) {
            cxx_seh_caught(rec);
            unwind_to(&r->reg, rec, ctx); /* _global_unwind2: the frames above this one */
            fs0_set(&r->reg);
            local_unwind(r, tab, level, end); /* the __finally blocks inside this __try */
            r->trylevel = s->prev;
            aw_x86_jump_frame(s->handler, EH_EBP(r));
        }
    }
    return DISP_CONTINUE_SEARCH;
}

APICC(msvcrt, AWCDECL, int, _except_handler3, (EXCEPTION_RECORD * rec, EH_REG *r, CONTEXT *ctx, void *dc))
{
    (void)dc;
    return eh_common(rec, r, ctx, (const SCOPE *)r->scopetable, -1);
}
ALIAS(msvcrt, _except_handler2, __aw_msvcrt__except_handler3)

APICC(msvcrt, AWCDECL, int, _except_handler4_common,
      (uintptr_t *cookie, void *check_cookie, EXCEPTION_RECORD *rec, EH_REG *r, CONTEXT *ctx, void *dc))
{
    (void)check_cookie;
    (void)dc;
    const EH4_TABLE *t = (const EH4_TABLE *)((uintptr_t)r->scopetable ^ (cookie ? *cookie : 0));
    return eh_common(rec, r, ctx, t->scope, -2);
}

APICC(msvcrt, AWCDECL, void, _local_unwind2, (EH_REG * r, int stop))
{
    local_unwind(r, (const SCOPE *)r->scopetable, stop, -1);
}

APICC(msvcrt, AWCDECL, void, _local_unwind4, (uintptr_t * cookie, EH_REG *r, int stop))
{
    const EH4_TABLE *t = (const EH4_TABLE *)((uintptr_t)r->scopetable ^ (cookie ? *cookie : 0));
    local_unwind(r, t->scope, stop, -2);
}

/* _global_unwind2(frame): RtlUnwind to it, returning to the caller */
APICC(msvcrt, AWCDECL, void, _global_unwind2, (REG * frame))
{
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    unwind_to(frame, NULL, &ctx);
}

/* _abnormal_termination(): inside a __finally, whether it runs because of an unwind */
APICC(msvcrt, AWCDECL, int, _abnormal_termination, (void)) { return in_abnormal_unwind; }

/* ---- setjmp / longjmp ----------------------------------------------------------------------- */
/* The MSVC x86 _JUMP_BUFFER: Ebp Ebx Edi Esi Esp Eip Registration TryLevel Cookie UnwindFunc
 * UnwindData[6]. _setjmp3(buf, n, ...) also records an unwind function (arg 1) and a try level
 * (arg 2) for longjmp to run; plain _setjmp keeps the registration only. */
typedef struct {
    DWORD Ebp, Ebx, Edi, Esi, Esp, Eip, Registration, TryLevel, Cookie, UnwindFunc, UnwindData[6];
} JUMP_BUFFER;
#define JMP_COOKIE 0x56433230 /* "VC20" */

void aw_x86_setjmp_fill(JUMP_BUFFER *b, int nargs, const uintptr_t *args) __attribute__((used));
void aw_x86_setjmp_fill(JUMP_BUFFER *b, int nargs, const uintptr_t *args)
{
    REG *reg = (REG *)(uintptr_t)b->Registration;
    b->Cookie = 0;
    b->UnwindFunc = 0;
    b->TryLevel = (DWORD)-1;
    if (nargs < 0) { /* _setjmp */
        if (reg != REG_END && reg)
            b->TryLevel = (DWORD)((EH_REG *)reg)->trylevel;
        return;
    }
    if (reg == REG_END || !reg)
        return;
    b->Cookie = JMP_COOKIE;
    if (nargs >= 1)
        b->UnwindFunc = (DWORD)args[0];
    b->TryLevel = nargs >= 2 ? (DWORD)args[1] : (DWORD)((EH_REG *)reg)->trylevel;
    for (int i = 0; i < 6 && i + 2 < nargs; i++)
        b->UnwindData[i] = (DWORD)args[i + 2];
}

#define SETJMP_SAVE                                                                                    \
    "\tmov 4(%esp), %ecx\n"                                                                            \
    "\tmov %ebp, 0(%ecx)\n\tmov %ebx, 4(%ecx)\n\tmov %edi, 8(%ecx)\n\tmov %esi, 12(%ecx)\n"            \
    "\tlea 4(%esp), %eax\n\tmov %eax, 16(%ecx)\n" /* esp once returned (cdecl) */                      \
    "\tmov (%esp), %eax\n\tmov %eax, 20(%ecx)\n"                                                       \
    "\tmov %fs:0, %eax\n\tmov %eax, 24(%ecx)\n"

__asm__(".text\n"
        ".globl __aw_msvcrt__setjmp\n"
        ".type __aw_msvcrt__setjmp,@function\n"
        "__aw_msvcrt__setjmp:\n" SETJMP_SAVE
        "\tpush $0\n\tpush $-1\n\tpush %ecx\n"
        "\tcall aw_x86_setjmp_fill\n"
        "\tadd $12, %esp\n"
        "\txor %eax, %eax\n"
        "\tret\n"
        ".size __aw_msvcrt__setjmp, .-__aw_msvcrt__setjmp\n"
        ".globl __aw_msvcrt__setjmp3\n"
        ".type __aw_msvcrt__setjmp3,@function\n"
        "__aw_msvcrt__setjmp3:\n" SETJMP_SAVE
        "\tlea 12(%esp), %eax\n\tpush %eax\n" /* the variadic arguments */
        "\tpush 12(%esp)\n"                   /* nargs (8(%esp) before the push above) */
        "\tpush %ecx\n"
        "\tcall aw_x86_setjmp_fill\n"
        "\tadd $12, %esp\n"
        "\txor %eax, %eax\n"
        "\tret\n"
        ".size __aw_msvcrt__setjmp3, .-__aw_msvcrt__setjmp3\n"
        /* restore a jump buffer: eax = value */
        ".globl aw_x86_longjmp_restore\n"
        ".type aw_x86_longjmp_restore,@function\n"
        "aw_x86_longjmp_restore:\n"
        "\tmov 4(%esp), %ecx\n"
        "\tmov 8(%esp), %eax\n"
        "\tmov 0(%ecx), %ebp\n\tmov 4(%ecx), %ebx\n\tmov 8(%ecx), %edi\n\tmov 12(%ecx), %esi\n"
        "\tmov 16(%ecx), %esp\n"
        "\tjmp *20(%ecx)\n"
        ".size aw_x86_longjmp_restore, .-aw_x86_longjmp_restore\n");
void __aw_msvcrt__setjmp(void);
void __aw_msvcrt__setjmp3(void);
AW_EXPORT_ENTRY(msvcrt, "_setjmp", __aw_msvcrt__setjmp)
AW_EXPORT_ENTRY(msvcrt, "_setjmp3", __aw_msvcrt__setjmp3)
void AWCDECL aw_x86_longjmp_restore(const JUMP_BUFFER *b, int val) __attribute__((noreturn));

APICC(msvcrt, AWCDECL, void, longjmp, (JUMP_BUFFER * b, int val))
{
    REG *reg = (REG *)(uintptr_t)b->Registration;
    if (reg && reg != REG_END && fs0_get() != reg) {
        CONTEXT ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.Eip = b->Eip;
        unwind_to(reg, NULL, &ctx);
        fs0_set(reg);
    }
    if (reg && reg != REG_END) {
        if (b->Cookie == JMP_COOKIE && b->UnwindFunc)
            ((void(WINAPI *)(JUMP_BUFFER *))(uintptr_t)b->UnwindFunc)(b);
        else if ((int)b->TryLevel != -1)
            local_unwind((EH_REG *)reg, (const SCOPE *)((EH_REG *)reg)->scopetable, (int)b->TryLevel, -1);
    }
    aw_x86_longjmp_restore(b, val ? val : 1);
}

/* the unwind functions _setjmp3 records for longjmp (stdcall: they take the jump buffer) */
API(msvcrt, void, _seh_longjmp_unwind, (JUMP_BUFFER * b))
{
    EH_REG *r = (EH_REG *)(uintptr_t)b->Registration;
    local_unwind(r, (const SCOPE *)r->scopetable, (int)b->TryLevel, -1);
}
API(msvcrt, void, _seh_longjmp_unwind4, (JUMP_BUFFER * b))
{
    EH_REG *r = (EH_REG *)(uintptr_t)b->Registration;
    const EH4_TABLE *t = (const EH4_TABLE *)((uintptr_t)r->scopetable ^ b->UnwindData[0]);
    local_unwind(r, t->scope, (int)b->TryLevel, -2);
}

/* ---- host signals ---------------------------------------------------------------------------- */
/* The frame put below the faulting esp for the dispatcher to run on the thread's own stack. */
typedef struct {
    void *ret;  /* fake return address of aw_x86_seh_signal_entry's C callee */
    void *arg;  /* -> this frame */
    EXCEPTION_RECORD rec;
    CONTEXT ctx;
    int sig, winsig;
} SIGFRAME;

static void ctx_from_uc(const ucontext_t *uc, CONTEXT *c)
{
    const greg_t *g = uc->uc_mcontext.gregs;
    memset(c, 0, sizeof *c);
    c->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS;
    c->Eax = g[REG_EAX];
    c->Ecx = g[REG_ECX];
    c->Edx = g[REG_EDX];
    c->Ebx = g[REG_EBX];
    c->Esp = g[REG_ESP];
    c->Ebp = g[REG_EBP];
    c->Esi = g[REG_ESI];
    c->Edi = g[REG_EDI];
    c->Eip = g[REG_EIP];
    c->EFlags = g[REG_EFL];
    c->SegCs = g[REG_CS] & 0xffff;
    c->SegSs = g[REG_SS] & 0xffff;
    c->SegDs = g[REG_DS] & 0xffff;
    c->SegEs = g[REG_ES] & 0xffff;
    c->SegFs = g[REG_FS] & 0xffff;
    c->SegGs = g[REG_GS] & 0xffff;
    const uint8_t *fp = (const uint8_t *)uc->uc_mcontext.fpregs;
    if (fp) {
        memcpy(&c->FloatSave, fp, 112); /* the i386 signal frame starts with the FSAVE image */
        c->ContextFlags |= CONTEXT_FLOATING_POINT;
        if (*(const uint16_t *)(fp + 110) != 0xffff) { /* magic: an FXSAVE image follows */
            memcpy(c->ExtendedRegisters, fp + 112, 512);
            c->ContextFlags |= CONTEXT_EXTENDED_REGISTERS;
        }
    }
}

/* ---- the context of a suspended thread (SuspendThread, Get/SetThreadContext: sync.c) ---------- */
size_t aw_ctx_size(void) { return sizeof(CONTEXT); }

int aw_ctx_capture(const void *uc, void *out)
{
    ctx_from_uc(uc, out);
    return 1;
}

/* the integer and control registers of a changed context; the FPU state is left as it was */
void aw_ctx_apply(const void *ctx, void *uc)
{
    const CONTEXT *c = ctx;
    greg_t *g = ((ucontext_t *)uc)->uc_mcontext.gregs;
    g[REG_EAX] = c->Eax;
    g[REG_ECX] = c->Ecx;
    g[REG_EDX] = c->Edx;
    g[REG_EBX] = c->Ebx;
    g[REG_ESP] = c->Esp;
    g[REG_EBP] = c->Ebp;
    g[REG_ESI] = c->Esi;
    g[REG_EDI] = c->Edi;
    g[REG_EIP] = c->Eip;
    g[REG_EFL] = c->EFlags;
}

/* copy the parts of a context that flags select */
static void ctx_copy_parts(CONTEXT *d, const CONTEXT *s, DWORD f)
{
    if ((f & CONTEXT_CONTROL) == CONTEXT_CONTROL) {
        d->Ebp = s->Ebp;
        d->Eip = s->Eip;
        d->SegCs = s->SegCs;
        d->EFlags = s->EFlags;
        d->Esp = s->Esp;
        d->SegSs = s->SegSs;
    }
    if ((f & CONTEXT_INTEGER) == CONTEXT_INTEGER)
        memcpy(&d->Edi, &s->Edi, 6 * sizeof(DWORD)); /* Edi, Esi, Ebx, Edx, Ecx, Eax */
    if ((f & CONTEXT_SEGMENTS) == CONTEXT_SEGMENTS)
        memcpy(&d->SegGs, &s->SegGs, 4 * sizeof(DWORD));
    if ((f & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT)
        d->FloatSave = s->FloatSave;
    if ((f & CONTEXT_EXTENDED_REGISTERS) == CONTEXT_EXTENDED_REGISTERS)
        memcpy(d->ExtendedRegisters, s->ExtendedRegisters, sizeof d->ExtendedRegisters);
}

void aw_ctx_get(void *dst, const void *src)
{
    CONTEXT *d = dst;
    const CONTEXT *s = src;
    DWORD f = d->ContextFlags;
    ctx_copy_parts(d, s, f);
    if ((f & (CONTEXT_i386 | 0x10)) == (CONTEXT_i386 | 0x10)) /* CONTEXT_DEBUG_REGISTERS */
        d->Dr0 = d->Dr1 = d->Dr2 = d->Dr3 = d->Dr6 = d->Dr7 = 0;
    d->ContextFlags = f & (s->ContextFlags | CONTEXT_i386 | 0x10);
}

void aw_ctx_set(void *dst, const void *src)
{
    const CONTEXT *s = src;
    ctx_copy_parts(dst, s, s->ContextFlags);
}

/* GetThreadContext on the calling thread: the registers at this call */
void aw_ctx_self(void *dst)
{
    CONTEXT here;
    memset(&here, 0, sizeof here);
    here.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    __asm__ volatile("mov %%ebp, %0\n\tmov %%esp, %1\n\tcall 1f\n1:\tpop %2"
                     : "=m"(here.Ebp), "=m"(here.Esp), "=r"(here.Eip));
    aw_ctx_get(dst, &here);
}

static __thread uintptr_t inplace_eip;
static __thread int inplace_count;

void aw_x86_seh_signal_c(SIGFRAME *f) __attribute__((used, noreturn));
void aw_x86_seh_signal_c(SIGFRAME *f)
{
    EXCEPTION_RECORD *rec = &f->rec;
    CONTEXT *ctx = &f->ctx;
    if (depth_enter(f) > DEPTH_MAX) {
        report_unhandled(rec, ctx);
        _exit((int)rec->ExceptionCode);
    }
    int resumed = dispatch(rec, ctx);
    if (!resumed) {
        EXCEPTION_POINTERS ep = {rec, ctx};
        resumed = top_filter(&ep) == EXC_CONTINUE_EXECUTION;
    }
    depth_leave();
    if (resumed) {
        inplace_eip = ctx->Eip == (uintptr_t)rec->ExceptionAddress ? ctx->Eip : 0;
        aw_x86_restore_context(ctx);
    }
    /* the C runtime's signal() handler (if the program installed one) runs before the report */
    (void)aw_msvcrt_fault_signal(f->winsig);
    report_unhandled(rec, ctx);
    fflush(NULL);
    _exit((int)rec->ExceptionCode);
}

__asm__(".text\n"
        ".globl aw_x86_seh_signal_entry\n"
        ".type aw_x86_seh_signal_entry,@function\n"
        "aw_x86_seh_signal_entry:\n"
        "\t.cfi_startproc\n\t.cfi_undefined eip\n"
        "\tcld\n"
        "\tcall aw_x86_seh_signal_c\n" /* (esp) holds the SIGFRAME pointer as its argument */
        "\tint3\n"
        "\t.cfi_endproc\n"
        ".size aw_x86_seh_signal_entry, .-aw_x86_seh_signal_entry\n");

int aw_seh_signal(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
    if (sig == SIGSEGV && aw_kusd_fault(si->si_addr))
        return 1; /* first read of KUSER_SHARED_DATA: the page is filled and readable now */
    uint32_t code;
    int winsig;
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t esp = uc->uc_mcontext.gregs[REG_ESP], eip = uc->uc_mcontext.gregs[REG_EIP];
    /* the thread's stack: growth through its guard page needs no handler (k32_stack.c) */
    int stk = sig == SIGSEGV ? aw_stack_fault(addr, eip) : 0;
    if (stk == 1)
        return 1;
    if (stk == 4)
        stk = -1; /* the stack's own committed page: never an overflow */
    switch (sig) {
    case SIGSEGV:
    case SIGBUS:
        code = STATUS_ACCESS_VIOLATION;
        if (stk == 2)
            code = STATUS_STACK_OVERFLOW;
        else if (stk <= 0 && sig == SIGSEGV && aw_vmem_guard_fault(addr))
            code = STATUS_GUARD_PAGE_VIOLATION; /* the page is accessible again (one-shot) */
        /* not a Win32 stack (a fiber's): a fault just below the stack pointer is its guard page */
        else if (!stk && addr < esp + 0x1000 && addr + 0x10000 >= esp)
            code = STATUS_STACK_OVERFLOW;
        winsig = 11;
        /* int 3 and other privileged instructions also arrive as SIGSEGV (si_code SI_KERNEL) */
        if (si->si_code == SI_KERNEL && aw_mod_find_addr(eip) >= 0) {
            const uint8_t *ip = (const uint8_t *)eip;
            if (ip[0] == 0xcd && ip[1] == 0x29) { /* __fastfail */
                fprintf(stderr, "[anywin] fast fail (__fastfail code %u) at %p: process terminated\n",
                        (unsigned)uc->uc_mcontext.gregs[REG_ECX], (void *)eip);
                fflush(NULL);
                _exit((int)STATUS_STACK_BUFFER_OVERRUN);
            }
            if (ip[0] == 0xf4 || ip[0] == 0xfa || ip[0] == 0xfb || ip[0] == 0xe4 || ip[0] == 0xe6 || ip[0] == 0xec ||
                ip[0] == 0xee)
                code = STATUS_PRIVILEGED_INSTRUCTION;
        }
        break;
    case SIGFPE:
        winsig = 8;
        switch (si->si_code) {
        case FPE_INTDIV: code = 0xC0000094u; break;
        case FPE_INTOVF: code = 0xC0000095u; break;
        case FPE_FLTDIV: code = 0xC000008Eu; break;
        case FPE_FLTOVF: code = 0xC0000091u; break;
        case FPE_FLTUND: code = 0xC0000093u; break;
        case FPE_FLTRES: code = 0xC000008Fu; break;
        case FPE_FLTINV: code = 0xC0000090u; break;
        case FPE_FLTSUB: code = 0xC000008Du; break;
        default: code = 0xC0000094u; break;
        }
        break;
    case SIGILL:
        code = STATUS_ILLEGAL_INSTRUCTION;
        winsig = 4;
        break;
    case SIGTRAP:
        code = 0x80000003u; /* STATUS_BREAKPOINT */
        winsig = 5;
        break;
    default:
        return 0;
    }
    if (eip == inplace_eip) {
        if (++inplace_count > 64)
            return 0;
    } else {
        inplace_eip = 0;
        inplace_count = 0;
    }
    if (code == STATUS_STACK_OVERFLOW && stk != 2) {
        /* no room to dispatch on the faulting stack (a Win32 stack has its host headroom for it) */
        CONTEXT c;
        ctx_from_uc(uc, &c);
        EXCEPTION_RECORD r = {code, EXC_NONCONTINUABLE, NULL, (void *)eip, 0, {0}};
        report_unhandled(&r, &c);
        fflush(NULL);
        _exit((int)code);
    }

    /* the dispatcher's frame, below the faulting esp (Windows x86 code has no red zone) */
    uintptr_t sp = (esp - sizeof(SIGFRAME) - 64) & ~(uintptr_t)15;
    SIGFRAME *f = (SIGFRAME *)sp;
    memset(f, 0, sizeof *f);
    f->arg = f;
    f->sig = sig;
    f->winsig = winsig;
    ctx_from_uc(uc, &f->ctx);
    if (sig == SIGTRAP && eip > 0 && ((const uint8_t *)eip)[-1] == 0xcc)
        eip--; /* int 3: Windows reports the breakpoint instruction itself */
    f->rec.ExceptionCode = code;
    f->rec.ExceptionAddress = (void *)eip;
    if (code == STATUS_ACCESS_VIOLATION || code == STATUS_STACK_OVERFLOW || code == STATUS_GUARD_PAGE_VIOLATION) {
        f->rec.NumberParameters = 2;
        f->rec.ExceptionInformation[0] = (uc->uc_mcontext.gregs[REG_ERR] & 2) ? 1 : 0;
        f->rec.ExceptionInformation[1] = addr;
        if (addr == eip)
            f->rec.ExceptionInformation[0] = 8; /* EXCEPTION_EXECUTE_FAULT */
    }
    if (sig == SIGTRAP) {
        f->rec.NumberParameters = 1;
        f->ctx.Eip = (DWORD)eip;
    }
    /* resume in aw_x86_seh_signal_entry with esp at f->arg: its call stores the return address in
     * f->ret, so f is the argument of aw_x86_seh_signal_c */
    uc->uc_mcontext.gregs[REG_EIP] = (greg_t)(uintptr_t)aw_x86_seh_signal_entry;
    uc->uc_mcontext.gregs[REG_EFL] &= ~0x400; /* DF */
    uc->uc_mcontext.gregs[REG_ESP] = (greg_t)(uintptr_t)&f->arg;
    return 1;
}

void aw_crash_report(int sig, siginfo_t *si, void *uc_);

static void seh_fault(int sig, siginfo_t *si, void *uc)
{
    if (aw_seh_signal(sig, si, uc))
        return;
    fprintf(stderr, "[anywin] fault %d not handled\n", sig);
    aw_crash_report(sig, si, uc);
    signal(sig, SIG_DFL);
    raise(sig);
}

void aw_seh_init(void)
{
    size_t sz = AW_SIGSTACK_SIZE;
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED) {
        ss.ss_sp = p;
        ss.ss_size = sz;
        sigaltstack(&ss, NULL);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = seh_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
}

/* x64 dynamic function tables (RtlAddFunctionTable) do not exist on x86 */
int aw_seh_add_function_table(const void *table, uint32_t count, uint64_t base)
{
    (void)table;
    (void)count;
    (void)base;
    return 0;
}
int aw_seh_delete_function_table(const void *table)
{
    (void)table;
    return 0;
}
