/* anywin runtime - structured exception handling (S8).
 *
 * Windows x64 model over the PE image's own unwind tables (.pdata/.xdata):
 *   - RtlLookupFunctionEntry / RtlVirtualUnwind (UNWIND_INFO v1/v2, handler flags, chained info,
 *     machine frames)
 *   - vectored exception and continue handlers (AddVectoredExceptionHandler), called first
 *   - __C_specific_handler (C scope tables: __try/__except filters and __finally funclets)
 *   - RaiseException, UnhandledExceptionFilter (the filter itself is stored by kernel32)
 *   - host signals (SIGSEGV/SIGBUS/SIGFPE/SIGILL) converted to EXCEPTION_RECORD + CONTEXT;
 *     a handled exception resumes by rewriting the ucontext, an unhandled one returns 0 so
 *     start.c prints its RIP/RVA crash report.
 * Frames outside the PE image (runtime C code) carry no unwind data: the walk stops there.
 */
#include "aw.h"
#include "modules.h"
#include "k32.h"
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

extern int aw_msvcrt_fault_signal(int ws);
extern void cxx_seh_caught(const void *rec); /* cxx_except.c */
extern void WINAPI __aw_kernel32_ExitProcess(UINT);
extern const char __aw_image_size[];

/* ---- Windows structures (x64 layout) ---------------------------------- */
#define EXC_CONTINUE_EXECUTION (-1)
#define EXC_CONTINUE_SEARCH 0
#define EXC_EXECUTE_HANDLER 1
#define EXC_NONCONTINUABLE 0x1
#define EXC_UNWINDING 0x2
#define CTX_FULL 0x10000bu /* CONTEXT_AMD64 | CONTROL | INTEGER | FLOATING_POINT */
#define UNW_FLAG_EHANDLER 0x1
#define UNW_FLAG_UHANDLER 0x2
#define UNW_FLAG_CHAININFO 0x4
#define STATUS_ACCESS_VIOLATION 0xC0000005u
#define STATUS_STACK_OVERFLOW 0xC00000FDu
#define STATUS_GUARD_PAGE_VIOLATION 0x80000001u
int aw_stack_fault(uintptr_t addr, uintptr_t pc); /* k32_stack.c */
int aw_vmem_guard_fault(uintptr_t addr);          /* k32_mem.c */
#define STATUS_ILLEGAL_INSTRUCTION 0xC000001Du
#define STATUS_STACK_BUFFER_OVERRUN 0xC0000409u

typedef struct {
    uint32_t BeginAddress, EndAddress, UnwindData;
} RUNTIME_FUNCTION;

typedef struct {
    uint64_t P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
    uint32_t ContextFlags, MxCsr;
    uint16_t SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
    uint32_t EFlags;
    uint64_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    /* Rax..R15 are consecutive and follow the x64 register numbering (see reg_of) */
    uint64_t Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15;
    uint64_t Rip;
    uint8_t FltSave[512]; /* FXSAVE layout: XMM0 at +0xa0 (CONTEXT +0x1a0) */
    uint8_t VectorRegister[26][16];
    uint64_t VectorControl, DebugControl, LastBranchToRip, LastBranchFromRip, LastExceptionToRip,
        LastExceptionFromRip;
} __attribute__((aligned(16))) CONTEXT;

typedef struct {
    uint32_t ExceptionCode, ExceptionFlags;
    void *ExceptionRecord;
    void *ExceptionAddress;
    uint32_t NumberParameters, pad;
    uint64_t ExceptionInformation[15];
} EXCEPTION_RECORD;

typedef struct {
    EXCEPTION_RECORD *ExceptionRecord;
    CONTEXT *ContextRecord;
} EXCEPTION_POINTERS;

typedef struct {
    uint64_t ControlPc, ImageBase;
    RUNTIME_FUNCTION *FunctionEntry;
    uint64_t EstablisherFrame, TargetIp;
    CONTEXT *ContextRecord;
    void *LanguageHandler, *HandlerData, *HistoryTable;
    uint32_t ScopeIndex, Fill0;
    uint32_t ControlPcIsUnwind;
    uint32_t TargetFrameSet; /* set by __C_specific_handler when a filter picks __except */
    uint64_t TargetFrame;
} DISPATCHER_CONTEXT;

typedef struct {
    uint32_t BeginAddress, EndAddress, HandlerAddress, JumpTarget;
} SCOPE_ENTRY;

typedef int(WINAPI *lang_handler_fn)(EXCEPTION_RECORD *, uint64_t, CONTEXT *, DISPATCHER_CONTEXT *);
typedef void(WINAPI *finally_fn)(uint64_t abnormal, uint64_t frame);
typedef int32_t(WINAPI *filter_fn)(EXCEPTION_POINTERS *, uint64_t frame);

/* ---- unwind tables of the module (embedded PE image) that contains a pc ----------------- */
typedef struct {
    uint64_t base;
    const RUNTIME_FUNCTION *pdata;
    size_t n;
} IMG;

/* dynamic function tables: code outside any module, e.g. JIT output.
 *   - RtlAddFunctionTable (stk_kernel.c): a fixed table, identified by its address.
 *   - RtlAddGrowableFunctionTable (below): the caller keeps the array, sorted, and appends to it,
 *     publishing each new count with RtlGrowFunctionTable; identified by a handle (the record).
 *   - RtlInstallFunctionTableCallback (below): a range whose entries a callback hands out one pc
 *     at a time (a managed runtime's code heaps); identified by the TableIdentifier (low bits 3).
 * A table covers [lo, hi): the growable range as given, or the span of a fixed table's entries,
 * so a lookup skips tables whose range does not hold the pc. A JIT registers one table per code
 * chunk, so the list grows without a fixed limit. */
typedef RUNTIME_FUNCTION *(WINAPI *func_table_callback)(uint64_t pc, void *context);
typedef struct dyn_table {
    struct dyn_table *next;
    const RUNTIME_FUNCTION *tab; /* the TableIdentifier for a callback table */
    uint32_t n;
    uint64_t base, lo, hi;
    func_table_callback callback;
    void *context;
} dyn_table;
static dyn_table *dyn_list;
static pthread_mutex_t dyn_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int dyn_count; /* registered tables: lets the common lookup skip the lock */

static dyn_table *dyn_add(const RUNTIME_FUNCTION *table, uint32_t count, uint64_t base, uint64_t lo, uint64_t hi)
{
    dyn_table *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->tab = table;
    t->n = count;
    t->base = base;
    t->lo = lo;
    t->hi = hi;
    pthread_mutex_lock(&dyn_lock);
    t->next = dyn_list;
    dyn_list = t;
    dyn_count++;
    pthread_mutex_unlock(&dyn_lock);
    return t;
}

/* unlink the record that matches (by record when rec is set, else by table address) */
static int dyn_remove(const dyn_table *rec, const void *table)
{
    dyn_table *gone = NULL;
    pthread_mutex_lock(&dyn_lock);
    for (dyn_table **pp = &dyn_list; *pp; pp = &(*pp)->next)
        if (rec ? *pp == rec : (*pp)->tab == table) {
            gone = *pp;
            *pp = gone->next;
            dyn_count--;
            break;
        }
    pthread_mutex_unlock(&dyn_lock);
    free(gone);
    return gone != NULL;
}

int aw_seh_add_function_table(const void *table, uint32_t count, uint64_t base)
{
    const RUNTIME_FUNCTION *t = table;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t k = 0; k < count; k++) {
        if (base + t[k].BeginAddress < lo)
            lo = base + t[k].BeginAddress;
        if (base + t[k].EndAddress > hi)
            hi = base + t[k].EndAddress;
    }
    return dyn_add(t, count, base, lo, hi) != NULL;
}

int aw_seh_delete_function_table(const void *table)
{
    return dyn_remove(NULL, table);
}

static int dyn_img_of(uint64_t pc, IMG *im)
{
    int found = 0;
    func_table_callback cb = NULL;
    void *cb_ctx = NULL;
    uint64_t cb_base = 0;
    pthread_mutex_lock(&dyn_lock);
    for (const dyn_table *d = dyn_list; d && !found; d = d->next) {
        if (pc < d->lo || pc >= d->hi)
            continue;
        if (d->callback) { /* asked outside the lock: the callback takes the JIT's own locks */
            cb = d->callback;
            cb_ctx = d->context;
            cb_base = d->base;
            break;
        }
        uint32_t rva = (uint32_t)(pc - d->base);
        for (uint32_t k = 0; k < d->n; k++)
            if (rva >= d->tab[k].BeginAddress && rva < d->tab[k].EndAddress) {
                im->base = d->base;
                im->pdata = d->tab;
                im->n = d->n;
                found = 1;
                break;
            }
    }
    pthread_mutex_unlock(&dyn_lock);
    if (cb) {
        /* the range is the callback's whether or not it knows the pc: no entry is a leaf frame */
        RUNTIME_FUNCTION *rf = cb(pc, cb_ctx);
        im->base = cb_base;
        im->pdata = rf;
        im->n = rf ? 1 : 0;
        found = 1;
    }
    return found;
}

/* RtlInstallFunctionTableCallback: the entries of [base, base + length) come from callback(pc,
 * context), their RVAs relative to base. TableIdentifier must have its two low bits set; it is what
 * RtlDeleteFunctionTable takes. The out-of-process DLL (for debuggers) is not used. */
API(kernel32, uint8_t, RtlInstallFunctionTableCallback,
    (uint64_t id, uint64_t base, DWORD length, func_table_callback callback, void *context, const WCHAR *dll))
{
    (void)dll;
    if ((id & 3) != 3 || !length || !callback) {
        aw_set_last_error(87); /* ERROR_INVALID_PARAMETER */
        return 0;
    }
    dyn_table *t = dyn_add((const RUNTIME_FUNCTION *)(uintptr_t)id, 0, base, base, base + length);
    if (!t)
        return 0;
    t->context = context;
    __atomic_store_n(&t->callback, callback, __ATOMIC_RELEASE);
    return 1;
}

/* Windows 8+: RVAs are relative to RangeBase; returns an NTSTATUS */
API(ntdll, DWORD, RtlAddGrowableFunctionTable,
    (void **handle, RUNTIME_FUNCTION *table, DWORD count, DWORD max_count, uint64_t range_base, uint64_t range_end))
{
    if (!handle || !table || count > max_count || range_end <= range_base)
        return 0xC000000Du; /* STATUS_INVALID_PARAMETER */
    dyn_table *t = dyn_add(table, count, range_base, range_base, range_end);
    if (!t)
        return 0xC0000017u; /* STATUS_NO_MEMORY */
    *handle = t;
    return 0;
}

API(ntdll, void, RtlGrowFunctionTable, (void *handle, DWORD count))
{
    pthread_mutex_lock(&dyn_lock);
    for (dyn_table *d = dyn_list; d; d = d->next)
        if (d == handle) {
            d->n = count;
            break;
        }
    pthread_mutex_unlock(&dyn_lock);
}

API(ntdll, void, RtlDeleteGrowableFunctionTable, (void *handle))
{
    dyn_remove(handle, NULL);
}

static int img_of(uint64_t pc, IMG *im)
{
    if (dyn_count && dyn_img_of(pc, im)) /* dynamic tables take precedence, as in Windows */
        return 1;
    int i = aw_mod_find_addr(pc);
    const aw_module *m = i >= 0 ? aw_mod_get(i) : NULL;
    if (!m)
        return 0;
    im->base = m->base;
    im->pdata = m->pdata_rva ? (const RUNTIME_FUNCTION *)(uintptr_t)(m->base + m->pdata_rva) : NULL;
    im->n = m->pdata_rva ? m->pdata_size / sizeof(RUNTIME_FUNCTION) : 0;
    return 1;
}

/* binary search over the sorted .pdata for the function containing an image RVA */
static RUNTIME_FUNCTION *lookup_rva(const IMG *im, uint32_t rva)
{
    size_t lo = 0, hi = im->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (im->pdata[mid].BeginAddress <= rva)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return NULL;
    RUNTIME_FUNCTION *rf = (RUNTIME_FUNCTION *)&im->pdata[lo - 1];
    return rva < rf->EndAddress ? rf : NULL;
}

/* ---- unwinding ------------------------------------------------------------ */
/* register number (x64 encoding) -> CONTEXT slot */
static uint64_t *reg_of(CONTEXT *c, unsigned n) { return &c->Rax + n; }

static uint64_t *xmm_of(CONTEXT *c, unsigned n) { return (uint64_t *)(c->FltSave + 0xa0 + 16 * n); }

/* one UNWIND_CODE, decoded: a code occupies 1..3 slots of 16 bits */
typedef struct {
    uint32_t offset; /* CodeOffset: instruction end offset inside the prolog */
    uint32_t op, info;
    uint32_t val;    /* stack adjustment or memory offset, depending on op */
    uint32_t slots;
} UCODE;

static int decode_code(const uint16_t *codes, uint32_t count, uint32_t i, uint32_t version, UCODE *u)
{
    uint16_t s = codes[i];
    u->offset = s & 0xff;
    u->op = (s >> 8) & 0xf;
    u->info = (s >> 12) & 0xf;
    u->val = 0;
    u->slots = 1;
    if (i >= count)
        return 0;
    switch (u->op) {
    case 0: /* PUSH_NONVOL */
    case 3: /* SET_FPREG */
        break;
    case 1: /* ALLOC_LARGE */
        if (u->info == 0) {
            if (i + 1 >= count) return 0;
            u->val = (uint32_t)codes[i + 1] * 8;
            u->slots = 2;
        } else {
            if (i + 2 >= count) return 0;
            u->val = codes[i + 1] | ((uint32_t)codes[i + 2] << 16);
            u->slots = 3;
        }
        break;
    case 2: /* ALLOC_SMALL */
        u->val = u->info * 8 + 8;
        break;
    case 4: /* SAVE_NONVOL */
    case 8: /* SAVE_XMM128 */
        if (i + 1 >= count) return 0;
        u->val = (uint32_t)codes[i + 1] * (u->op == 4 ? 8 : 16);
        u->slots = 2;
        break;
    case 5: /* SAVE_NONVOL_FAR */
    case 9: /* SAVE_XMM128_FAR */
        if (i + 2 >= count) return 0;
        u->val = codes[i + 1] | ((uint32_t)codes[i + 2] << 16);
        u->slots = 3;
        break;
    case 6: /* EPILOG (version 2 only): describes an epilog, nothing to undo; one slot each */
        if (version != 2)
            return 0;
        break;
    case 10: /* PUSH_MACHFRAME: info 1 = an error code was pushed above the machine frame */
        break;
    default: /* SPARE and the version 1 meaning of 6/7 (SAVE_XMM, never emitted) */
        return 0;
    }
    return 1;
}

/* Undoes the prolog of the frame described by *c (its Rip is inside the function rf) and
 * leaves the caller's state in *c. est receives the establisher frame.
 * Chained unwind info (UNW_FLAG_CHAININFO), which MSVC emits for split and shrink-wrapped
 * functions (over a third of the entries of a large optimized DLL), is followed to the primary
 * entry: each piece undoes its own codes, then those of its parent, whose prolog has run in full.
 * As on Windows, the establisher frame and the handler come from the primary entry, the last one
 * of the chain. */
/* KNONVOLATILE_CONTEXT_POINTERS: where each register restored by an unwind was saved. A runtime
 * with a precise GC (CoreCLR) reports and updates object references held in callee-saved registers
 * through these slots; entries for registers a frame does not save are left as they were. */
typedef struct {
    void *xmm[16];
    uint64_t *reg[16];
} CTXPTRS;

static int unwind_frame_p(uint64_t base, uint64_t pc, const RUNTIME_FUNCTION *rf, CONTEXT *c, uint64_t *est,
                          uint64_t *handler, void **hdata, uint32_t *flags, CTXPTRS *cp)
{
    uint32_t fl = 0, count = 0;
    const uint16_t *codes = NULL;
    uint64_t F = 0; /* RSP at the end of the prolog */
    int machframe = 0;
    for (int chain = 0;; chain++) {
        if (chain > 32) /* a cycle: corrupt unwind data */
            return 0;
        const uint8_t *u = (const uint8_t *)(base + rf->UnwindData);
        uint32_t version = u[0] & 7;
        fl = u[0] >> 3;
        if (version != 1 && version != 2)
            return 0;
        uint32_t prolog = u[1];
        count = u[2];
        uint32_t frreg = u[3] & 0xf, froff = u[3] >> 4;
        codes = (const uint16_t *)(u + 4);
        uint64_t begin = base + rf->BeginAddress;
        uint32_t off = (uint32_t)(pc - begin);
        int in_prolog = pc >= begin && pc - begin < prolog; /* never true for a parent of a chain */

        if (frreg) {
            F = *reg_of(c, frreg) - (uint64_t)froff * 16;
        } else if (in_prolog) {
            uint64_t unexecuted = 0;
            for (uint32_t i = 0; i < count;) {
                UCODE k;
                if (!decode_code(codes, count, i, version, &k))
                    return 0;
                if (k.offset > off && (k.op == 0 || k.op == 1 || k.op == 2))
                    unexecuted += k.op == 0 ? 8 : k.val;
                i += k.slots;
            }
            F = c->Rsp - unexecuted;
        } else {
            F = c->Rsp;
        }

        /* the executed codes undo the prolog from the innermost outwards; sp walks up the stack */
        uint64_t sp = c->Rsp;
        for (uint32_t i = 0; i < count;) {
            UCODE k;
            if (!decode_code(codes, count, i, version, &k))
                return 0;
            i += k.slots;
            if (k.op == 6)
                continue; /* EPILOG descriptor */
            if (in_prolog && k.offset > off)
                continue; /* not executed yet: the registers still hold the caller's values */
            switch (k.op) {
            case 0: /* PUSH_NONVOL */
                *reg_of(c, k.info) = *(const uint64_t *)sp;
                if (cp)
                    cp->reg[k.info] = (uint64_t *)sp;
                sp += 8;
                break;
            case 1: /* ALLOC_LARGE */
            case 2: /* ALLOC_SMALL */
                sp += k.val;
                break;
            case 3: /* SET_FPREG: rsp was the frame register minus its offset */
                sp = F;
                break;
            case 4: /* SAVE_NONVOL */
            case 5: /* SAVE_NONVOL_FAR */
                *reg_of(c, k.info) = *(const uint64_t *)(F + k.val);
                if (cp)
                    cp->reg[k.info] = (uint64_t *)(F + k.val);
                break;
            case 8: /* SAVE_XMM128 */
            case 9: /* SAVE_XMM128_FAR */
                memcpy(xmm_of(c, k.info), (const void *)(F + k.val), 16);
                if (cp)
                    cp->xmm[k.info] = (void *)(F + k.val);
                break;
            case 10: /* PUSH_MACHFRAME: [error code,] RIP, CS, EFLAGS, RSP, SS */
                if (k.info)
                    sp += 8;
                c->Rip = *(const uint64_t *)sp;
                sp = *(const uint64_t *)(sp + 24);
                machframe = 1;
                break;
            }
        }
        c->Rsp = sp;
        if (!(fl & UNW_FLAG_CHAININFO))
            break;
        /* the parent's RUNTIME_FUNCTION follows the codes (padded to an even count) */
        rf = (const RUNTIME_FUNCTION *)(codes + ((count + 1) & ~1u));
    }
    if (!machframe) {
        c->Rip = *(const uint64_t *)c->Rsp;
        c->Rsp += 8;
    }
    *est = F;
    *handler = 0;
    *hdata = NULL;
    *flags = fl;
    if (fl & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) {
        uint32_t slots = count + (count & 1);
        *handler = base + *(const uint32_t *)(codes + slots);
        *hdata = (void *)(codes + slots + 2);
    }
    return 1;
}

static int unwind_frame(uint64_t base, uint64_t pc, const RUNTIME_FUNCTION *rf, CONTEXT *c, uint64_t *est,
                        uint64_t *handler, void **hdata, uint32_t *flags)
{
    return unwind_frame_p(base, pc, rf, c, est, handler, hdata, flags, NULL);
}

/* One step of the walk: the frame that *cur is in, and its caller in f->caller.
 * call_site: cur.Rip is a return address, so the call instruction (Rip-1) selects the scope. */
typedef struct {
    uint64_t pc, est, handler, base;
    void *hdata;
    uint32_t flags;
    RUNTIME_FUNCTION *rf;
    CONTEXT caller;
} FRAME;

/* Set while a fault whose pc is not code is dispatched (a call through a bad pointer: the CPU
 * could not fetch at Rip, e.g. Rip = 0). Windows walks such a frame as a leaf (the caller's return
 * address is on top of the stack); runtime C frames, which have no unwind data either, are not
 * leaves, so the rule applies only to that exact faulting pc. */
static __thread int fetch_fault_set;
static __thread uint64_t fetch_fault_pc;

static int seh_step(const CONTEXT *cur, int call_site, FRAME *f)
{
    f->pc = cur->Rip;
    uint64_t lpc = call_site ? f->pc - 1 : f->pc;
    IMG im;
    if (!img_of(lpc, &im) || !im.n) { /* no unwind data in the image: nothing to walk */
        if (call_site || !fetch_fault_set || cur->Rip != fetch_fault_pc)
            return 0;
        memset(f, 0, sizeof *f);
        f->pc = cur->Rip;
        f->est = cur->Rsp;
        f->caller = *cur;
        f->caller.Rip = *(const uint64_t *)cur->Rsp;
        f->caller.Rsp = cur->Rsp + 8;
        return 1;
    }
    uint64_t base = im.base;
    f->base = base;
    f->caller = *cur;
    f->rf = lookup_rva(&im, (uint32_t)(lpc - base));
    if (!f->rf) { /* leaf without unwind data: the return address is on top of the stack */
        f->est = cur->Rsp;
        f->handler = 0;
        f->hdata = NULL;
        f->flags = 0;
        f->caller.Rip = *(const uint64_t *)cur->Rsp;
        f->caller.Rsp = cur->Rsp + 8;
        return 1;
    }
    return unwind_frame(base, lpc, f->rf, &f->caller, &f->est, &f->handler, &f->hdata, &f->flags);
}

/* ---- calling PE handlers, and walking the stack across those calls --------------------------
 * Handlers (language handlers, termination funclets, filters) are PE code called from runtime C
 * code, and the C frames in between carry no unwind data. As on Windows, where the walk crosses
 * KiUserExceptionDispatcher / RtlpExecuteHandlerFor*, a walk that leaves PE code through such a call
 * must go on in the PE frames *behind* it. Every handler call therefore goes through aw_seh_call and
 * leaves a CONT record: when a walk's Rip reaches the trampoline's return address (aw_seh_call_ret)
 * it hops to the record's context and continues from there.
 *   - dispatch() (first pass): the context is the exception context. A handler that then calls
 *     RtlUnwindEx (libgcc's _GCC_specific_handler, __C_specific_handler) walks on from the raise
 *     point, like Windows walks through the dispatcher frames back to the faulting function.
 *   - the unwinder (RtlUnwindEx, second pass): the context is the frame being unwound. A handler
 *     that raises a new exception (libgcc raises STATUS_GCC_UNWIND to stop at a frame with a
 *     cleanup) therefore dispatches it through the frame being unwound and the frames above: this
 *     is Windows' ExceptionCollidedUnwind behaviour (a handler returning it is just "continue").
 * `next` is the record the walk uses at its next hop after continuing from ctx. Records live on
 * the C stack of the call; resuming a context drops those that lie below the resumed Rsp.
 * Limit: PE frames that were called from other runtime C code (a WndProc called by DispatchMessage,
 * a thread entry...) have no record, so a walk ends there (nothing is found beyond them). */
#define EXC_EXIT_UNWIND 0x4
#define EXC_TARGET_UNWIND 0x20
#define STATUS_UNWIND 0xC0000027u

typedef struct CONT {
    const struct CONT *next;
    const CONTEXT *ctx;
    int site, sig;          /* ctx.Rip is a return address; a fault's dispatch */
} CONT;
/* The handler calls in progress, innermost last. The records live in the callers' frames; the
 * list of them is kept here, with what deciding their fate needs, because code may leave a
 * dispatch without coming back (a managed runtime restoring a context after a catch block on its
 * own): the records it left behind are dead stack, dropped (kprune) without being read. */
#define KMAX 256
static __thread struct {
    CONT *k;
    int alt, sig; /* the record is on the signal stack; it is a fault's dispatch */
} kstk[KMAX];
static __thread int kdepth;
#define ktop (kdepth ? kstk[kdepth - 1].k : (CONT *)NULL)
/* a fault is being dispatched on the signal stack, or the crash report walks the stack: a fault
 * inside is reported, not dispatched */
static __thread int seh_busy;

extern uint64_t aw_seh_call_k(void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d, const void *cont);
extern char aw_seh_call_ret[], aw_seh_call_k_base[];
extern const RUNTIME_FUNCTION aw_seh_call_pdata[1];
#define aw_seh_call(fn, a, b, c, d) aw_seh_call_k(fn, a, b, c, d, NULL)

/* aw_seh_call_k(fn, a, b, c, d, cont): fn(a, b, c, d) with the Windows x64 convention. The frame
 * also holds cont's nonvolatile registers and a machine frame with its Rip and Rsp, and its unwind
 * data restores them: code that unwinds out of a handler on its own (a managed runtime walking
 * its stack from inside its exception handler, for a garbage collection) goes from here straight
 * to the context the dispatch started from, as it goes through the dispatcher's frames on Windows
 * (KiUserExceptionDispatcher). The runtime's own walk does the same with its records (CONT).
 * Layout from the stack pointer at the call: 0x20 home space, rbx rbp rsi rdi r12-r15 at 0x20,
 * xmm6-xmm15 at 0x60, the machine frame (Rip, Cs, EFlags, Rsp, Ss) at 0x100. A NULL cont gives
 * Rip 0, where an unwind ends. */
__asm__(".text\n\t.p2align 4\n"
        ".globl aw_seh_call_k_base\n"
        "aw_seh_call_k_base:\n"
        ".globl aw_seh_call_k\n"
        "aw_seh_call_k:\n"
        "\tpush %rbp\n"
        "\tmov %rsp, %rbp\n"
        "\tsub $0x130, %rsp\n"
        "\tand $-16, %rsp\n"
        "\ttest %r9, %r9\n"
        "\tjz 2f\n"
        "\tmov 0x90(%r9), %rax\n\tmov %rax, 0x20(%rsp)\n"
        "\tmov 0xa0(%r9), %rax\n\tmov %rax, 0x28(%rsp)\n"
        "\tmov 0xa8(%r9), %rax\n\tmov %rax, 0x30(%rsp)\n"
        "\tmov 0xb0(%r9), %rax\n\tmov %rax, 0x38(%rsp)\n"
        "\tmov 0xd8(%r9), %rax\n\tmov %rax, 0x40(%rsp)\n"
        "\tmov 0xe0(%r9), %rax\n\tmov %rax, 0x48(%rsp)\n"
        "\tmov 0xe8(%r9), %rax\n\tmov %rax, 0x50(%rsp)\n"
        "\tmov 0xf0(%r9), %rax\n\tmov %rax, 0x58(%rsp)\n"
        "\tmovups 0x200(%r9), %xmm0\n\tmovaps %xmm0, 0x60(%rsp)\n"
        "\tmovups 0x210(%r9), %xmm0\n\tmovaps %xmm0, 0x70(%rsp)\n"
        "\tmovups 0x220(%r9), %xmm0\n\tmovaps %xmm0, 0x80(%rsp)\n"
        "\tmovups 0x230(%r9), %xmm0\n\tmovaps %xmm0, 0x90(%rsp)\n"
        "\tmovups 0x240(%r9), %xmm0\n\tmovaps %xmm0, 0xa0(%rsp)\n"
        "\tmovups 0x250(%r9), %xmm0\n\tmovaps %xmm0, 0xb0(%rsp)\n"
        "\tmovups 0x260(%r9), %xmm0\n\tmovaps %xmm0, 0xc0(%rsp)\n"
        "\tmovups 0x270(%r9), %xmm0\n\tmovaps %xmm0, 0xd0(%rsp)\n"
        "\tmovups 0x280(%r9), %xmm0\n\tmovaps %xmm0, 0xe0(%rsp)\n"
        "\tmovups 0x290(%r9), %xmm0\n\tmovaps %xmm0, 0xf0(%rsp)\n"
        "\tmov 0xf8(%r9), %rax\n\tmov %rax, 0x100(%rsp)\n"
        "\tmovq $0x33, 0x108(%rsp)\n"
        "\tmov 0x44(%r9), %eax\n\tmov %rax, 0x110(%rsp)\n"
        "\tmov 0x98(%r9), %rax\n\tmov %rax, 0x118(%rsp)\n"
        "\tmovq $0x2b, 0x120(%rsp)\n"
        "\tjmp 3f\n"
        "2:\txor %eax, %eax\n"
        "\tmov %rax, 0x100(%rsp)\n"
        "\tmov %rax, 0x118(%rsp)\n"
        "3:\tmov %rdi, %rax\n"
        "\tmov %rcx, %r10\n"
        "\tmov %rsi, %rcx\n"
        "\tmov %r8, %r9\n"
        "\tmov %r10, %r8\n"
        "\tcall *%rax\n"
        ".globl aw_seh_call_ret\n"
        "aw_seh_call_ret:\n"
        "\tmov %rbp, %rsp\n"
        "\tpop %rbp\n"
        "\tret\n"
        ".Lsc_end:\n"
        "\t.p2align 2\n"
        ".Lsc_unwind:\n"
        "\t.byte 0x01, 0, 39, 0\n" /* v1, no prolog, 39 slots */
        "\t.byte 0, 0x34\n\t.short 0x20/8\n"  /* SAVE_NONVOL rbx */
        "\t.byte 0, 0x54\n\t.short 0x28/8\n"  /* rbp */
        "\t.byte 0, 0x64\n\t.short 0x30/8\n"  /* rsi */
        "\t.byte 0, 0x74\n\t.short 0x38/8\n"  /* rdi */
        "\t.byte 0, 0xc4\n\t.short 0x40/8\n"  /* r12 */
        "\t.byte 0, 0xd4\n\t.short 0x48/8\n"  /* r13 */
        "\t.byte 0, 0xe4\n\t.short 0x50/8\n"  /* r14 */
        "\t.byte 0, 0xf4\n\t.short 0x58/8\n"  /* r15 */
        "\t.byte 0, 0x68\n\t.short 0x60/16\n" /* SAVE_XMM128 xmm6 */
        "\t.byte 0, 0x78\n\t.short 0x70/16\n"
        "\t.byte 0, 0x88\n\t.short 0x80/16\n"
        "\t.byte 0, 0x98\n\t.short 0x90/16\n"
        "\t.byte 0, 0xa8\n\t.short 0xa0/16\n"
        "\t.byte 0, 0xb8\n\t.short 0xb0/16\n"
        "\t.byte 0, 0xc8\n\t.short 0xc0/16\n"
        "\t.byte 0, 0xd8\n\t.short 0xd0/16\n"
        "\t.byte 0, 0xe8\n\t.short 0xe0/16\n"
        "\t.byte 0, 0xf8\n\t.short 0xf0/16\n" /* xmm15 */
        "\t.byte 0, 0x01\n\t.short 0x100/8\n" /* ALLOC_LARGE 0x100 */
        "\t.byte 0, 0x0a\n"                    /* PUSH_MACHFRAME */
        "\t.byte 0, 0\n"                       /* (pad to an even count) */
        "\t.p2align 2\n"
        ".globl aw_seh_call_pdata\n"
        "aw_seh_call_pdata:\n"
        "\t.long 0, .Lsc_end - aw_seh_call_k_base, .Lsc_unwind - aw_seh_call_k_base\n");

static int alt_dispatch_active(void);
static int on_altstack(uint64_t sp);

/* drops the records below the stack pointer of the caller: frames that were left without return */
static void kprune(void)
{
    if (!kdepth)
        return;
    volatile char here;
    uint64_t sp = (uint64_t)(uintptr_t)&here;
    int on_alt = on_altstack(sp);
    while (kdepth) {
        uint64_t k = (uint64_t)(uintptr_t)kstk[kdepth - 1].k;
        int dead = kstk[kdepth - 1].alt ? (on_alt ? k < sp : !alt_dispatch_active()) : (!on_alt && k < sp);
        if (!dead)
            break;
        kdepth--;
    }
}

static int kpush(CONT *k, int sig)
{
    kprune();
    if (kdepth == KMAX)
        return 0; /* nested beyond reason: the walk from inside stops at this call */
    kstk[kdepth].k = k;
    kstk[kdepth].alt = alt_dispatch_active();
    kstk[kdepth].sig = sig;
    return ++kdepth;
}

static int call_handler(void *fn, EXCEPTION_RECORD *rec, uint64_t frame, CONTEXT *ctx, DISPATCHER_CONTEXT *dc,
                        const CONTEXT *cont, int site, const CONT *next, int sig)
{
    CONT k = {next, cont, site, sig};
    int depth = kdepth, pushed = kpush(&k, sig);
    int r = (int)aw_seh_call_k(fn, (uint64_t)rec, frame, (uint64_t)ctx, (uint64_t)dc, cont);
    (void)depth;
    if (pushed)
        kdepth = pushed - 1;
    return r;
}

/* a call made by a handler (termination funclet, filter): same continuation as the handler's own */
static uint64_t call_nested(void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    kprune();
    if (!kdepth)
        return aw_seh_call(fn, a, b, c, d);
    CONT k = *ktop;
    int depth = kdepth, pushed = kpush(&k, kstk[kdepth - 1].sig);
    uint64_t r = aw_seh_call_k(fn, a, b, c, d, k.ctx);
    (void)depth;
    if (pushed)
        kdepth = pushed - 1;
    return r;
}

typedef struct {
    CONTEXT cur;
    int site;
    const CONT *k;
} WALK;

static void walk_init(WALK *w, const CONTEXT *c, int site)
{
    w->cur = *c;
    w->site = site;
    kprune();
    w->k = ktop;
}

/* Next frame of the walk: *f describes the frame w->cur is in. The caller moves on with
 * w->cur = f->caller; w->site = 1. Returns 0 at the end of the walkable stack. */
static int walk_step(WALK *w, FRAME *f)
{
    for (;;) {
        if (w->cur.Rip == (uint64_t)aw_seh_call_ret) {
            if (!w->k)
                return 0;
            w->cur = *w->k->ctx;
            w->site = w->k->site;
            w->k = w->k->next;
            continue;
        }
        return seh_step(&w->cur, w->site, f);
    }
}

static void dc_init(DISPATCHER_CONTEXT *dc, const FRAME *f, CONTEXT *ctx, int site, uint64_t target_ip, void *history)
{
    memset(dc, 0, sizeof *dc);
    dc->ControlPc = f->pc;
    dc->ImageBase = f->base;
    dc->FunctionEntry = f->rf;
    dc->EstablisherFrame = f->est;
    dc->TargetIp = target_ip;
    dc->ContextRecord = ctx;
    dc->LanguageHandler = (void *)f->handler;
    dc->HandlerData = f->hdata;
    dc->HistoryTable = history;
    dc->ControlPcIsUnwind = site; /* ControlPc is a return address (the call instruction is Rip-1) */
}

extern void aw_restore_context(const CONTEXT *c) __attribute__((noreturn));

/* Resumes a context. The C frames of the dispatch/unwind that led here are abandoned: their
 * records go away, and a fault dispatch that ended this way is over. */
static int on_altstack(uint64_t sp)
{
    stack_t ss;
    return !sigaltstack(NULL, &ss) && !(ss.ss_flags & SS_DISABLE) && (uint64_t)ss.ss_sp <= sp &&
           sp < (uint64_t)ss.ss_sp + ss.ss_size;
}

/* A fault's dispatch runs on the signal stack; on Windows it runs on the thread's own stack, and
 * handler code relies on the TEB's StackBase/StackLimit naming the stack it runs on (__chkstk
 * probes pages from StackLimit down to the new stack pointer, so a large frame on the signal stack
 * would probe below the thread's stack). While the dispatch runs there the TEB names the signal
 * stack; leaving it (back to the fault, an unwind, a catch block on the thread's stack) puts the
 * thread's own bounds back. */
static __thread struct {
    void *base, *limit;
    int active;
} alt_teb;
/* the thread's own context while a fault's dispatch runs on the signal stack (aw_ctx_capture) */
static __thread const CONTEXT *fault_ctx;
static int alt_dispatch_active(void) { return alt_teb.active; }

static void alt_teb_enter(void)
{
    stack_t ss;
    uint8_t *t = (uint8_t *)aw_teb_current();
    if (alt_teb.active || !t || sigaltstack(NULL, &ss) || !(ss.ss_flags & SS_ONSTACK))
        return;
    alt_teb.base = *(void **)(t + AW_TEB_STACKBASE);
    alt_teb.limit = *(void **)(t + AW_TEB_STACKLIMIT);
    alt_teb.active = 1;
    *(void **)(t + AW_TEB_STACKBASE) = (uint8_t *)ss.ss_sp + ss.ss_size;
    *(void **)(t + AW_TEB_STACKLIMIT) = ss.ss_sp;
}

static void alt_teb_leave(void)
{
    fault_ctx = NULL;
    if (!alt_teb.active)
        return;
    uint8_t *t = (uint8_t *)aw_teb_current();
    *(void **)(t + AW_TEB_STACKBASE) = alt_teb.base;
    *(void **)(t + AW_TEB_STACKLIMIT) = alt_teb.limit;
    alt_teb.active = 0;
}

/* the walk records and fault state of the dispatches that running at rsp abandons */
static void abandon_below(uint64_t rsp)
{
    int on_alt = on_altstack(rsp);
    if (!on_alt)
        alt_teb_leave();
    while (kdepth) {
        uint64_t k = (uint64_t)(uintptr_t)kstk[kdepth - 1].k;
        if (!(kstk[kdepth - 1].alt ? (on_alt ? k < rsp : 1) : (!on_alt && k < rsp)))
            break;
        kdepth--;
    }
    int sig = 0;
    for (int i = 0; i < kdepth; i++)
        sig |= kstk[i].sig && kstk[i].alt;
    seh_busy = sig;
    if (!sig)
        fetch_fault_set = 0;
}

static void resume_ctx(const CONTEXT *c)
{
    abandon_below(c->Rsp);
    aw_restore_context(c);
}

/* ---- unwind consolidation ------------------------------------------------------------------
 * RtlUnwindEx with a STATUS_UNWIND_CONSOLIDATE record (the MSVC C++ runtime catching an
 * exception: a DLL that links vcruntime statically does this for every catch): once the target
 * frame is reached, ExceptionInformation[0](rec) is called, which runs the catch block and returns
 * the address to continue at in the target frame. As in Windows (RcConsolidateFrames) it runs
 * below the frames of the dispatch, so the thrown object in the thrower's frame is still intact,
 * and a machine frame holding the target frame's Rip/Rsp (with the target's nonvolatile registers
 * loaded) makes a walk from inside it (a rethrow, a nested exception) go straight back to the
 * target frame. An unwind that started on the signal stack (a fault's dispatch) runs it on the
 * thread's stack below the target frame instead. */
#define STATUS_UNWIND_CONSOLIDATE 0x80000029u
typedef struct {
    CONTEXT ctx;              /* 0x000 the target frame's context */
    uint64_t callback;        /* 0x4d0 */
    uint64_t rec;             /* 0x4d8 */
    uint64_t stack;           /* 0x4e0 rsp to run on, 0: the current stack */
    EXCEPTION_RECORD rec_copy; /* when the record has to move off the signal stack */
} __attribute__((aligned(16))) consolidate_info;
_Static_assert(offsetof(consolidate_info, callback) == 0x4d0 && offsetof(consolidate_info, stack) == 0x4e0,
               "consolidate_info");

void aw_consolidate_tramp(consolidate_info *info) __attribute__((noreturn));
void aw_consolidate_done(consolidate_info *info, uint64_t ip) __attribute__((used, noreturn));
extern const RUNTIME_FUNCTION aw_consolidate_pdata[1];
extern char aw_consolidate_base[];

__asm__(".text\n\t.p2align 4\n"
        ".globl aw_consolidate_base\n"
        "aw_consolidate_base:\n"
        ".globl aw_consolidate_tramp\n"
        "aw_consolidate_tramp:\n"
        "\tmov %rdi, %r11\n"
        "\tmov 0x4e0(%r11), %rax\n"
        "\ttest %rax, %rax\n"
        "\tjz 1f\n"
        "\tmov %rax, %rsp\n"
        "1:\tpushq $0\n"               /* SS (entered with rsp = 8 mod 16) */
        "\tpushq 0x98(%r11)\n"         /* RSP */
        "\tpushq $0\n"                 /* EFLAGS */
        "\tpushq $0\n"                 /* CS */
        "\tpushq 0xf8(%r11)\n"         /* RIP */
        ".Lcs_mach:\n"
        "\tsub $0x30, %rsp\n"
        ".Lcs_prolog:\n"
        "\tmov %r11, 0x20(%rsp)\n"
        "\tmov 0x90(%r11), %rbx\n"
        "\tmov 0xa0(%r11), %rbp\n"
        "\tmov 0xa8(%r11), %rsi\n"
        "\tmov 0xb0(%r11), %rdi\n"
        "\tmov 0xd8(%r11), %r12\n"
        "\tmov 0xe0(%r11), %r13\n"
        "\tmov 0xe8(%r11), %r14\n"
        "\tmov 0xf0(%r11), %r15\n"
        "\tmovups 0x200(%r11), %xmm6\n"
        "\tmovups 0x210(%r11), %xmm7\n"
        "\tmovups 0x220(%r11), %xmm8\n"
        "\tmovups 0x230(%r11), %xmm9\n"
        "\tmovups 0x240(%r11), %xmm10\n"
        "\tmovups 0x250(%r11), %xmm11\n"
        "\tmovups 0x260(%r11), %xmm12\n"
        "\tmovups 0x270(%r11), %xmm13\n"
        "\tmovups 0x280(%r11), %xmm14\n"
        "\tmovups 0x290(%r11), %xmm15\n"
        "\tmov 0x4d8(%r11), %rcx\n"
        "\tcall *0x4d0(%r11)\n"
        "\tmov 0x20(%rsp), %rdi\n"
        "\tmov %rax, %rsi\n"
        "\tcall aw_consolidate_done\n"
        "\tint3\n"
        ".Lcs_end:\n"
        "\t.p2align 2\n"
        ".Lcs_unwind:\n"
        "\t.byte 0x01, .Lcs_prolog - aw_consolidate_base, 2, 0\n" /* v1, no handler */
        "\t.byte .Lcs_prolog - aw_consolidate_base, 0x52\n"     /* ALLOC_SMALL 0x30 */
        "\t.byte .Lcs_mach - aw_consolidate_base, 0x0a\n"       /* PUSH_MACHFRAME */
        "\t.p2align 2\n"
        ".globl aw_consolidate_pdata\n"
        "aw_consolidate_pdata:\n"
        "\t.long 0, .Lcs_end - aw_consolidate_base, .Lcs_unwind - aw_consolidate_base\n");

static pthread_once_t consolidate_once = PTHREAD_ONCE_INIT;
static void consolidate_register(void)
{
    if (!aw_seh_add_function_table(aw_consolidate_pdata, 1, (uint64_t)(uintptr_t)aw_consolidate_base))
        aw_fatal("cannot register the unwind consolidation trampoline");
}

void aw_consolidate_done(consolidate_info *info, uint64_t ip)
{
    CONTEXT c = info->ctx;
    c.Rip = ip;
    resume_ctx(&c);
    __builtin_unreachable();
}

static int is_consolidate(const EXCEPTION_RECORD *rec)
{
    return rec && rec->ExceptionCode == STATUS_UNWIND_CONSOLIDATE && rec->NumberParameters >= 1 &&
           rec->ExceptionInformation[0];
}

static void __attribute__((noreturn)) consolidate(const CONTEXT *target, EXCEPTION_RECORD *rec)
{
    pthread_once(&consolidate_once, consolidate_register);
    consolidate_info local, *info = &local;
    volatile char here;
    if (on_altstack((uint64_t)(uintptr_t)&here)) {
        /* below the target frame on the thread's stack: what lies there is dead */
        uint64_t blk = (target->Rsp - 0x200 - sizeof(consolidate_info)) & ~(uint64_t)63;
        info = (consolidate_info *)(uintptr_t)blk;
        info->rec_copy = *rec;
        rec = &info->rec_copy;
        info->stack = blk - 8;
    } else {
        info->stack = 0;
    }
    info->ctx = *target;
    info->callback = rec->ExceptionInformation[0];
    info->rec = (uint64_t)(uintptr_t)rec;
    if (info->stack)
        abandon_below(info->stack);
    aw_consolidate_tramp(info);
}

/* ---- RtlUnwindEx: second pass --------------------------------------------------------- */
/* Walks from *start (NULL: from the handler call this runs in) outwards. Calls the termination/
 * unwind handler (UNW_FLAG_UHANDLER) of every frame with EXCEPTION_UNWINDING, plus
 * EXCEPTION_TARGET_UNWIND on the frame whose establisher frame is `target`; then resumes at
 * target_ip in that frame with Rax = retval, keeping what the handlers wrote into the context
 * (libgcc sets Rdx there). Returns only when target is 0 (exit unwind: the whole stack was run). */
static void unwind_run(uint64_t target, uint64_t target_ip, EXCEPTION_RECORD *rec, uint64_t retval,
                       const CONTEXT *start, void *history, CONTEXT *out)
{
    EXCEPTION_RECORD local;
    CONTEXT here;
    WALK w;
    if (start) {
        walk_init(&w, start, 1);
    } else { /* called by a handler: its caller is the trampoline, i.e. continue at the record */
        memset(&here, 0, sizeof here);
        here.Rip = (uint64_t)aw_seh_call_ret;
        walk_init(&w, &here, 1);
    }
    if (!rec) {
        memset(&local, 0, sizeof local);
        local.ExceptionCode = STATUS_UNWIND;
        rec = &local;
    }
    rec->ExceptionFlags |= EXC_UNWINDING | (target ? 0 : EXC_EXIT_UNWIND);
    rec->ExceptionFlags &= ~EXC_TARGET_UNWIND;
    if (aw_debug)
        fprintf(stderr, "[anywin] RtlUnwindEx: code %#x target frame %#llx ip %#llx\n", rec->ExceptionCode,
                (unsigned long long)target, (unsigned long long)target_ip);
    for (int depth = 0; depth < (1 << 20); depth++) {
        FRAME f;
        if (!walk_step(&w, &f))
            break;
        /* frames on one stack are ordered; an unwind that starts in a handler running on the
         * signal stack (a fault's dispatch) crosses over to the thread's stack, which can lie
         * below or above it */
        if (target && f.est > target && on_altstack(f.est) == on_altstack(target)) {
            fprintf(stderr, "[anywin] RtlUnwindEx: invalid unwind target %#llx (passed frame %#llx)\n",
                    (unsigned long long)target, (unsigned long long)f.est);
            aw_fatal("RtlUnwindEx: invalid unwind target");
        }
        int is_target = target && f.est == target;
        if (is_target)
            rec->ExceptionFlags |= EXC_TARGET_UNWIND;
        if (f.handler && (f.flags & UNW_FLAG_UHANDLER)) {
            DISPATCHER_CONTEXT dc;
            dc_init(&dc, &f, &w.cur, w.site, target_ip, history);
            /* a disposition of ExceptionCollidedUnwind (3) means the same as continue */
            call_handler((void *)f.handler, rec, f.est, &w.cur, &dc, &w.cur, w.site, w.k, 0);
        }
        if (is_target) {
            if (out) { /* the caller goes on with the target frame's context (C++ catch blocks) */
                *out = w.cur;
                return;
            }
            w.cur.Rax = retval;
            if (is_consolidate(rec)) /* the callback gives the address to continue at */
                consolidate(&w.cur, rec);
            w.cur.Rip = target_ip;
            resume_ctx(&w.cur);
        }
        w.cur = f.caller;
        w.site = 1;
    }
    if (target) {
        fprintf(stderr, "[anywin] RtlUnwindEx: unwind target %#llx not found on the stack\n",
                (unsigned long long)target);
        aw_fatal("RtlUnwindEx: unwind target not found (a frame without unwind data, e.g. runtime code?)");
    }
}

void WINAPI aw_rtl_unwind_c(CONTEXT *cap, const uint64_t *a, const uint64_t *sa, int ex) __attribute__((used));
void WINAPI aw_rtl_unwind_c(CONTEXT *cap, const uint64_t *a, const uint64_t *sa, int ex)
{
    /* a = RCX,RDX,R8,R9 = TargetFrame, TargetIp, ExceptionRecord, ReturnValue; sa = stack args:
     * ContextRecord (ignored: Windows only uses it as a scratch buffer), HistoryTable */
    unwind_run(a[0], a[1], (EXCEPTION_RECORD *)a[2], a[3], cap, ex ? (void *)sa[1] : NULL, NULL);
}

/* RtlUnwindEx / RtlUnwind entry: captures the caller's context (Rip = return address, Rsp after
 * it, callee-saved registers as they are) and calls aw_rtl_unwind_c(cap, regargs, stackargs, ex). */
#define CAPTURE_CALLER                                                                                    \
    "\tmov %rax, CTX+0x78(%rsp)\n"                                                                       \
    "\tmov %rcx, CTX+0x80(%rsp)\n"                                                                       \
    "\tmov %rdx, CTX+0x88(%rsp)\n"                                                                       \
    "\tmov %rbx, CTX+0x90(%rsp)\n"                                                                       \
    "\tlea 0x10(%rbp), %rax\n"                                                                           \
    "\tmov %rax, CTX+0x98(%rsp)\n"                                                                       \
    "\tmov (%rbp), %rax\n"                                                                               \
    "\tmov %rax, CTX+0xa0(%rsp)\n"                                                                       \
    "\tmov %rsi, CTX+0xa8(%rsp)\n"                                                                       \
    "\tmov %rdi, CTX+0xb0(%rsp)\n"                                                                       \
    "\tmov %r8, CTX+0xb8(%rsp)\n"                                                                        \
    "\tmov %r9, CTX+0xc0(%rsp)\n"                                                                        \
    "\tmov %r10, CTX+0xc8(%rsp)\n"                                                                       \
    "\tmov %r11, CTX+0xd0(%rsp)\n"                                                                       \
    "\tmov %r12, CTX+0xd8(%rsp)\n"                                                                       \
    "\tmov %r13, CTX+0xe0(%rsp)\n"                                                                       \
    "\tmov %r14, CTX+0xe8(%rsp)\n"                                                                       \
    "\tmov %r15, CTX+0xf0(%rsp)\n"                                                                       \
    "\tmov 8(%rbp), %rax\n"                                                                              \
    "\tmov %rax, CTX+0xf8(%rsp)\n"                                                                       \
    "\tpushfq\n"                                                                                         \
    "\tpop %rax\n"                                                                                       \
    "\tmov %eax, CTX+0x44(%rsp)\n"                                                                       \
    "\tmov %cs, %eax\n\tmov %ax, CTX+0x38(%rsp)\n"                                                       \
    "\tmov %ds, %eax\n\tmov %ax, CTX+0x3a(%rsp)\n"                                                       \
    "\tmov %es, %eax\n\tmov %ax, CTX+0x3c(%rsp)\n"                                                       \
    "\tmov %fs, %eax\n\tmov %ax, CTX+0x3e(%rsp)\n"                                                       \
    "\tmov %gs, %eax\n\tmov %ax, CTX+0x40(%rsp)\n"                                                       \
    "\tmov %ss, %eax\n\tmov %ax, CTX+0x42(%rsp)\n"                                                       \
    "\tstmxcsr CTX+0x34(%rsp)\n"                                                                         \
    "\tfxsave CTX+0x100(%rsp)\n"                                                                         \
    "\tmovl $0x10000f, CTX+0x30(%rsp)\n"

__asm__(".text\n"
        ".set CTX, 0x20\n"
        ".globl __aw_ntdll_RtlUnwind\n"
        ".globl __aw_kernel32_RtlUnwind\n"
        "__aw_ntdll_RtlUnwind:\n"
        "__aw_kernel32_RtlUnwind:\n"
        "\txor %r10d, %r10d\n"
        "\tjmp 1f\n"
        ".globl __aw_ntdll_RtlUnwindEx\n"
        ".globl __aw_kernel32_RtlUnwindEx\n"
        "__aw_ntdll_RtlUnwindEx:\n"
        "__aw_kernel32_RtlUnwindEx:\n"
        "\tmov $1, %r10d\n"
        "1:\n"
        "\tpush %rbp\n"
        "\tmov %rsp, %rbp\n"
        "\tsub $0x520, %rsp\n"          /* 0x20 shadow space, CONTEXT (0x4d0), saved args (0x30) */
        "\tmov %r10d, CTX+0x4f0(%rsp)\n"
        CAPTURE_CALLER
        "\tmov %rcx, CTX+0x4d0(%rsp)\n"
        "\tmov %rdx, CTX+0x4d8(%rsp)\n"
        "\tmov %r8, CTX+0x4e0(%rsp)\n"
        "\tmov %r9, CTX+0x4e8(%rsp)\n"
        "\tlea CTX(%rsp), %rcx\n"
        "\tlea CTX+0x4d0(%rsp), %rdx\n"
        "\tlea 0x30(%rbp), %r8\n"
        "\tmov CTX+0x4f0(%rsp), %r9d\n"
        "\tcall aw_rtl_unwind_c\n"
        "\tleave\n"
        "\tret\n");
void WINAPI __aw_ntdll_RtlUnwindEx(void *target_frame, void *target_ip, void *rec, void *retval, void *ctx,
                                   void *history);
void WINAPI __aw_ntdll_RtlUnwind(void *target_frame, void *target_ip, void *rec, void *retval);
void WINAPI __aw_kernel32_RtlUnwindEx(void *target_frame, void *target_ip, void *rec, void *retval, void *ctx,
                                      void *history);
void WINAPI __aw_kernel32_RtlUnwind(void *target_frame, void *target_ip, void *rec, void *retval);
AW_EXPORT_ENTRY(ntdll, "RtlUnwindEx", __aw_ntdll_RtlUnwindEx)
AW_EXPORT_ENTRY(ntdll, "RtlUnwind", __aw_ntdll_RtlUnwind)
AW_EXPORT_ENTRY(kernel32, "RtlUnwindEx", __aw_kernel32_RtlUnwindEx)
AW_EXPORT_ENTRY(kernel32, "RtlUnwind", __aw_kernel32_RtlUnwind)

/* For the C++ frame handler (cxx_frame_x64.c), which runs a catch block below the frames of the
 * dispatch, as Windows' unwind consolidation does, so that the thrown object (in the thrower's
 * frame) stays alive:
 *   aw_seh_unwind_frames  from a language handler: the second pass up to `target` (whose handler
 *                         is called with EXCEPTION_TARGET_UNWIND), then *out = the target frame's
 *                         context and return, instead of resuming it
 *   aw_seh_resume         resume a context (RtlRestoreContext), dropping the walk records and the
 *                         fault state of the dispatches it abandons
 *   aw_seh_call_nested    call PE code from a handler so that a walk crosses the call */
void aw_seh_unwind_frames(uint64_t target, void *rec, void *out, void *history)
{
    unwind_run(target, 0, rec, 0, NULL, history, out);
}

void aw_seh_resume(const void *ctx) { resume_ctx(ctx); }

/* RtlUnwindEx from a language handler of the runtime (a C frame: the walk starts behind it) */
void aw_seh_unwind_to_ip(uint64_t target, uint64_t ip, void *rec, uint64_t retval, void *history)
{
    unwind_run(target, ip, rec, retval, NULL, history, NULL);
    aw_fatal("RtlUnwindEx: no target");
}

/* whether the code runs on the signal stack (a fault's dispatch); and leaving that dispatch for
 * code that will run on the thread's stack at rsp */
int aw_seh_on_altstack(void)
{
    volatile char here;
    return on_altstack((uint64_t)(uintptr_t)&here);
}
void aw_seh_abandon_below(uint64_t rsp) { abandon_below(rsp); }

uint64_t aw_seh_call_nested(void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    return call_nested(fn, a, b, c, d);
}

/* RtlCaptureContext(ctx): the caller's context (Rip = return address, Rsp = after the return). */
__asm__(".text\n"
        ".set CTX, 0\n"
        ".globl __aw_ntdll_RtlCaptureContext\n"
        ".globl __aw_kernel32_RtlCaptureContext\n"
        "__aw_ntdll_RtlCaptureContext:\n"
        "__aw_kernel32_RtlCaptureContext:\n"
        "\tmov %rax, 0x78(%rcx)\n"
        "\tmov %rcx, 0x80(%rcx)\n"
        "\tmov %rdx, 0x88(%rcx)\n"
        "\tmov %rbx, 0x90(%rcx)\n"
        "\tlea 8(%rsp), %rax\n"
        "\tmov %rax, 0x98(%rcx)\n"
        "\tmov %rbp, 0xa0(%rcx)\n"
        "\tmov %rsi, 0xa8(%rcx)\n"
        "\tmov %rdi, 0xb0(%rcx)\n"
        "\tmov %r8, 0xb8(%rcx)\n"
        "\tmov %r9, 0xc0(%rcx)\n"
        "\tmov %r10, 0xc8(%rcx)\n"
        "\tmov %r11, 0xd0(%rcx)\n"
        "\tmov %r12, 0xd8(%rcx)\n"
        "\tmov %r13, 0xe0(%rcx)\n"
        "\tmov %r14, 0xe8(%rcx)\n"
        "\tmov %r15, 0xf0(%rcx)\n"
        "\tmov (%rsp), %rax\n"
        "\tmov %rax, 0xf8(%rcx)\n"
        "\tpushfq\n"
        "\tpop %rax\n"
        "\tmov %eax, 0x44(%rcx)\n"
        "\tmov %cs, %eax\n\tmov %ax, 0x38(%rcx)\n"
        "\tmov %ds, %eax\n\tmov %ax, 0x3a(%rcx)\n"
        "\tmov %es, %eax\n\tmov %ax, 0x3c(%rcx)\n"
        "\tmov %fs, %eax\n\tmov %ax, 0x3e(%rcx)\n"
        "\tmov %gs, %eax\n\tmov %ax, 0x40(%rcx)\n"
        "\tmov %ss, %eax\n\tmov %ax, 0x42(%rcx)\n"
        "\tstmxcsr 0x34(%rcx)\n"
        "\tfxsave 0x100(%rcx)\n"
        "\tmovl $0x10000f, 0x30(%rcx)\n"
        "\tret\n");
void WINAPI __aw_ntdll_RtlCaptureContext(void *ctx);
void WINAPI __aw_kernel32_RtlCaptureContext(void *ctx);
AW_EXPORT_ENTRY(ntdll, "RtlCaptureContext", __aw_ntdll_RtlCaptureContext)
AW_EXPORT_ENTRY(kernel32, "RtlCaptureContext", __aw_kernel32_RtlCaptureContext)

API(ntdll, void, RtlRestoreContext, (CONTEXT * ctx, void *rec))
{
    /* a STATUS_UNWIND_CONSOLIDATE record: its callback runs first and gives the Rip */
    if (is_consolidate(rec))
        consolidate(ctx, rec);
    resume_ctx(ctx);
}
ALIAS(kernel32, RtlRestoreContext, __aw_ntdll_RtlRestoreContext)

/* ---- __C_specific_handler ------------------------------------------------ */
/* Scope table: Count, then SCOPE_ENTRY[Count] (RVAs). HandlerAddress 1 = EXECUTE_HANDLER and
 * 0 = CONTINUE_SEARCH constants; any other value is a filter funclet. JumpTarget 0 marks a
 * __finally whose HandlerAddress is the termination funclet. Entries are ordered innermost first. */
API(msvcrt, int, __C_specific_handler, (EXCEPTION_RECORD * rec, uint64_t frame, CONTEXT *ctx, DISPATCHER_CONTEXT *dc))
{
    const uint32_t *hd = dc->HandlerData;
    uint32_t count = hd[0];
    const SCOPE_ENTRY *tab = (const SCOPE_ENTRY *)(hd + 1);
    uint64_t base = dc->ImageBase;
    uint32_t pc = (uint32_t)(dc->ControlPc - base) - (dc->ControlPcIsUnwind ? 1u : 0u);
    int unwinding = (rec->ExceptionFlags & (EXC_UNWINDING | EXC_EXIT_UNWIND)) != 0;

    for (uint32_t i = 0; i < count; i++) {
        const SCOPE_ENTRY *e = &tab[i];
        if (pc < e->BeginAddress || pc >= e->EndAddress)
            continue;
        if (!e->JumpTarget) { /* __finally: runs while unwinding, not inside the target scope */
            if (unwinding)
                call_nested((void *)(base + e->HandlerAddress), 1, frame, 0, 0);
            continue;
        }
        if (unwinding) {
            /* the scope that catches ends the unwind: the termination handlers after it stay */
            if ((rec->ExceptionFlags & EXC_TARGET_UNWIND) && dc->TargetIp == base + e->JumpTarget)
                break;
            continue;
        }
        int32_t r;
        if (e->HandlerAddress == 1)
            r = EXC_EXECUTE_HANDLER;
        else if (e->HandlerAddress == 0)
            r = EXC_CONTINUE_SEARCH;
        else {
            EXCEPTION_POINTERS ep = {rec, ctx};
            r = (int32_t)call_nested((void *)(base + e->HandlerAddress), (uint64_t)&ep, frame, 0, 0);
        }
        if (r == EXC_CONTINUE_SEARCH)
            continue;
        if (r == EXC_CONTINUE_EXECUTION)
            return 0; /* ExceptionContinueExecution */
        /* EXECUTE_HANDLER: second pass up to this frame, then the __except body with the exception
         * code in RAX (__except bodies read GetExceptionCode() from there) */
        cxx_seh_caught(rec);
        unwind_run(frame, base + e->JumpTarget, rec, rec->ExceptionCode, NULL, dc->HistoryTable, NULL);
    }
    return 1; /* ExceptionContinueSearch */
}

/* ---- vectored handlers ------------------------------------------------------ */
/* AddVectoredExceptionHandler / AddVectoredContinueHandler. Exception handlers run before the
 * frame-based handlers; a handler returning EXCEPTION_CONTINUE_EXECUTION resumes at once. Continue
 * handlers run whenever an exception is about to be resumed (by a vectored or a frame handler).
 * A call works on a snapshot of the list, so a handler may add or remove handlers. */
typedef int32_t(WINAPI *veh_fn)(EXCEPTION_POINTERS *);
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

/* Returns 1 when a handler returned EXCEPTION_CONTINUE_EXECUTION (*resume = the context it left). */
static int veh_call(int kind, EXCEPTION_RECORD *rec, CONTEXT *exc, CONTEXT *resume)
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
        EXCEPTION_POINTERS ep = {rec, exc};
        if (fns[i](&ep) == EXC_CONTINUE_EXECUTION) {
            *resume = *exc;
            return 1;
        }
    }
    return 0;
}

API(kernel32, void *, AddVectoredExceptionHandler, (ULONG first, void *handler))
{
    return veh_add(0, first, handler);
}
API(kernel32, ULONG, RemoveVectoredExceptionHandler, (void *handle)) { return veh_remove(0, handle); }
API(kernel32, void *, AddVectoredContinueHandler, (ULONG first, void *handler))
{
    return veh_add(1, first, handler);
}
API(kernel32, ULONG, RemoveVectoredContinueHandler, (void *handle)) { return veh_remove(1, handle); }
ALIAS(ntdll, RtlAddVectoredExceptionHandler, __aw_kernel32_AddVectoredExceptionHandler)
ALIAS(ntdll, RtlRemoveVectoredExceptionHandler, __aw_kernel32_RemoveVectoredExceptionHandler)
ALIAS(ntdll, RtlAddVectoredContinueHandler, __aw_kernel32_AddVectoredContinueHandler)
ALIAS(ntdll, RtlRemoveVectoredContinueHandler, __aw_kernel32_RemoveVectoredContinueHandler)

/* ---- dispatch ---------------------------------------------------------- */
/* First pass: the exception handlers (UNW_FLAG_EHANDLER) from the raising frame outwards. A
 * handler that accepts the exception unwinds by itself (RtlUnwindEx) and never returns here. Returns
 * 1 when *resume holds the context to continue at (ExceptionContinueExecution). */
static int dispatch_frames(EXCEPTION_RECORD *rec, CONTEXT *exc, int call_site, CONTEXT *resume)
{
    WALK w;
    walk_init(&w, exc, call_site);
    const CONT *start_k = ktop;
    for (int depth = 0; depth < (1 << 20); depth++) {
        FRAME f;
        if (!walk_step(&w, &f))
            break;
        if (f.handler && (f.flags & UNW_FLAG_EHANDLER)) {
            DISPATCHER_CONTEXT dc;
            dc_init(&dc, &f, exc, w.site, 0, NULL);
            int d = call_handler((void *)f.handler, rec, f.est, exc, &dc, exc, call_site, start_k, !call_site);
            if (d == 0) { /* ExceptionContinueExecution: the filter may have edited *exc */
                *resume = *exc;
                return 1;
            }
        }
        w.cur = f.caller;
        w.site = 1;
    }
    return 0;
}

/* RtlDispatchException: the vectored handlers, then the frame-based handlers; the continue
 * handlers see every exception that is about to be resumed. */
static int dispatch(EXCEPTION_RECORD *rec, CONTEXT *exc, int call_site, CONTEXT *resume)
{
    if (!veh_call(0, rec, exc, resume) && !dispatch_frames(rec, exc, call_site, resume))
        return 0;
    CONTEXT again;
    if (veh_count[1] && veh_call(1, rec, resume, &again))
        *resume = again;
    return 1;
}

/* The top-level filter of the program (SetUnhandledExceptionFilter) gets the last word. */
static __thread int in_top_filter;

static int32_t top_filter(EXCEPTION_POINTERS *ep)
{
    void *flt = aw_unhandled_filter();
    if (!flt || in_top_filter) /* a filter that calls UnhandledExceptionFilter itself */
        return EXC_CONTINUE_SEARCH;
    in_top_filter = 1;
    int32_t r = ((filter_fn)flt)(ep, 0);
    in_top_filter = 0;
    return r;
}

static int unhandled(EXCEPTION_RECORD *rec, CONTEXT *exc, CONTEXT *resume)
{
    EXCEPTION_POINTERS ep = {rec, exc};
    if (top_filter(&ep) != EXC_CONTINUE_EXECUTION)
        return 0;
    *resume = *exc;
    return 1;
}

/* Called by programs and C runtimes (e.g. on a security check failure) as the default action:
 * the top-level filter runs; when it has nothing to say, the process is to terminate. */
API(kernel32, int32_t, UnhandledExceptionFilter, (EXCEPTION_POINTERS * ep))
{
    int32_t r = top_filter(ep);
    return r == EXC_CONTINUE_SEARCH ? EXC_EXECUTE_HANDLER : r;
}

API(ntdll, RUNTIME_FUNCTION *, RtlLookupFunctionEntry, (uint64_t pc, uint64_t *imagebase, void *history))
{
    (void)history;
    IMG im;
    if (!img_of(pc, &im))
        return NULL;
    if (imagebase)
        *imagebase = im.base;
    return im.n ? lookup_rva(&im, (uint32_t)(pc - im.base)) : NULL;
}

API(ntdll, void *, RtlVirtualUnwind, (uint32_t type, uint64_t imagebase, uint64_t pc, RUNTIME_FUNCTION *rf,
                                     CONTEXT *ctx, void **hdata, uint64_t *est, void *ctxptrs))
{
    (void)type;
    uint64_t handler = 0;
    uint32_t fl = 0;
    void *hd = NULL;
    uint64_t e = 0;
    if (!rf || !unwind_frame_p(imagebase, pc, rf, ctx, &e, &handler, &hd, &fl, (CTXPTRS *)ctxptrs))
        return NULL;
    if (hdata)
        *hdata = hd;
    if (est)
        *est = e;
    return (void *)handler;
}

/* ---- RaiseException -------------------------------------------------------- */
/* Entry stub: captures the caller's state (Rip = return address, Rsp = after it, callee-saved
 * registers untouched) into a CONTEXT and calls aw_seh_raise_c(ctx, args). */
__asm__(".text\n"
        ".globl __aw_kernel32_RaiseException\n"
        "__aw_kernel32_RaiseException:\n"
        "\tpush %rbp\n"
        "\tmov %rsp, %rbp\n"
        "\tsub $0x4f0, %rsp\n"
        "\tmov %rax, 0x78(%rsp)\n"
        "\tmovl $0x10000b, 0x30(%rsp)\n"
        "\tmov %rcx, 0x80(%rsp)\n"
        "\tmov %rdx, 0x88(%rsp)\n"
        "\tmov %rbx, 0x90(%rsp)\n"
        "\tlea 0x8(%rbp), %rax\n"         /* Rsp: at the return address (aw_raise_site) */
        "\tmov %rax, 0x98(%rsp)\n"
        "\tmov (%rbp), %rax\n"
        "\tmov %rax, 0xa0(%rsp)\n"
        "\tmov %rsi, 0xa8(%rsp)\n"
        "\tmov %rdi, 0xb0(%rsp)\n"
        "\tmov %r8, 0xb8(%rsp)\n"
        "\tmov %r9, 0xc0(%rsp)\n"
        "\tmov %r10, 0xc8(%rsp)\n"
        "\tmov %r11, 0xd0(%rsp)\n"
        "\tmov %r12, 0xd8(%rsp)\n"
        "\tmov %r13, 0xe0(%rsp)\n"
        "\tmov %r14, 0xe8(%rsp)\n"
        "\tmov %r15, 0xf0(%rsp)\n"
        "\tlea aw_raise_site+1(%rip), %rax\n"
        "\tmov %rax, 0xf8(%rsp)\n"
        /* EFlags, MxCsr and the selectors: the frame is not zeroed, and a handler resumes this context
         * (CoreCLR's catch of a managed exception does popf from it: stale TF, DF or AC bits trap,
         * copy backwards or fault) */
        "\tpushfq\n"
        "\tpop %rax\n"
        "\tmov %eax, 0x44(%rsp)\n"
        "\tstmxcsr 0x34(%rsp)\n"
        "\tmov %cs, %eax\n\tmov %ax, 0x38(%rsp)\n"
        "\tmov %ds, %eax\n\tmov %ax, 0x3a(%rsp)\n"
        "\tmov %es, %eax\n\tmov %ax, 0x3c(%rsp)\n"
        "\tmov %fs, %eax\n\tmov %ax, 0x3e(%rsp)\n"
        "\tmov %gs, %eax\n\tmov %ax, 0x40(%rsp)\n"
        "\tmov %ss, %eax\n\tmov %ax, 0x42(%rsp)\n"
        "\tfxsave 0x100(%rsp)\n"
        "\tmov %rcx, 0x4d0(%rsp)\n"
        "\tmov %rdx, 0x4d8(%rsp)\n"
        "\tmov %r8, 0x4e0(%rsp)\n"
        "\tmov %r9, 0x4e8(%rsp)\n"
        "\tmov %rsp, %rdi\n"
        "\tlea 0x4d0(%rsp), %rsi\n"
        "\tcall aw_seh_raise_c\n"
        "\thlt\n");

/* The context RaiseException dispatches starts inside RaiseException, as on Windows (in
 * KERNELBASE), not at its caller: handlers tell an exception raised on purpose from a fault in the
 * calling code by that (a managed runtime treats a fault whose address is in its own DLL as its own
 * crash). aw_raise_site+1 is that address: unwind data without codes, the return address at Rsp, and
 * a `ret` there, so a handler that continues execution returns from RaiseException. */
extern char aw_raise_site[];
extern const RUNTIME_FUNCTION aw_raise_pdata[1];
__asm__(".text\n\t.p2align 4\n"
        ".globl aw_raise_site\n"
        "aw_raise_site:\n"
        "\tnop\n\tret\n"         /* resuming the context (a handler continued execution) returns */
        "\tint3\n\tint3\n"
        ".Lrs_end:\n"
        "\t.p2align 2\n"
        ".Lrs_unwind:\n"
        "\t.byte 0x01, 0, 0, 0\n" /* v1, no prolog, no codes */
        "\t.p2align 2\n"
        ".globl aw_raise_pdata\n"
        "aw_raise_pdata:\n"
        "\t.long 0, .Lrs_end - aw_raise_site, .Lrs_unwind - aw_raise_site\n");

/* Resumes the context: loads every register it saved and jumps to Rip (RtlRestoreContext). */
__asm__(".text\n"
        ".globl aw_restore_context\n"
        "aw_restore_context:\n"
        "\tmov %rdi, %r11\n"
        "\tfxrstor 0x100(%r11)\n"
        "\tmov 0x90(%r11), %rbx\n"
        "\tmov 0xa0(%r11), %rbp\n"
        "\tmov 0xa8(%r11), %rsi\n"
        "\tmov 0xb0(%r11), %rdi\n"
        "\tmov 0xb8(%r11), %r8\n"
        "\tmov 0xc0(%r11), %r9\n"
        "\tmov 0xc8(%r11), %r10\n"
        "\tmov 0xd8(%r11), %r12\n"
        "\tmov 0xe0(%r11), %r13\n"
        "\tmov 0xe8(%r11), %r14\n"
        "\tmov 0xf0(%r11), %r15\n"
        "\tmov 0x80(%r11), %rcx\n"
        "\tmov 0x88(%r11), %rdx\n"
        "\tmov 0x78(%r11), %rax\n"
        "\tmov 0x98(%r11), %rsp\n"
        "\tjmp *0xf8(%r11)\n");

static void print_backtrace(CONTEXT *c);
void aw_seh_raise_c(CONTEXT *ctx, const uint64_t *a) __attribute__((used, noreturn));

void aw_seh_raise_c(CONTEXT *ctx, const uint64_t *a)
{
    EXCEPTION_RECORD rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = (uint32_t)a[0];
    rec.ExceptionFlags = (uint32_t)a[1] & EXC_NONCONTINUABLE;
    rec.ExceptionAddress = (void *)ctx->Rip;
    uint32_t n = (uint32_t)a[2];
    if (n > 15)
        n = 15;
    if (n && a[3])
        for (uint32_t i = 0; i < n; i++)
            rec.ExceptionInformation[i] = ((const uint64_t *)a[3])[i];
    rec.NumberParameters = n;
    CONTEXT resume;
    if (dispatch(&rec, ctx, 1, &resume) || unhandled(&rec, ctx, &resume))
        aw_restore_context(&resume);
    fprintf(stderr, "[anywin] unhandled exception %#x raised from %p\n", rec.ExceptionCode,
            (void *)*(const uint64_t *)ctx->Rsp);
    fprintf(stderr, "[anywin] backtrace (PE frames):\n");
    print_backtrace(ctx);
    fflush(stderr);
    __aw_kernel32_ExitProcess((UINT)rec.ExceptionCode);
    _exit(3);
}

void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);
AW_EXPORT_ENTRY(kernel32, "RaiseException", __aw_kernel32_RaiseException)

/* ---- host signals ---------------------------------------------------------- */
/* a handler that resumes at the faulting instruction without changing it faults again at once;
 * after many such rounds the fault is reported instead of looping forever */
static __thread uint64_t inplace_rip;
static __thread int inplace_count;

static void ctx_from_uc(const ucontext_t *uc, CONTEXT *c)
{
    const greg_t *g = uc->uc_mcontext.gregs;
    memset(c, 0, sizeof *c);
    c->ContextFlags = CTX_FULL;
    c->Rax = g[REG_RAX];
    c->Rcx = g[REG_RCX];
    c->Rdx = g[REG_RDX];
    c->Rbx = g[REG_RBX];
    c->Rsp = g[REG_RSP];
    c->Rbp = g[REG_RBP];
    c->Rsi = g[REG_RSI];
    c->Rdi = g[REG_RDI];
    c->R8 = g[REG_R8];
    c->R9 = g[REG_R9];
    c->R10 = g[REG_R10];
    c->R11 = g[REG_R11];
    c->R12 = g[REG_R12];
    c->R13 = g[REG_R13];
    c->R14 = g[REG_R14];
    c->R15 = g[REG_R15];
    c->Rip = g[REG_RIP];
    c->EFlags = (uint32_t)g[REG_EFL];
    if (uc->uc_mcontext.fpregs) {
        memcpy(c->FltSave, uc->uc_mcontext.fpregs, sizeof c->FltSave);
        c->MxCsr = *(const uint32_t *)(c->FltSave + 24);
    }
}

static void ctx_to_uc(const CONTEXT *c, ucontext_t *uc)
{
    greg_t *g = uc->uc_mcontext.gregs;
    g[REG_RAX] = c->Rax;
    g[REG_RCX] = c->Rcx;
    g[REG_RDX] = c->Rdx;
    g[REG_RBX] = c->Rbx;
    g[REG_RSP] = c->Rsp;
    g[REG_RBP] = c->Rbp;
    g[REG_RSI] = c->Rsi;
    g[REG_RDI] = c->Rdi;
    g[REG_R8] = c->R8;
    g[REG_R9] = c->R9;
    g[REG_R10] = c->R10;
    g[REG_R11] = c->R11;
    g[REG_R12] = c->R12;
    g[REG_R13] = c->R13;
    g[REG_R14] = c->R14;
    g[REG_R15] = c->R15;
    g[REG_RIP] = c->Rip;
    g[REG_EFL] = c->EFlags;
    if (uc->uc_mcontext.fpregs)
        memcpy(uc->uc_mcontext.fpregs, c->FltSave, sizeof c->FltSave);
}

/* ---- the context of a suspended thread (SuspendThread, Get/SetThreadContext: sync.c) ---------- */
size_t aw_ctx_size(void) { return sizeof(CONTEXT); }

/* The context a suspend signal interrupted. During a fault's dispatch the thread runs on the signal
 * stack, which is not its stack: the faulting context is reported instead, and since resuming it
 * is the dispatch's business it cannot be changed (returns 0). */
int aw_ctx_capture(const void *uc, void *out)
{
    const ucontext_t *u = uc;
    CONTEXT *c = out;
    int live = !(fault_ctx && on_altstack((uint64_t)u->uc_mcontext.gregs[REG_RSP]));
    if (live)
        ctx_from_uc(u, c);
    else
        memcpy(c, fault_ctx, sizeof *c);
    c->SegCs = 0x33; /* the selectors a Windows x64 thread runs with */
    c->SegSs = c->SegDs = c->SegEs = c->SegGs = 0x2b;
    c->SegFs = 0x53;
    return live;
}

void aw_ctx_apply(const void *ctx, void *uc) { ctx_to_uc(ctx, uc); }

/* copy the parts of a context that flags select (CONTEXT_CONTROL, _INTEGER, _SEGMENTS,
 * _FLOATING_POINT; debug registers are always 0) */
static void ctx_copy_parts(CONTEXT *d, const CONTEXT *s, uint32_t f)
{
    if (f & 1) {
        d->SegCs = s->SegCs;
        d->SegSs = s->SegSs;
        d->EFlags = s->EFlags;
        d->Rsp = s->Rsp;
        d->Rip = s->Rip;
    }
    if (f & 2) {
        uint64_t rsp = d->Rsp;
        memcpy(&d->Rax, &s->Rax, (size_t)((char *)&d->Rip - (char *)&d->Rax));
        d->Rsp = rsp; /* Rsp is a control register */
    }
    if (f & 4) {
        d->SegDs = s->SegDs;
        d->SegEs = s->SegEs;
        d->SegFs = s->SegFs;
        d->SegGs = s->SegGs;
    }
    if (f & 8) {
        memcpy(d->FltSave, s->FltSave, sizeof d->FltSave);
        d->MxCsr = s->MxCsr;
    }
}

/* GetThreadContext: the parts dst->ContextFlags asks for */
void aw_ctx_get(void *dst, const void *src)
{
    CONTEXT *d = dst;
    uint32_t f = d->ContextFlags;
    ctx_copy_parts(d, src, f);
    if (f & 0x10)
        d->Dr0 = d->Dr1 = d->Dr2 = d->Dr3 = d->Dr6 = d->Dr7 = 0;
    d->ContextFlags = f & 0x10001fu;
}

/* SetThreadContext: the parts src->ContextFlags names replace those of the saved context */
void aw_ctx_set(void *dst, const void *src)
{
    const CONTEXT *s = src;
    ctx_copy_parts(dst, s, s->ContextFlags);
}

/* GetThreadContext on the calling thread */
void aw_ctx_self(void *dst)
{
    CONTEXT here;
    __aw_ntdll_RtlCaptureContext(&here);
    aw_ctx_get(dst, &here);
}

/* Crash report: the PE frames of the faulting thread as module+rva, walked with the unwind tables
 * (a frame at a pc that is not code is taken as a call through a bad pointer: [rsp] is the caller). */
static void print_backtrace(CONTEXT *c)
{
    int site = 0;
    int busy = seh_busy;
    seh_busy = 1; /* a fault while walking a corrupt stack ends the report, not the dispatcher */
    for (int i = 0; i < 48; i++) {
        uint64_t pc = c->Rip;
        int mi = aw_mod_find_addr(site ? pc - 1 : pc);
        const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
        if (m)
            fprintf(stderr, "[anywin]   #%-2d %#llx %s+%#llx\n", i, (unsigned long long)pc, m->name,
                    (unsigned long long)(pc - m->base));
        else
            fprintf(stderr, "[anywin]   #%-2d %#llx\n", i, (unsigned long long)pc);
        FRAME f;
        if (!m && !site && pc < 0x10000) { /* Rip 0 and the like: a leaf whose caller is on top of the stack */
            c->Rip = *(const uint64_t *)c->Rsp;
            c->Rsp += 8;
        } else if (seh_step(c, site, &f)) {
            *c = f.caller;
        } else
            break;
        site = 1;
        if (!c->Rip)
            break;
    }
    seh_busy = busy;
}

void aw_seh_print_backtrace(void *uc_)
{
    CONTEXT c;
    ctx_from_uc(uc_, &c);
    fprintf(stderr, "[anywin] backtrace (PE frames):\n");
    print_backtrace(&c);
}

/* Converts a host fault into a Windows exception. Returns 1 when a handler resumed execution
 * (the ucontext is rewritten and the kernel restores it), 0 when the fault is unhandled: the
 * caller (start.c) then prints the RIP/RVA report and terminates with the signal. */
void aw_crash_report(int sig, siginfo_t *si, void *uc_);
int aw_vmem_contains(uintptr_t addr); /* k32_mem.c */

/* ---- a fault's dispatch on the thread's own stack -------------------------------------------
 * As on Windows (KiUserExceptionDispatcher), a fault is dispatched on the stack of the thread that
 * faulted, below its stack pointer: the signal handler only copies the context and the record
 * there and returns into aw_seh_fault_tramp, which runs the dispatch as ordinary code. Handlers
 * then run on the stack the TEB names, and code that leaves the dispatch on its own (a managed
 * runtime restoring the context after a catch itself, never calling back) lands on the stack it
 * left. A fault inside a handler is dispatched the same way, nested. The signal stack is still
 * used for a stack overflow and for a stack that is not a Win32 thread's. */
typedef struct {
    CONTEXT ctx;
    EXCEPTION_RECORD rec;
    ucontext_t uc; /* for the report when nothing handles the fault */
    struct _libc_fpstate fp;
    siginfo_t si;
    uint64_t fetch_pc;
    int fetch, sig, winsig;
} __attribute__((aligned(64))) fault_frame;

/* the dispatches on the thread's stack in progress, innermost last; one whose frame is below the
 * stack pointer of a new fault was left without return (see kstk) */
#define FMAX 16
static __thread uint64_t fstk[FMAX];
static __thread int fdepth;

static int fault_depth(uint64_t rsp)
{
    while (fdepth && fstk[fdepth - 1] < rsp)
        fdepth--;
    return fdepth;
}

void aw_seh_fault_tramp(void) __attribute__((noreturn));
void aw_seh_fault_dispatch_c(fault_frame *f) __attribute__((used, noreturn));
void aw_restore_full(const CONTEXT *c, uint64_t *iret) __attribute__((noreturn));

/* aw_seh_fault_tramp: entered with rsp at the fault frame (64-byte aligned).
 * aw_restore_full(ctx, iret): every integer register, the FPU/SSE state and, through iretq,
 * Rip, EFlags and Rsp exactly (a fault resumed where it happened needs r11 and the flags) */
__asm__(".text\n\t.p2align 4\n"
        ".globl aw_seh_fault_tramp\n"
        "aw_seh_fault_tramp:\n"
        "\tmov %rsp, %rdi\n"
        "\tcall aw_seh_fault_dispatch_c\n"
        "\tud2\n"
        "\t.p2align 4\n"
        ".globl aw_restore_full\n"
        "aw_restore_full:\n"
        "\tfxrstor 0x100(%rdi)\n"
        "\tmov %rsi, %rsp\n"
        "\tmov 0x78(%rdi), %rax\n"
        "\tmov 0x80(%rdi), %rcx\n"
        "\tmov 0x88(%rdi), %rdx\n"
        "\tmov 0x90(%rdi), %rbx\n"
        "\tmov 0xa0(%rdi), %rbp\n"
        "\tmov 0xa8(%rdi), %rsi\n"
        "\tmov 0xb8(%rdi), %r8\n"
        "\tmov 0xc0(%rdi), %r9\n"
        "\tmov 0xc8(%rdi), %r10\n"
        "\tmov 0xd0(%rdi), %r11\n"
        "\tmov 0xd8(%rdi), %r12\n"
        "\tmov 0xe0(%rdi), %r13\n"
        "\tmov 0xe8(%rdi), %r14\n"
        "\tmov 0xf0(%rdi), %r15\n"
        "\tmov 0xb0(%rdi), %rdi\n"
        "\tiretq\n");

static void __attribute__((noreturn)) resume_full(const CONTEXT *c)
{
    uint64_t iret[5] __attribute__((aligned(16)));
    uint16_t cs, ss;
    __asm__ volatile("mov %%cs, %0\n\tmov %%ss, %1" : "=r"(cs), "=r"(ss));
    iret[0] = c->Rip;
    iret[1] = cs;
    iret[2] = (c->EFlags & 0x254dd5u) | 0x202u; /* the flags user code may set */
    iret[3] = c->Rsp;
    iret[4] = ss;
    abandon_below(c->Rsp);
    aw_restore_full(c, iret);
}

void aw_seh_fault_dispatch_c(fault_frame *f)
{
    int fetch = fetch_fault_set, depth = fault_depth((uint64_t)(uintptr_t)f);
    uint64_t fetch_pc = fetch_fault_pc;
    fstk[depth] = (uint64_t)(uintptr_t)f; /* aw_seh_signal left room */
    fdepth = depth + 1;
    fetch_fault_set = f->fetch;
    fetch_fault_pc = f->fetch_pc;
    CONTEXT resume;
    int resumed = dispatch(&f->rec, &f->ctx, 0, &resume);
    if (!resumed)
        resumed = unhandled(&f->rec, &f->ctx, &resume);
    fdepth = depth;
    fetch_fault_set = fetch;
    fetch_fault_pc = fetch_pc;
    if (resumed) {
        uint64_t rip = (uint64_t)(uintptr_t)f->rec.ExceptionAddress;
        inplace_rip = resume.Rip == rip ? rip : 0;
        resume_full(&resume);
    }
    (void)aw_msvcrt_fault_signal(f->winsig);
    fprintf(stderr, "[anywin] unhandled exception %#x\n", f->rec.ExceptionCode);
    aw_crash_report(f->sig, &f->si, &f->uc);
    fflush(NULL);
    _exit((int)f->rec.ExceptionCode);
}

/* moves the dispatch of the fault in uc to the thread's stack; 0 when that stack cannot take it */
static int thread_stack_dispatch(ucontext_t *uc, siginfo_t *si, int sig, int winsig, const CONTEXT *ctx,
                                 const EXCEPTION_RECORD *rec)
{
    uint8_t *t = (uint8_t *)aw_teb_current();
    uint64_t rsp = ctx->Rsp;
    if (!t || on_altstack(rsp))
        return 0;
    uint64_t base = (uint64_t)(uintptr_t) * (void **)(t + AW_TEB_STACKBASE);
    uint64_t lo = (uint64_t)(uintptr_t) * (void **)(t + AW_TEB_DEALLOCSTACK);
    if (!lo)
        lo = (uint64_t)(uintptr_t) * (void **)(t + AW_TEB_STACKLIMIT);
    /* below the stack pointer and the red zone a System V function may use */
    uint64_t at = (rsp - 128 - sizeof(fault_frame)) & ~(uint64_t)63;
    if (rsp > base || at > rsp || at < lo + 0x10000)
        return 0;
    fault_frame *f = (fault_frame *)(uintptr_t)at;
    f->ctx = *ctx;
    f->rec = *rec;
    f->si = *si;
    memcpy(&f->uc, uc, sizeof *uc);
    if (uc->uc_mcontext.fpregs) {
        f->fp = *uc->uc_mcontext.fpregs;
        f->uc.uc_mcontext.fpregs = &f->fp;
    }
    f->fetch = fetch_fault_set;
    f->fetch_pc = fetch_fault_pc;
    fetch_fault_set = 0;
    f->sig = sig;
    f->winsig = winsig;
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)at;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)aw_seh_fault_tramp;
    uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x500; /* DF, TF */
    if (uc->uc_mcontext.fpregs) { /* the dispatcher runs with the default FPU/SSE control */
        uc->uc_mcontext.fpregs->cwd = 0x37f;
        uc->uc_mcontext.fpregs->swd = 0;
        uc->uc_mcontext.fpregs->mxcsr = 0x1f80;
    }
    return 1;
}

int aw_seh_signal(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
    if (sig == SIGSEGV && aw_kusd_fault(si->si_addr))
        return 1; /* first read of KUSER_SHARED_DATA: the page is filled and readable now */
    uint32_t code;
    int winsig;
    uint64_t addr = (uint64_t)si->si_addr;
    uint64_t rsp = uc->uc_mcontext.gregs[REG_RSP];
    /* the thread's stack: growth through its guard page needs no handler (k32_stack.c) */
    int stk = sig == SIGSEGV ? aw_stack_fault(addr, uc->uc_mcontext.gregs[REG_RIP]) : 0;
    if (stk == 1)
        return 1;
    if (stk == 4)
        stk = -1; /* the stack's own committed page: never an overflow */
    if (seh_busy)
        return 0; /* a fault while dispatching a fault on the signal stack: report it and stop */
    if (fault_depth(rsp)) {
        /* inside a dispatch on the thread's stack: a handler's own code faulting is dispatched
         * (nested, as on Windows); a fault in the dispatcher (a corrupt stack) is reported */
        uint64_t pc = uc->uc_mcontext.gregs[REG_RIP];
        if (fdepth >= FMAX || (aw_mod_find_addr(pc) < 0 && aw_vmem_contains(pc) != 1))
            return 0;
    }
    switch (sig) {
    case SIGSEGV:
    case SIGBUS:
        code = STATUS_ACCESS_VIOLATION;
        if (stk == 2)
            code = STATUS_STACK_OVERFLOW;
        else if (stk <= 0 && sig == SIGSEGV && aw_vmem_guard_fault(addr))
            code = STATUS_GUARD_PAGE_VIOLATION; /* the page is accessible again (one-shot) */
        /* not a Win32 stack (a fiber's): a fault just below the stack pointer is its guard page */
        else if (!stk && addr < rsp + 0x1000 && addr + 0x10000 >= rsp)
            code = STATUS_STACK_OVERFLOW;
        winsig = 11; /* SIGSEGV: the C signal() number the program knows */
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
    default:
        return 0;
    }

    uint64_t rip = uc->uc_mcontext.gregs[REG_RIP];
    /* __fastfail (int 0x29) reaches Linux as a general protection fault. On Windows it is not an
     * exception: no handler sees it and the process ends at once with STATUS_STACK_BUFFER_OVERRUN
     * (the fail code in RCX). */
    if (sig == SIGSEGV && si->si_code == SI_KERNEL && aw_mod_find_addr(rip) >= 0 &&
        ((const uint8_t *)rip)[0] == 0xcd && ((const uint8_t *)rip)[1] == 0x29) {
        fprintf(stderr, "[anywin] fast fail (__fastfail code %llu) at %p: process terminated\n",
                (unsigned long long)uc->uc_mcontext.gregs[REG_RCX], (void *)rip);
        aw_crash_report(sig, si, uc_);
        fflush(NULL);
        _exit((int)STATUS_STACK_BUFFER_OVERRUN);
    }
    if (rip == inplace_rip) {
        if (++inplace_count > 64)
            return 0;
    } else {
        inplace_rip = 0;
        inplace_count = 0;
    }

    CONTEXT ctx, resume;
    ctx_from_uc(uc, &ctx);
    EXCEPTION_RECORD rec;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = code;
    rec.ExceptionAddress = (void *)rip;
    if (code == STATUS_ACCESS_VIOLATION || code == STATUS_STACK_OVERFLOW || code == STATUS_GUARD_PAGE_VIOLATION) {
        rec.NumberParameters = 2;
        rec.ExceptionInformation[0] = (uc->uc_mcontext.gregs[REG_ERR] & 2) ? 1 : 0;
        rec.ExceptionInformation[1] = addr;
        if (addr == rip)
            rec.ExceptionInformation[0] = 8; /* EXCEPTION_EXECUTE_FAULT: the instruction fetch faulted */
    }

    if (rec.NumberParameters == 2 && addr == rip && aw_mod_find_addr(rip) < 0) {
        rec.ExceptionInformation[0] = 8; /* EXCEPTION_EXECUTE_FAULT: Rip is not code */
        fetch_fault_set = 1;             /* walk the faulting frame as a leaf (seh_step) */
        fetch_fault_pc = rip;
    }

    if (aw_debug) {
        int mi = aw_mod_find_addr(rip);
        const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
        aw_log("fault %#x at rip %#llx (%s+%#llx) addr %#llx rsp %#llx", code, (unsigned long long)rip,
               m ? m->name : "?", m ? (unsigned long long)(rip - m->base) : 0ULL, (unsigned long long)addr,
               (unsigned long long)rsp);
    }
    if (code != STATUS_STACK_OVERFLOW && thread_stack_dispatch(uc, si, sig, winsig, &ctx, &rec))
        return 1;
    seh_busy = 1;
    fault_ctx = &ctx;
    alt_teb_enter();
    int resumed = dispatch(&rec, &ctx, 0, &resume);
    if (!resumed)
        resumed = unhandled(&rec, &ctx, &resume);
    alt_teb_leave();
    seh_busy = 0;
    fetch_fault_set = 0;
    if (resumed) {
        ctx_to_uc(&resume, uc);
        inplace_rip = resume.Rip == rip ? rip : 0;
        return 1;
    }
    /* the C runtime's signal() handler (if the program installed one) runs before the report */
    (void)aw_msvcrt_fault_signal(winsig);
    fprintf(stderr, "[anywin] unhandled exception %#x\n", code);
    aw_crash_report(sig, si, uc_);
    /* the process ends with the exception code as its exit status, as on Windows; an unhandled
     * exception terminates without DllMain(PROCESS_DETACH) (it runs only for ExitProcess) */
    fflush(NULL);
    _exit((int)code);
    return 0;
}

static void seh_fault(int sig, siginfo_t *si, void *uc)
{
    if (aw_seh_signal(sig, si, uc))
        return;
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Alternate signal stack and the fault handlers. start.c installs its own handlers after this
 * call (see the report); both route to aw_seh_signal. */
void aw_seh_init(void)
{
    if (!aw_seh_add_function_table(aw_raise_pdata, 1, (uint64_t)(uintptr_t)aw_raise_site) ||
        !aw_seh_add_function_table(aw_seh_call_pdata, 1, (uint64_t)(uintptr_t)aw_seh_call_k_base))
        aw_fatal("cannot register the exception dispatcher's unwind data");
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
}


/* kernel32 names for the unwind helpers Rust and MinGW code import from KERNEL32 */
API(kernel32, int, __C_specific_handler, (EXCEPTION_RECORD * rec, uint64_t frame, CONTEXT *ctx, DISPATCHER_CONTEXT *dc))
{
    return __aw_msvcrt___C_specific_handler(rec, frame, ctx, dc);
}

API(kernel32, RUNTIME_FUNCTION *, RtlLookupFunctionEntry, (uint64_t pc, uint64_t *imagebase, void *history))
{
    return __aw_ntdll_RtlLookupFunctionEntry(pc, imagebase, history);
}

API(kernel32, void *, RtlVirtualUnwind, (uint32_t type, uint64_t imagebase, uint64_t pc, RUNTIME_FUNCTION *rf,
                                         CONTEXT *ctx, void **hdata, uint64_t *est, void *ctxptrs))
{
    return __aw_ntdll_RtlVirtualUnwind(type, imagebase, pc, rf, ctx, hdata, est, ctxptrs);
}
