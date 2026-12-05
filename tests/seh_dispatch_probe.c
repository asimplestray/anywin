/* Exception dispatch details that a managed runtime (and MSVC's own C++ runtime) relies on.
 * Each case prints PASS/FAIL lines; the last line is "done fails=N". x86-64 only.
 *  1. RtlUnwindEx with a STATUS_UNWIND_CONSOLIDATE record: the callback in ExceptionInformation[0]
 *     runs once the target frame is reached, below the frames being unwound (the record in the
 *     thrower's frame is still intact), and execution continues at the address it returns, in the
 *     target frame's context. RtlRestoreContext with such a record does the same.
 *  2. A fault's handlers run on the thread's own stack (inside the TEB's stack bounds, below the
 *     faulting stack pointer), and a handler that continues execution gets every register back
 *     exactly (r11 included).
 *  3. A fault inside a vectored handler is dispatched too (nested).
 *  4. A handler that leaves the dispatch on its own (restoring registers itself, never returning)
 *     leaves no stale state behind: later faults are dispatched as usual, many times over.
 *  5. RaiseException: the context handlers see starts inside RaiseException (not in the calling
 *     module), one unwind step from it reaches the caller, and continuing execution returns from
 *     RaiseException.
 *  6. Unwinding from inside a frame-based handler (RtlCaptureContext, RtlLookupFunctionEntry,
 *     RtlVirtualUnwind) goes through the dispatcher to the faulting function.
 *  7. ExitThread: a thread whose procedure returns with a clobbered rbp, and one that calls
 *     ExitThread from nested calls, both end cleanly with their exit codes. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, what)                                                                                     \
    do {                                                                                                   \
        if (c)                                                                                             \
            printf("PASS %s\n", what);                                                                     \
        else {                                                                                             \
            printf("FAIL %s\n", what);                                                                     \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)



/* ---- assembly helpers ------------------------------------------------------------------------ */
/* fault_r11(): r11 = 0x55667788, faults at fault_r11_insn (rax = 0), returns r11 at fault_r11_after.
 * fault_nested(): faults at fault_nested_insn, returns at fault_nested_after (eax = 7).
 * consolidate_landing: entered with the target frame's rsp (16-byte aligned at a call site): calls
 *     consolidate_landed(), which never returns.
 * seh_fault_func(): a function with a frame-based handler (frame_handler) that faults at
 *     seh_fault_insn; the handler continues at seh_fault_after.
 * bad_rbp_thread(p): returns 0 with rbp clobbered (a broken procedure; the thread must still end). */
extern char fault_r11_insn[], fault_r11_after[], fault_nested_insn[], fault_nested_after[];
extern char seh_fault_begin[], seh_fault_insn[], seh_fault_after[], seh_fault_end[];
extern char consolidate_landing[];
unsigned long long fault_r11(void);
int fault_nested(void);
int seh_fault_func(void);
DWORD WINAPI bad_rbp_thread(void *p);
EXCEPTION_DISPOSITION frame_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, void *dc);
__asm__(".text\n"
        ".globl fault_r11\n"
        "fault_r11:\n"
        "\tmov $0x55667788, %r11\n"
        "\txor %eax, %eax\n"
        ".globl fault_r11_insn\n"
        "fault_r11_insn:\n"
        "\tmovl (%rax), %eax\n"
        ".globl fault_r11_after\n"
        "fault_r11_after:\n"
        "\tmov %r11, %rax\n"
        "\tret\n"
        ".globl fault_nested\n"
        "fault_nested:\n"
        "\txor %eax, %eax\n"
        ".globl fault_nested_insn\n"
        "fault_nested_insn:\n"
        "\tmovl 8(%rax), %eax\n"
        ".globl fault_nested_after\n"
        "fault_nested_after:\n"
        "\tmov $7, %eax\n"
        "\tret\n"
        ".globl consolidate_landing\n"
        "consolidate_landing:\n"
        "\tsub $32, %rsp\n"
        "\tcall consolidate_landed\n"
        "\tint3\n"
        ".globl bad_rbp_thread\n"
        "bad_rbp_thread:\n"
        "\tmov $0x1234, %rbp\n"
        "\txor %eax, %eax\n"
        "\tret\n"
        ".globl seh_fault_func\n"
        ".def seh_fault_func; .scl 2; .type 32; .endef\n"
        ".seh_proc seh_fault_func\n"
        "seh_fault_func:\n"
        ".globl seh_fault_begin\n"
        "seh_fault_begin:\n"
        "\tsub $40, %rsp\n"
        "\t.seh_stackalloc 40\n"
        "\t.seh_endprologue\n"
        "\t.seh_handler frame_handler, @except\n"
        "\txor %eax, %eax\n"
        ".globl seh_fault_insn\n"
        "seh_fault_insn:\n"
        "\tmovl (%rax), %eax\n"
        ".globl seh_fault_after\n"
        "seh_fault_after:\n"
        "\tmov $5, %eax\n"
        "\tadd $40, %rsp\n"
        "\tret\n"
        ".globl seh_fault_end\n"
        "seh_fault_end:\n"
        "\tnop\n"
        ".seh_endproc\n");

/* ---- 1. consolidation ------------------------------------------------------------------------ */
static volatile int cons_stage, cons_marker_ok, cons_below;
static volatile ULONG_PTR cons_thrower_sp;
static void (*cons_next)(void);

void consolidate_landed(void)
{
    cons_stage = 2;
    cons_next(); /* never returns */
}

static void *WINAPI cons_callback(EXCEPTION_RECORD *rec)
{
    char here;
    cons_stage = 1;
    cons_marker_ok = rec->NumberParameters >= 2 && rec->ExceptionInformation[1] == 0xC0DEC0DE;
    cons_below = (ULONG_PTR)&here < cons_thrower_sp; /* the unwound frames are still in place */
    return consolidate_landing;
}

static void cons_record(EXCEPTION_RECORD *rec)
{
    memset(rec, 0, sizeof *rec);
    rec->ExceptionCode = STATUS_UNWIND_CONSOLIDATE;
    rec->NumberParameters = 2;
    rec->ExceptionInformation[0] = (ULONG_PTR)cons_callback;
    rec->ExceptionInformation[1] = 0xC0DEC0DE;
}

/* the establisher frame of the function that calls this one */
static __attribute__((noinline)) ULONG64 establisher_of_caller(void)
{
    CONTEXT c;
    RtlCaptureContext(&c);
    ULONG64 est = 0;
    for (int i = 0; i < 2; i++) {
        ULONG64 base;
        void *hd;
        RUNTIME_FUNCTION *rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (!rf)
            return 0;
        RtlVirtualUnwind(0, base, c.Rip, rf, &c, &hd, &est, NULL);
    }
    return est;
}

static __attribute__((noinline)) void cons_thrower(ULONG64 target)
{
    EXCEPTION_RECORD rec;
    CONTEXT scratch;
    cons_record(&rec);
    cons_thrower_sp = (ULONG_PTR)&rec;
    RtlUnwindEx((void *)target, (void *)0xbad0, &rec, NULL, &scratch, NULL);
    cons_stage = -1; /* RtlUnwindEx returned: wrong */
}

static __attribute__((noinline)) void cons_middle(ULONG64 target)
{
    cons_thrower(target);
    cons_stage = -2;
}

static void case_restore(void);
static void case_rest(void);

static __attribute__((noinline)) void case_unwind(void)
{
    ULONG64 est = establisher_of_caller();
    CHECK(est != 0, "consolidate: the target frame is found");
    cons_next = case_restore;
    cons_middle(est);
    CHECK(0, "consolidate: RtlUnwindEx does not come back");
    case_restore();
}

static void case_restore(void)
{
    CHECK(cons_stage == 2, "consolidate (RtlUnwindEx): the callback ran and execution continued at its address");
    CHECK(cons_marker_ok, "consolidate (RtlUnwindEx): the callback got the record");
    CHECK(cons_below, "consolidate (RtlUnwindEx): the callback ran below the unwound frames");
    cons_stage = 0;
    cons_next = case_rest;
    static CONTEXT ctx;
    EXCEPTION_RECORD rec;
    cons_record(&rec);
    cons_thrower_sp = (ULONG_PTR)&rec + 0x100000; /* not checked for this path */
    RtlCaptureContext(&ctx);
    if (cons_stage == 0)
        RtlRestoreContext(&ctx, &rec);
    CHECK(0, "consolidate: RtlRestoreContext does not come back");
    case_rest();
}

/* ---- 2-4. faults --------------------------------------------------------------------------- */
static volatile int veh_on_stack, veh_below, veh_nested_seen, veh_mode;
static void *jump_buf[5];

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    CONTEXT *c = ep->ContextRecord;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (c->Rip == (DWORD64)fault_r11_insn) {
        char here;
        NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
        veh_on_stack = (ULONG_PTR)&here < (ULONG_PTR)tib->StackBase && (ULONG_PTR)&here >= (ULONG_PTR)tib->StackLimit;
        veh_below = (ULONG_PTR)&here < c->Rsp;
        if (veh_mode == 1)
            veh_nested_seen = fault_nested() == 7; /* a fault inside this handler */
        if (veh_mode == 2)
            __builtin_longjmp(jump_buf, 1); /* leave the dispatch without returning */
        if (c->R11 != 0x55667788)
            return EXCEPTION_CONTINUE_SEARCH;
        c->R11 = 0x1122;
        c->Rip = (DWORD64)fault_r11_after;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (c->Rip == (DWORD64)fault_nested_insn) {
        c->Rip = (DWORD64)fault_nested_after;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- 5. RaiseException ------------------------------------------------------------------------ */
static volatile int raise_outside, raise_addr_ok, raise_unwinds_to_caller;
static volatile ULONG64 raise_caller_lo, raise_caller_hi;

static LONG CALLBACK veh_raise(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != 0xE0001234u)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT c = *ep->ContextRecord;
    raise_outside = !(c.Rip >= raise_caller_lo && c.Rip < raise_caller_hi);
    raise_addr_ok = (ULONG64)ep->ExceptionRecord->ExceptionAddress == c.Rip;
    ULONG64 base, est;
    void *hd;
    RUNTIME_FUNCTION *rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
    if (rf) {
        RtlVirtualUnwind(0, base, c.Rip, rf, &c, &hd, &est, NULL);
        raise_unwinds_to_caller = c.Rip >= raise_caller_lo && c.Rip < raise_caller_hi;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static __attribute__((noinline)) int raiser(void)
{
    RaiseException(0xE0001234u, 0, 0, NULL);
    return 42;
}

/* ---- 6. unwinding from a frame handler ---------------------------------------------------------- */
static volatile int handler_reached_func;

EXCEPTION_DISPOSITION frame_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, void *dc)
{
    (void)frame;
    (void)dc;
    if (rec->ExceptionFlags & 0x66) /* unwinding */
        return ExceptionContinueSearch;
    CONTEXT c;
    RtlCaptureContext(&c);
    for (int i = 0; i < 16 && c.Rip; i++) {
        if (c.Rip >= (DWORD64)seh_fault_begin && c.Rip < (DWORD64)seh_fault_end) {
            handler_reached_func = 1;
            break;
        }
        ULONG64 base, est;
        void *hd;
        RUNTIME_FUNCTION *rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (!rf)
            break;
        RtlVirtualUnwind(0, base, c.Rip, rf, &c, &hd, &est, NULL);
    }
    ctx->Rip = (DWORD64)seh_fault_after;
    return ExceptionContinueExecution;
}

/* ---- 7. ExitThread ---------------------------------------------------------------------------- */
static __attribute__((noinline)) void exit_deep(volatile int n)
{
    if (n)
        exit_deep(n - 1);
    ExitThread(7);
}
static DWORD WINAPI exit_thread(void *p)
{
    (void)p;
    exit_deep(5);
    return 1;
}

static void case_rest(void)
{
    CHECK(cons_stage == 2, "consolidate (RtlRestoreContext): the callback ran and execution continued at its address");
    CHECK(cons_marker_ok, "consolidate (RtlRestoreContext): the callback got the record");
    void *h = AddVectoredExceptionHandler(1, veh);
    CHECK(fault_r11() == 0x1122, "fault: a continued context gets every register (r11 set by the handler)");
    CHECK(veh_on_stack, "fault: the handler runs on the thread's own stack (TEB bounds)");
    CHECK(veh_below, "fault: the handler runs below the faulting stack pointer");

    veh_mode = 1;
    CHECK(fault_r11() == 0x1122 && veh_nested_seen, "fault: a fault inside a handler is dispatched (nested)");

    veh_mode = 2;
    int left = 0;
    for (int i = 0; i < 40; i++)
        if (__builtin_setjmp(jump_buf) == 0)
            fault_r11();
        else
            left++;
    veh_mode = 0;
    CHECK(left == 40, "fault: a handler can leave the dispatch without returning, 40 times");
    CHECK(fault_r11() == 0x1122, "fault: dispatch works after handlers left it without returning");
    RemoveVectoredExceptionHandler(h);

    ULONG64 rbase;
    RUNTIME_FUNCTION *rrf = RtlLookupFunctionEntry((ULONG64)raiser, &rbase, NULL);
    CHECK(rrf != NULL, "RaiseException: the caller has unwind data");
    raise_caller_lo = rrf ? rbase + rrf->BeginAddress : 1;
    raise_caller_hi = rrf ? rbase + rrf->EndAddress : 0;
    h = AddVectoredExceptionHandler(1, veh_raise);
    CHECK(raiser() == 42, "RaiseException: continuing execution returns from RaiseException");
    CHECK(raise_outside, "RaiseException: the context starts inside RaiseException, not in its caller");
    CHECK(raise_addr_ok, "RaiseException: ExceptionAddress is the context's Rip");
    CHECK(raise_unwinds_to_caller, "RaiseException: one unwind step from the context reaches the caller");
    RemoveVectoredExceptionHandler(h);

    CHECK(seh_fault_func() == 5, "frame handler: continues execution after the fault");
    CHECK(handler_reached_func, "frame handler: an unwind from inside it reaches the faulting function");

    DWORD code = 99;
    HANDLE t = CreateThread(NULL, 0, bad_rbp_thread, NULL, 0, NULL);
    CHECK(t && WaitForSingleObject(t, 10000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code) && code == 0,
          "ExitThread: a procedure returning with a clobbered rbp ends cleanly");
    t = CreateThread(NULL, 0, exit_thread, NULL, 0, NULL);
    CHECK(t && WaitForSingleObject(t, 10000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code) && code == 7,
          "ExitThread: called from nested calls, ends the thread with its code");

    printf("done fails=%d\n", fails);
    fflush(stdout);
    ExitProcess(fails ? 1 : 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    case_unwind();
    return 0;
}
