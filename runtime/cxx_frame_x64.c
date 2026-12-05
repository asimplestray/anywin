/* anywin runtime - MSVC C++ frame handlers for x86-64 programs: __CxxFrameHandler3 (the tables of
 * Visual C++ up to 2017, and of clang) and __CxxFrameHandler4 (the compressed tables Visual C++
 * 2019 and later emit, vcruntime140_1.dll).
 *
 * Both describe a function by states: an IP-to-state map, an unwind map (state -> previous state
 * and the destructor funclet to run) and try blocks ([tryLow, tryHigh] states, catch states up to
 * catchHigh, the catch clauses). Catch blocks are funclets with their own unwind data, called with
 * rdx = the establisher frame of the function that holds them; a catch funclet's frame finds that
 * frame at a fixed offset of its own (HandlerType.dispFrame, FH4: FuncInfo4.dispFrame).
 *
 * First pass: the try blocks containing the frame's state, innermost first; the first clause that
 * takes the exception gets a copy of the thrown object; then the second pass runs up to this frame
 * (aw_seh_unwind_frames, seh.c), the frame is unwound to tryLow, and the catch funclet is called.
 * As in Windows (unwind consolidation), the funclet runs *below* the frames of the dispatch, so the
 * thrown object, which lives in the thrower's frame, is still intact; a trampoline with unwind data
 * of its own (a machine frame holding the target frame's Rip/Rsp, and the target frame's
 * nonvolatile registers loaded) makes the frames below the funclet walk straight back into the
 * function, and its language handler ends the catch when an exception leaves the funclet. The
 * funclet returns the continuation address (FH4 with continuation addresses in the tables: their
 * index), where the target frame's context resumes.
 *
 * While a catch block runs, the frame that holds it has been unwound to tryLow, but its Rip still
 * lies inside the try block: the state is tracked by the runtime (cxx_state_*) instead of the
 * compiler's UnwindHelp slot, the same way for FH3 and FH4. Unwinding a catch funclet's own frame
 * stops at its try block's tryHigh: the states below belong to the function's frame, which is
 * unwound next. */
#include "cxx_eh.h"
#include <pthread.h>

typedef struct {
    uint32_t BeginAddress, EndAddress, UnwindData;
} runtime_function;

typedef struct {
    uint64_t ControlPc, ImageBase;
    runtime_function *FunctionEntry;
    uint64_t EstablisherFrame, TargetIp;
    void *ContextRecord;
    void *LanguageHandler, *HandlerData, *HistoryTable;
    uint32_t ScopeIndex, Fill0;
    uint32_t ControlPcIsUnwind;
    uint32_t TargetFrameSet;
} dispatcher_context;

/* CONTEXT (x64): only the fields read here */
#define CTX_SIZE 0x4d0
#define CTX_RSP 0x98
#define CTX_RIP 0xf8

extern void aw_seh_unwind_frames(uint64_t target, void *rec, void *out, void *history);
extern void aw_seh_resume(const void *ctx) __attribute__((noreturn));
extern uint64_t aw_seh_call_nested(void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
extern int aw_seh_on_altstack(void);
extern void aw_seh_abandon_below(uint64_t rsp);
extern void aw_seh_unwind_to_ip(uint64_t target, uint64_t ip, void *rec, uint64_t retval, void *history)
    __attribute__((noreturn));
extern int aw_seh_add_function_table(const void *table, uint32_t count, uint64_t base);

/* ---- the catch trampoline ---------------------------------------------------------------------- */
typedef struct {
    uint8_t ctx[CTX_SIZE];  /* 0x000 the target frame's context */
    uint64_t funclet;       /* 0x4d0 */
    uint64_t frame;         /* 0x4d8 rdx for the funclet: the function's establisher frame */
    uint64_t stack;         /* 0x4e0 rsp to run on, 0: the current stack */
    cxx_catch *entry;       /* 0x4e8 */
    uint64_t target;        /* the frame the catch belongs to (state tracking) */
    uint64_t ret[2];        /* FH4: continuation addresses, the funclet returns the index */
    int nret;
} __attribute__((aligned(16))) catch_info;
_Static_assert(offsetof(catch_info, funclet) == 0x4d0 && offsetof(catch_info, entry) == 0x4e8, "catch_info");

void aw_cxx_catch_tramp(catch_info *info) __attribute__((noreturn));
void aw_cxx_catch_done(catch_info *info, uint64_t ret) __attribute__((used, noreturn));
int WINAPI aw_cxx_catch_frame_handler(cxx_exception_record *rec, uint64_t frame, void *ctx,
                                      dispatcher_context *dc) __attribute__((used));
int aw_cxx_translate_thunk(void *fn, unsigned code, void *ep, void *out);
int WINAPI aw_cxx_translate_frame_handler(cxx_exception_record *rec, uint64_t frame, void *ctx,
                                          dispatcher_context *dc) __attribute__((used));
extern const runtime_function aw_cxx_tramp_pdata[2];
extern char aw_cxx_tramp_base[], aw_cxx_translate_resume[];

/* aw_cxx_catch_tramp(info), SysV. Unwind data: PUSH_MACHFRAME (target Rip/Rsp), ALLOC_SMALL 0x30;
 * the establisher frame (rsp after the prolog) holds info at +0x20.
 * aw_cxx_translate_thunk(fn, code, ep, out), SysV: calls the translator fn(code, ep) (ms_abi);
 * returns 1 when its handler caught the C++ exception the translator threw (into *out).
 * Unwind data: PUSH_NONVOL rbp, ALLOC_SMALL 0x30; out at +0x20 of the establisher frame. */
__asm__(".text\n\t.p2align 4\n"
        ".globl aw_cxx_tramp_base\n"
        "aw_cxx_tramp_base:\n"
        ".globl aw_cxx_catch_tramp\n"
        "aw_cxx_catch_tramp:\n"
        "\tmov %rdi, %r11\n"
        "\tmov 0x4e0(%r11), %rax\n"
        "\ttest %rax, %rax\n"
        "\tjz 1f\n"
        "\tmov %rax, %rsp\n"
        "1:\tpushq $0\n"                 /* SS */
        "\tpushq 0x98(%r11)\n"           /* RSP */
        "\tpushq $0\n"                   /* EFLAGS */
        "\tpushq $0\n"                   /* CS */
        "\tpushq 0xf8(%r11)\n"           /* RIP */
        ".Lct_mach:\n"
        "\tsub $0x30, %rsp\n"
        ".Lct_prolog:\n"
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
        "\tmov 0x4d8(%r11), %rdx\n"
        "\txor %ecx, %ecx\n"
        "\tcall *0x4d0(%r11)\n"
        "\tmov 0x20(%rsp), %rdi\n"
        "\tmov %rax, %rsi\n"
        "\tcall aw_cxx_catch_done\n"
        "\tint3\n"
        ".Lct_end:\n"
        "\t.p2align 4\n"
        ".globl aw_cxx_translate_thunk\n"
        "aw_cxx_translate_thunk:\n"
        "\tpush %rbp\n"
        ".Ltr_push:\n"
        "\tsub $0x30, %rsp\n"
        ".Ltr_prolog:\n"
        "\tmov %rcx, 0x20(%rsp)\n"
        "\tmov %rdi, %rax\n"
        "\tmov %esi, %ecx\n"
        "\tcall *%rax\n"
        "\txor %eax, %eax\n"
        ".globl aw_cxx_translate_resume\n"
        "aw_cxx_translate_resume:\n"
        "\tadd $0x30, %rsp\n"
        "\tpop %rbp\n"
        "\tret\n"
        ".Ltr_end:\n"
        "\t.p2align 2\n"
        ".Lct_handler:\n"
        "\tjmp aw_cxx_catch_frame_handler\n"
        ".Ltr_handler:\n"
        "\tjmp aw_cxx_translate_frame_handler\n"
        "\t.p2align 2\n"
        ".Lct_unwind:\n"
        "\t.byte 0x19, .Lct_prolog - aw_cxx_tramp_base, 2, 0\n" /* v1, EHANDLER|UHANDLER */
        "\t.byte .Lct_prolog - aw_cxx_tramp_base, 0x52\n"     /* ALLOC_SMALL 0x30 */
        "\t.byte .Lct_mach - aw_cxx_tramp_base, 0x0a\n"       /* PUSH_MACHFRAME */
        "\t.long .Lct_handler - aw_cxx_tramp_base\n"
        "\t.long 0\n"
        ".Ltr_unwind:\n"
        "\t.byte 0x19, .Ltr_prolog - aw_cxx_translate_thunk, 2, 0\n"
        "\t.byte .Ltr_prolog - aw_cxx_translate_thunk, 0x52\n" /* ALLOC_SMALL 0x30 */
        "\t.byte .Ltr_push - aw_cxx_translate_thunk, 0x50\n"   /* PUSH_NONVOL rbp */
        "\t.long .Ltr_handler - aw_cxx_tramp_base\n"
        "\t.long 0\n"
        "\t.p2align 2\n"
        ".globl aw_cxx_tramp_pdata\n"
        "aw_cxx_tramp_pdata:\n"
        "\t.long 0, .Lct_end - aw_cxx_tramp_base, .Lct_unwind - aw_cxx_tramp_base\n"
        "\t.long aw_cxx_translate_thunk - aw_cxx_tramp_base, .Ltr_end - aw_cxx_tramp_base, "
        ".Ltr_unwind - aw_cxx_tramp_base\n");

static pthread_once_t tramp_once = PTHREAD_ONCE_INIT;
static void tramp_register(void)
{
    if (!aw_seh_add_function_table(aw_cxx_tramp_pdata, 2, (uint64_t)(uintptr_t)aw_cxx_tramp_base))
        aw_fatal("C++ exceptions: cannot register the catch trampoline's unwind data");
}

/* the trampoline's frame: an exception leaving the catch funclet ends the catch */
int WINAPI aw_cxx_catch_frame_handler(cxx_exception_record *rec, uint64_t frame, void *ctx, dispatcher_context *dc)
{
    (void)ctx, (void)dc;
    catch_info *info = *(catch_info **)(frame + 0x20);
    if (rec->ExceptionFlags & EXC_UNWIND_MASK)
        cxx_catch_end(info->entry, 0, rec);
    return CXX_DISP_CONTINUE_SEARCH;
}

void aw_cxx_catch_done(catch_info *info, uint64_t ret)
{
    if (info->nret) {
        if (ret >= (uint64_t)info->nret) {
            aw_log("C++ catch funclet returned %#llx, not a continuation index", (unsigned long long)ret);
            cxx_terminate();
        }
        ret = info->ret[ret];
    }
    cxx_catch_end(info->entry, 1, NULL);
    cxx_state_clear(info->target);
    uint8_t ctx[CTX_SIZE] __attribute__((aligned(16)));
    memcpy(ctx, info->ctx, CTX_SIZE);
    memcpy(ctx + CTX_RIP, &ret, 8);
    uint64_t rsp;
    memcpy(&rsp, ctx + CTX_RSP, 8);
    cxx_state_purge(rsp);
    aw_seh_resume(ctx);
}

/* ---- translators (_set_se_translator) ------------------------------------------------------- */
typedef struct {
    cxx_exception_record rec;
} translate_out;

int WINAPI aw_cxx_translate_frame_handler(cxx_exception_record *rec, uint64_t frame, void *ctx,
                                          dispatcher_context *dc)
{
    (void)ctx;
    if ((rec->ExceptionFlags & EXC_UNWIND_MASK) || !cxx_is_cxx_exception(rec))
        return CXX_DISP_CONTINUE_SEARCH;
    translate_out *out = *(translate_out **)(frame + 0x20);
    const cxx_exception_record *r = rec;
    if (!rec->ExceptionInformation[2] && cxx_rethrow_record())
        r = cxx_rethrow_record();
    out->rec = *r;
    if (r == rec) /* the translator's frame, where the object lives, is unwound next */
        cxx_relocate_thrown(&out->rec);
    aw_seh_unwind_to_ip(frame, (uint64_t)(uintptr_t)aw_cxx_translate_resume, rec, 1, dc->HistoryTable);
}

static int translate(cxx_exception_record *rec, void *ctx, cxx_exception_record *out)
{
    void *fn = cxx_se_translator();
    if (!fn)
        return 0;
    pthread_once(&tramp_once, tramp_register);
    struct {
        cxx_exception_record *rec;
        void *ctx;
    } ep = {rec, ctx};
    translate_out o;
    if (!aw_cxx_translate_thunk(fn, rec->ExceptionCode, &ep, &o))
        return 0;
    *out = o.rec;
    out->ExceptionFlags &= ~(EXC_UNWIND_MASK | EXC_TARGET_UNWIND);
    return 1;
}

/* ---- the frame being examined ------------------------------------------------------------------ */
typedef struct {
    cxx_exception_record *rec;
    void *ctx;
    dispatcher_context *dc;
    uint64_t est, parent;  /* the walked frame; the function's frame (differs in a catch funclet) */
    int state;             /* the frame's current state */
    int skip;              /* try blocks up to this index are not searched (a catch of this frame runs) */
    int (*unwind)(const void *fd, int from, int to); /* runs destructors, returns the final state */
    const void *fd;
} frame_ref;

/* the clause chosen: catch it */
typedef struct {
    int try_low, try_index;
    uint32_t adjectives;
    const cxx_type_descriptor *type;
    int32_t disp;
    uint64_t funclet;
    uint64_t ret[2];
    int nret;
} clause;

static void __attribute__((noreturn)) catch_it(frame_ref *f, const clause *cl, const cxx_catchable_type *ct,
                                               const cxx_thrown *t)
{
    pthread_once(&tramp_once, tramp_register);
    if (ct && cl->disp)
        cxx_build_catch_object((void *)(f->parent + (int64_t)cl->disp), cl->adjectives, cl->type, ct, t);

    catch_info local_info;
    cxx_catch local_entry;
    catch_info *info = &local_info;
    cxx_catch *entry = &local_entry;
    aw_seh_unwind_frames(f->est, f->rec, info->ctx, f->dc->HistoryTable);
    f->rec->ExceptionFlags &= ~(EXC_UNWIND_MASK | EXC_TARGET_UNWIND);
    cxx_state_set(f->est, f->unwind(f->fd, f->state, cl->try_low), cl->try_index);

    info->stack = 0;
    if (aw_seh_on_altstack()) {
        /* a fault's dispatch runs on the signal stack: the catch block runs on the thread's stack,
         * below the target frame (what lies there is dead: no C++ object for a structured exception) */
        uint64_t rsp;
        memcpy(&rsp, info->ctx + CTX_RSP, 8);
        uint64_t blk = (rsp - 0x200 - sizeof(catch_info) - sizeof(cxx_catch)) & ~(uint64_t)63;
        catch_info *ni = (catch_info *)(uintptr_t)blk;
        cxx_catch *ne = (cxx_catch *)(uintptr_t)(blk + sizeof(catch_info));
        memcpy(ni->ctx, info->ctx, CTX_SIZE);
        info = ni;
        entry = ne;
        info->stack = blk - 8;
        aw_seh_abandon_below(info->stack);
    }
    cxx_catch_begin(entry, f->rec, f->ctx);
    info->funclet = cl->funclet;
    info->frame = f->parent;
    info->entry = entry;
    info->target = f->est;
    info->nret = cl->nret;
    info->ret[0] = cl->ret[0];
    info->ret[1] = cl->ret[1];
    TRACE("C++ catch: funclet %#llx, frame %#llx", (unsigned long long)cl->funclet, (unsigned long long)f->parent);
    aw_cxx_catch_tramp(info);
}

/* common first-pass prelude: `throw;`, translators. Returns 0 to let the exception pass. */
static int resolve_exception(frame_ref *f, int has_try_here, cxx_exception_record *translated, int *is_cxx)
{
    *is_cxx = cxx_is_cxx_exception(f->rec);
    if (*is_cxx && !f->rec->ExceptionInformation[2]) {
        cxx_exception_record *cur = cxx_rethrow_record();
        if (!cur) {
            aw_log("C++ exception: throw; with no exception being handled");
            cxx_terminate();
        }
        f->rec = cur;
    } else if (!*is_cxx && has_try_here && translate(f->rec, f->ctx, translated)) {
        f->rec = translated;
        *is_cxx = 1;
    }
    return 1;
}

static uint64_t control_rva(const dispatcher_context *dc)
{
    return dc->ControlPc - (dc->ControlPcIsUnwind ? 1 : 0) - dc->ImageBase;
}

/* ================================== FH3 ======================================================= */
typedef struct {
    int to;
    int32_t action;
} unwind3;
typedef struct {
    uint32_t adjectives;
    int32_t type, disp, handler, frame;
} handler3;
typedef struct {
    int low, high, catch_high, ncatches;
    int32_t handlers;
} try3;
typedef struct {
    int32_t ip;
    int state;
} ipmap3;
typedef struct {
    uint32_t magic;
    int max_state;
    int32_t unwind;
    uint32_t ntry;
    int32_t tries;
    uint32_t nip;
    int32_t ipmap;
    int32_t unwind_help;
    int32_t es_types;
    uint32_t flags;
} funcinfo3;

typedef struct {
    const funcinfo3 *fi;
    uint64_t base, parent;
} fd3;

static int fh3_unwind(const void *p, int from, int to)
{
    const fd3 *d = p;
    int st = from;
    const unwind3 *map = cxx_ptr(d->base, d->fi->unwind);
    while (st > to) {
        if (st >= d->fi->max_state) {
            aw_log("C++ exception: bad unwind state %d (max %d)", st, d->fi->max_state);
            cxx_terminate();
        }
        const unwind3 *e = &map[st];
        st = e->to;
        if (e->action)
            aw_seh_call_nested(cxx_ptr(d->base, e->action), 0, d->parent, 0, 0);
    }
    return st;
}

static int fh3_ip_state(const funcinfo3 *fi, uint64_t base, uint64_t rva)
{
    const ipmap3 *m = cxx_ptr(base, fi->ipmap);
    int st = -1;
    for (uint32_t i = 0; i < fi->nip && m; i++) {
        if ((uint64_t)(uint32_t)m[i].ip > rva)
            break;
        st = m[i].state;
    }
    return st;
}

static int fh3(cxx_exception_record *rec, uint64_t est, void *ctx, dispatcher_context *dc)
{
    uint64_t base = dc->ImageBase;
    const funcinfo3 *fi = cxx_ptr(base, *(const int32_t *)dc->HandlerData);
    uint32_t magic = fi->magic & 0x1fffffff;
    if (magic < CXX_MAGIC_VC6 || magic > CXX_MAGIC_VC8)
        return CXX_DISP_CONTINUE_SEARCH;
    uint32_t flags = magic >= CXX_MAGIC_VC8 ? fi->flags : 0;
    const try3 *tries = cxx_ptr(base, fi->tries);
    int ipstate = fh3_ip_state(fi, base, control_rva(dc));

    /* a catch funclet: the function's frame, and the try block the funclet belongs to */
    uint64_t parent = est;
    const try3 *own = NULL;
    for (uint32_t i = fi->ntry; i-- > 0 && !own;) {
        const try3 *tb = &tries[i];
        if (ipstate <= tb->high || ipstate > tb->catch_high)
            continue;
        const handler3 *hs = cxx_ptr(base, tb->handlers);
        for (int k = 0; k < tb->ncatches; k++)
            if ((uint32_t)hs[k].handler == dc->FunctionEntry->BeginAddress) {
                parent = *(const uint64_t *)(est + (int64_t)hs[k].frame);
                own = tb;
                break;
            }
    }
    fd3 d = {fi, base, parent};
    frame_ref f = {rec, ctx, dc, est, parent, ipstate, -1, fh3_unwind, &d};
    cxx_state_get(est, &f.state, &f.skip);

    if (rec->ExceptionFlags & EXC_UNWIND_MASK) {
        if (!(rec->ExceptionFlags & EXC_TARGET_UNWIND)) {
            if (fi->max_state)
                fh3_unwind(&d, f.state, own ? own->high : -1);
            cxx_state_clear(est);
        }
        return CXX_DISP_CONTINUE_SEARCH;
    }
    if (!fi->ntry && !(flags & FI_EHNOEXCEPT_FLAG))
        return CXX_DISP_CONTINUE_SEARCH;
#define IN_SCOPE3(tb) ((int)((tb) - tries) > f.skip && (!own || ((tb)->low > own->high && (tb)->high <= own->catch_high)))
    int has_try = 0;
    for (uint32_t i = 0; i < fi->ntry; i++)
        if (IN_SCOPE3(&tries[i]) && f.state >= tries[i].low && f.state <= tries[i].high)
            has_try = 1;
    cxx_exception_record translated;
    int is_cxx;
    resolve_exception(&f, has_try, &translated, &is_cxx);
    cxx_thrown t = {0};
    if (is_cxx)
        cxx_thrown_of(f.rec, &t);
    /* in a catch funclet, only the try blocks nested in its catch (IN_SCOPE3): the others belong
     * to the function's frame, which comes next in the walk */
    for (uint32_t i = 0; i < fi->ntry; i++) {
        const try3 *tb = &tries[i];
        if (!IN_SCOPE3(tb) || f.state < tb->low || f.state > tb->high)
            continue;
        const handler3 *hs = cxx_ptr(base, tb->handlers);
        for (int k = 0; k < tb->ncatches; k++) {
            const handler3 *h = &hs[k];
            const cxx_type_descriptor *ht = cxx_ptr(base, h->type);
            int any = 0;
            const cxx_catchable_type *ct = NULL;
            if (is_cxx)
                ct = cxx_match(h->adjectives, ht, &t, &any);
            else
                any = (!ht || !ht->name[0]) && !(flags & FI_EHS_FLAG);
            if (!ct && !any)
                continue;
            clause cl = {tb->low, (int)i, h->adjectives, ht, h->disp, base + (uint32_t)h->handler, {0, 0}, 0};
            catch_it(&f, &cl, ct, &t);
        }
    }
    if (is_cxx && !own && (flags & FI_EHNOEXCEPT_FLAG)) {
        aw_log("C++ exception leaves a noexcept function");
        cxx_terminate();
    }
    return CXX_DISP_CONTINUE_SEARCH;
}

API(msvcrt, int, __CxxFrameHandler3, (cxx_exception_record * rec, uint64_t frame, void *ctx, dispatcher_context *dc))
{
    return fh3(rec, frame, ctx, dc);
}
ALIAS(msvcrt, __CxxFrameHandler, __aw_msvcrt___CxxFrameHandler3)
ALIAS(msvcrt, __CxxFrameHandler2, __aw_msvcrt___CxxFrameHandler3)

/* ================================== FH4 ======================================================= */
/* Compressed integers: the low bits of the first byte give the length (x0: 1 byte, x01: 2, x011: 3,
 * x0111: 4, 1111: 5 with the value in the 4 bytes that follow). RVAs are plain 32-bit fields. */
static uint32_t dec_u(const uint8_t **pp)
{
    const uint8_t *p = *pp;
    uint32_t v;
    if (!(p[0] & 1)) {
        v = p[0] >> 1;
        p += 1;
    } else if ((p[0] & 3) == 1) {
        v = (p[0] >> 2) | ((uint32_t)p[1] << 6);
        p += 2;
    } else if ((p[0] & 7) == 3) {
        v = (p[0] >> 3) | ((uint32_t)p[1] << 5) | ((uint32_t)p[2] << 13);
        p += 3;
    } else if ((p[0] & 15) == 7) {
        v = (p[0] >> 4) | ((uint32_t)p[1] << 4) | ((uint32_t)p[2] << 12) | ((uint32_t)p[3] << 20);
        p += 4;
    } else {
        memcpy(&v, p + 1, 4);
        p += 5;
    }
    *pp = p;
    return v;
}

static int32_t dec_rva(const uint8_t **pp)
{
    int32_t v;
    memcpy(&v, *pp, 4);
    *pp += 4;
    return v;
}

#define FH4_IS_CATCH 0x01
#define FH4_IS_SEPARATED 0x02
#define FH4_BBT 0x04
#define FH4_UNWIND_MAP 0x08
#define FH4_TRY_MAP 0x10
#define FH4_EHS 0x20
#define FH4_NOEXCEPT 0x40

typedef struct {
    uint8_t header;
    int32_t unwind_map, try_map, ip_map;
    uint32_t frame;
    uint64_t base, parent;
    uint32_t func_start; /* RVA the IP map's offsets count from */
} fd4;

/* the unwind map: count, then entries { next_offset << 2 | type, [action RVA, [object offset]] };
 * an entry's previous state is next_offset bytes before its start */
typedef struct {
    const uint8_t *prev;
    uint32_t type;
    int32_t action;
    uint32_t object;
} unwind4;

static void read_unwind4(const uint8_t **pp, unwind4 *u)
{
    const uint8_t *start = *pp;
    uint32_t v = dec_u(pp);
    u->type = v & 3;
    u->prev = start - (v >> 2);
    u->action = 0;
    u->object = 0;
    if (u->type == 1 || u->type == 2) { /* destructor of the object at frame+offset (2: through a pointer) */
        u->action = dec_rva(pp);
        u->object = dec_u(pp);
    } else if (u->type == 3) { /* a funclet */
        u->action = dec_rva(pp);
    }
}

static int fh4_unwind(const void *p, int from, int to)
{
    const fd4 *d = p;
    if (from <= to || !d->unwind_map)
        return from;
    const uint8_t *m = cxx_ptr(d->base, d->unwind_map);
    uint32_t n = dec_u(&m);
    if ((uint32_t)from >= n) {
        aw_log("C++ exception: bad unwind state %d (max %u)", from, n);
        cxx_terminate();
    }
    /* entries are found by reading forwards; the chain is followed backwards. State -1 sits just
     * before the first entry, a target state >= 0 at its entry. */
    const uint8_t *last = m - 1, *cur = m;
    unwind4 u;
    for (int i = 0; i < from; i++) {
        if (i == to)
            last = cur;
        read_unwind4(&cur, &u);
    }
    while (cur > last) {
        const uint8_t *q = cur;
        read_unwind4(&q, &u);
        cur = u.prev;
        if (u.action) {
            void *fn = cxx_ptr(d->base, u.action);
            uint64_t obj = d->parent + u.object;
            if (u.type == 2)
                obj = *(const uint64_t *)obj;
            aw_seh_call_nested(fn, obj, d->parent, 0, 0);
        }
    }
    return to;
}

static int fh4_ip_state(const fd4 *d, uint64_t rva)
{
    if (!d->ip_map)
        return -1;
    const uint8_t *p = cxx_ptr(d->base, d->ip_map);
    uint32_t n = dec_u(&p);
    uint64_t rel = rva - d->func_start;
    uint32_t off = 0;
    int st = -1;
    for (uint32_t i = 0; i < n; i++) {
        off += dec_u(&p);
        if (rel < off)
            break;
        st = (int)dec_u(&p) - 1;
    }
    return st;
}

typedef struct {
    uint32_t low, high, catch_high;
    uint32_t ncatches;
    const uint8_t *handlers;
} try4;

static void read_try4(const uint8_t **pp, uint64_t base, try4 *t)
{
    t->low = dec_u(pp);
    t->high = dec_u(pp);
    t->catch_high = dec_u(pp);
    int32_t h = dec_rva(pp);
    t->ncatches = 0;
    t->handlers = NULL;
    if (h) {
        const uint8_t *q = cxx_ptr(base, h);
        t->ncatches = dec_u(&q);
        t->handlers = q;
    }
}

#define CB_FLAGS 0x01
#define CB_TYPE 0x02
#define CB_OFFSET 0x04
#define CB_SEPARATED 0x08
#define CB_RET_MASK 0x30
#define CB_RET 0x10
#define CB_TWO_RETS 0x20

typedef struct {
    uint32_t adjectives;
    int32_t type;
    int32_t disp;
    int32_t handler;
    uint32_t ret[2];
    int nret;
} handler4;

static int read_handler4(const uint8_t **pp, handler4 *h, uint32_t func_start)
{
    uint8_t hdr = *(*pp)++;
    memset(h, 0, sizeof *h);
    if (hdr & ~(CB_FLAGS | CB_TYPE | CB_OFFSET | CB_SEPARATED | CB_RET_MASK))
        return 0;
    uint32_t rt = hdr & CB_RET_MASK;
    if (rt == CB_RET_MASK)
        return 0;
    if (hdr & CB_FLAGS)
        h->adjectives = dec_u(pp);
    if (hdr & CB_TYPE)
        h->type = dec_rva(pp);
    if (hdr & CB_OFFSET)
        h->disp = (int32_t)dec_u(pp);
    h->handler = dec_rva(pp);
    h->nret = rt == CB_RET ? 1 : rt == CB_TWO_RETS ? 2 : 0;
    for (int i = 0; i < h->nret; i++)
        h->ret[i] = (hdr & CB_SEPARATED) ? (uint32_t)dec_rva(pp) : dec_u(pp) + func_start;
    return 1;
}

static int fh4(cxx_exception_record *rec, uint64_t est, void *ctx, dispatcher_context *dc)
{
    uint64_t base = dc->ImageBase;
    const uint8_t *p = cxx_ptr(base, *(const int32_t *)dc->HandlerData);
    fd4 d;
    memset(&d, 0, sizeof d);
    d.base = base;
    d.header = *p++;
    if (d.header & FH4_BBT)
        dec_u(&p);
    if (d.header & FH4_UNWIND_MAP)
        d.unwind_map = dec_rva(&p);
    if (d.header & FH4_TRY_MAP)
        d.try_map = dec_rva(&p);
    d.ip_map = dec_rva(&p);
    if (d.header & FH4_IS_CATCH)
        d.frame = dec_u(&p);
    d.func_start = dc->FunctionEntry->BeginAddress;
    if ((d.header & FH4_IS_SEPARATED) && d.ip_map) {
        /* separated code: (segment start RVA, IP map RVA) pairs */
        const uint8_t *s = cxx_ptr(base, d.ip_map);
        uint32_t n = dec_u(&s);
        int32_t map = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t start = (uint32_t)dec_rva(&s);
            int32_t m = dec_rva(&s);
            if (start == dc->FunctionEntry->BeginAddress)
                map = m;
        }
        d.ip_map = map;
    }
    d.parent = (d.header & FH4_IS_CATCH) ? *(const uint64_t *)(est + d.frame) : est;
    int ipstate = fh4_ip_state(&d, control_rva(dc));
    frame_ref f = {rec, ctx, dc, est, d.parent, ipstate, -1, fh4_unwind, &d};
    cxx_state_get(est, &f.state, &f.skip);

    /* the try blocks */
    try4 tries[64];
    uint32_t ntry = 0;
    if (d.try_map) {
        const uint8_t *q = cxx_ptr(base, d.try_map);
        uint32_t n = dec_u(&q);
        for (uint32_t i = 0; i < n; i++) {
            try4 t;
            read_try4(&q, base, &t);
            if (ntry < 64)
                tries[ntry++] = t;
        }
    }

    /* a catch funclet: the try block whose catch holds its state */
    const try4 *own = NULL;
    if (d.header & FH4_IS_CATCH)
        for (uint32_t i = 0; i < ntry && !own; i++)
            if ((int)tries[i].high < f.state && f.state <= (int)tries[i].catch_high)
                own = &tries[i];
#define IN_SCOPE4(tb) ((int)((tb) - tries) > f.skip && (!own || ((tb)->low > own->high && (tb)->high <= own->catch_high)))
    if (rec->ExceptionFlags & EXC_UNWIND_MASK) {
        if (!(rec->ExceptionFlags & EXC_TARGET_UNWIND)) {
            int to = -1;
            if (d.header & FH4_IS_CATCH) /* stop at the try block: the rest is the function's */
                to = own ? (int)own->high : f.state;
            fh4_unwind(&d, f.state, to);
            cxx_state_clear(est);
        }
        return CXX_DISP_CONTINUE_SEARCH;
    }
    if (!ntry && !(d.header & FH4_NOEXCEPT))
        return CXX_DISP_CONTINUE_SEARCH;

    int has_try = 0;
    for (uint32_t i = 0; i < ntry; i++)
        if (IN_SCOPE4(&tries[i]) && f.state >= (int)tries[i].low && f.state <= (int)tries[i].high)
            has_try = 1;
    cxx_exception_record translated;
    int is_cxx;
    resolve_exception(&f, has_try, &translated, &is_cxx);
    cxx_thrown t = {0};
    if (is_cxx)
        cxx_thrown_of(f.rec, &t);
    for (uint32_t i = 0; i < ntry; i++) {
        const try4 *tb = &tries[i];
        if (!IN_SCOPE4(tb) || f.state < (int)tb->low || f.state > (int)tb->high)
            continue;
        const uint8_t *q = tb->handlers;
        for (uint32_t k = 0; k < tb->ncatches; k++) {
            handler4 h;
            if (!read_handler4(&q, &h, d.func_start)) {
                aw_log("C++ exception: unknown FH4 catch clause encoding");
                break;
            }
            const cxx_type_descriptor *ht = cxx_ptr(base, h.type);
            int any = 0;
            const cxx_catchable_type *ct = NULL;
            if (is_cxx)
                ct = cxx_match(h.adjectives, ht, &t, &any);
            else
                any = (!ht || !ht->name[0]) && !(d.header & FH4_EHS);
            if (!ct && !any)
                continue;
            clause cl = {(int)tb->low, (int)i, h.adjectives, ht, h.disp, base + (uint32_t)h.handler,
                         {base + h.ret[0], base + h.ret[1]}, h.nret};
            catch_it(&f, &cl, ct, &t);
        }
    }
    if (is_cxx && !own && (d.header & FH4_NOEXCEPT)) {
        aw_log("C++ exception leaves a noexcept function");
        cxx_terminate();
    }
    return CXX_DISP_CONTINUE_SEARCH;
}

API(msvcrt, int, __CxxFrameHandler4, (cxx_exception_record * rec, uint64_t frame, void *ctx, dispatcher_context *dc))
{
    return fh4(rec, frame, ctx, dc);
}
