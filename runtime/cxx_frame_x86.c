/* anywin runtime - MSVC C++ frame handler for x86 programs (__CxxFrameHandler, 2, 3).
 *
 * An MSVC x86 function with C++ exception handling links a registration into the fs:[0] chain:
 *   [ebp-0x10] esp after the prolog   [ebp-0x0c] next registration
 *   [ebp-0x08] handler thunk          [ebp-0x04] state (index into the unwind map, -1 = none)
 * The thunk is `mov eax, FuncInfo; jmp __CxxFrameHandler3`, so the handler finds the function's
 * tables in eax. FuncInfo { magic, maxState, pUnwindMap, nTryBlocks, pTryBlockMap, nIPMapEntries,
 * pIPtoStateMap, pESTypeList, EHFlags } holds absolute pointers on x86:
 *   UnwindMapEntry   { toState, action }              action: a funclet run on the frame's ebp
 *   TryBlockMapEntry { tryLow, tryHigh, catchHigh, nCatches, pHandlerArray }
 *   HandlerType      { adjectives, pType, dispCatchObj (ebp relative), addressOfHandler }
 *
 * First pass: the try blocks whose [tryLow, tryHigh] contain the frame's state, innermost first,
 * and their catch clauses in order. The clause that matches gets a copy of the thrown object, the
 * frames above are unwound (RtlUnwind), this frame is unwound to tryLow, and the catch block is
 * called on the frame's ebp, like the runtime of Visual C++ does; it returns the continuation
 * address, where the function resumes with its own esp. While the catch block runs, a registration
 * of the runtime sits above the function's: an exception leaving the block unwinds it, which ends
 * the catch (the object is destroyed unless that same object is being rethrown). Unwind pass: the
 * frame's destructors (unwind map from its state down to -1). */
#include "cxx_eh.h"

typedef struct {
    int to;
    void *action;
} unwind_entry;

typedef struct {
    uint32_t adjectives;
    const cxx_type_descriptor *type;
    int disp;
    void *handler;
} handler_type;

typedef struct {
    int low, high, catch_high, ncatches;
    const handler_type *handlers;
} try_block;

typedef struct {
    uint32_t magic;
    int max_state;
    const unwind_entry *unwind;
    uint32_t ntry;
    const try_block *tries;
    uint32_t nipmap;
    const void *ipmap;
    const void *es_types;
    uint32_t flags;
} func_info;

typedef struct ehreg {
    struct ehreg *prev;
    void *handler;
    int state;
} ehreg;

#define REG_EBP(r) ((char *)(r) + 12)
#define REG_ESP(r) (((uintptr_t *)(r))[-1])

extern int AWCDECL aw_x86_call_frame(void *fn, void *ebp);
extern void WINAPI __aw_ntdll_RtlUnwind(void *target_frame, void *target_ip, void *rec, void *retval);
void AWCDECL aw_cxx_x86_continue(void *ip, void *ebp, uintptr_t esp) __attribute__((noreturn));

__asm__(".text\n"
        ".globl aw_cxx_x86_continue\n"
        ".type aw_cxx_x86_continue,@function\n"
        "aw_cxx_x86_continue:\n"
        "\tmov 4(%esp), %eax\n"
        "\tmov 8(%esp), %ebp\n"
        "\tmov 12(%esp), %esp\n"
        "\tjmp *%eax\n"
        ".size aw_cxx_x86_continue, .-aw_cxx_x86_continue\n");

static inline ehreg *fs0_get(void)
{
    ehreg *r;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(r));
    return r;
}
static inline void fs0_set(void *r) { __asm__ volatile("movl %0, %%fs:0" : : "r"(r) : "memory"); }

static int magic_ok(const func_info *fi)
{
    uint32_t m = fi->magic & 0x1fffffff;
    return m >= CXX_MAGIC_VC6 && m <= CXX_MAGIC_VC8;
}
static uint32_t eh_flags(const func_info *fi) { return (fi->magic & 0x1fffffff) >= CXX_MAGIC_VC8 ? fi->flags : 0; }

/* runs the unwind map from the frame's state down to (not including) target */
static void local_unwind(ehreg *r, const func_info *fi, int target)
{
    int st = r->state;
    while (st > target) {
        if (st >= fi->max_state) {
            aw_log("C++ exception: bad unwind state %d (max %d)", st, fi->max_state);
            cxx_terminate();
        }
        const unwind_entry *e = &fi->unwind[st];
        r->state = e->to; /* a destructor that throws must not run again */
        if (e->action)
            aw_x86_call_frame(e->action, REG_EBP(r));
        st = e->to;
    }
}

/* The runtime's registration while a catch block runs (MSVC's catch guard). For an exception
 * raised inside the block it handles the function's frame first, looking only at the try blocks
 * nested in this catch: a clause there unwinds up to the guard and continues inside the block
 * (the catch goes on). An unwind that crosses the guard ends the catch. */
typedef struct {
    ehreg reg;
    cxx_catch *c;
    ehreg *frame;
    const func_info *fi;
    const try_block *tb; /* the try block whose catch runs */
} catch_reg;

static int frame_handler(cxx_exception_record *rec, ehreg *r, void *ctx, const func_info *fi,
                         const try_block *within, ehreg *marker);

static int AWCDECL catch_block_handler(cxx_exception_record *rec, catch_reg *cr, void *ctx, void *dc)
{
    (void)dc;
    if (rec->ExceptionFlags & EXC_UNWIND_MASK) {
        cxx_catch_end(cr->c, 0, rec);
        return CXX_DISP_CONTINUE_SEARCH;
    }
    return frame_handler(rec, cr->frame, ctx, cr->fi, cr->tb, &cr->reg);
}

static void __attribute__((noreturn)) catch_it(cxx_exception_record *rec, ehreg *r, void *ctx, const func_info *fi,
                                               const try_block *tb, const handler_type *h,
                                               const cxx_catchable_type *ct, const cxx_thrown *t, ehreg *marker)
{
    if (ct && h->disp)
        cxx_build_catch_object(REG_EBP(r) + h->disp, h->adjectives, h->type, ct, t);
    /* the frames above this one (their destructors, __finally blocks) or above the catch guard of
     * the block this try sits in, then this frame's objects inside the try block */
    __aw_ntdll_RtlUnwind(marker ? marker : r, NULL, rec, NULL);
    rec->ExceptionFlags &= ~EXC_UNWIND_MASK;
    local_unwind(r, fi, tb->low);
    r->state = tb->high + 1;

    cxx_catch c;
    cxx_catch_begin(&c, rec, ctx);
    catch_reg cr;
    cr.reg.prev = fs0_get();
    cr.reg.handler = (void *)catch_block_handler;
    cr.reg.state = 0;
    cr.c = &c;
    cr.frame = r;
    cr.fi = fi;
    cr.tb = tb;
    fs0_set(&cr);
    /* the block stores its own esp in the frame's slot (for continuations inside it) */
    uintptr_t saved_esp = REG_ESP(r);
    void *cont = (void *)(uintptr_t)aw_x86_call_frame(h->handler, REG_EBP(r));
    REG_ESP(r) = saved_esp;
    fs0_set(cr.reg.prev);
    cxx_catch_end(&c, 1, NULL);
    TRACE("C++ catch block %p of frame %p done, continuing at %p", h->handler, (void *)r, cont);
    aw_cxx_x86_continue(cont, REG_EBP(r), saved_esp);
}

/* An SEH exception reaching a frame with try blocks: the thread's translator (_set_se_translator)
 * turns it into a C++ exception, which this frame then handles as if it had been thrown here. The
 * translator throws from inside the handler; a registration of the runtime catches that throw. */
typedef struct {
    ehreg reg;
    cxx_exception_record rec; /* the translated C++ exception */
    int got;
    void *jb[5];
} translate_reg;

static int AWCDECL translate_handler(cxx_exception_record *rec, translate_reg *tr, void *ctx, void *dc)
{
    (void)ctx, (void)dc;
    if ((rec->ExceptionFlags & EXC_UNWIND_MASK) || !cxx_is_cxx_exception(rec))
        return CXX_DISP_CONTINUE_SEARCH;
    if (!rec->ExceptionInformation[2] && cxx_rethrow_record())
        rec = cxx_rethrow_record();
    int own = rec->ExceptionInformation[2] != 0;
    tr->rec = *rec;
    tr->got = 1;
    if (own) /* the translator's frame, where the object lives, is unwound next */
        cxx_relocate_thrown(&tr->rec);
    __aw_ntdll_RtlUnwind(&tr->reg, NULL, rec, NULL); /* the translator's frames */
    __builtin_longjmp(tr->jb, 1);
}

static int translate(cxx_exception_record *rec, void *ctx, cxx_exception_record *out)
{
    void(AWCDECL * fn)(unsigned, void *) = cxx_se_translator();
    if (!fn)
        return 0;
    struct {
        cxx_exception_record *rec;
        void *ctx;
    } ep = {rec, ctx};
    volatile translate_reg tr;
    tr.got = 0;
    tr.reg.prev = fs0_get();
    tr.reg.handler = (void *)translate_handler;
    if (__builtin_setjmp((void **)tr.jb) == 0) {
        fs0_set((void *)&tr.reg);
        fn((unsigned)rec->ExceptionCode, &ep);
    }
    fs0_set(tr.reg.prev);
    if (!tr.got)
        return 0; /* the translator returned: the exception stays what it is */
    *out = *(cxx_exception_record *)&tr.rec;
    return 1;
}

/* within: the try block whose catch block is running (the guard's search: only the try blocks
 * nested in that catch); marker: the guard */
static int frame_handler(cxx_exception_record *rec, ehreg *r, void *ctx, const func_info *fi,
                         const try_block *within, ehreg *marker)
{
    if (!magic_ok(fi))
        return CXX_DISP_CONTINUE_SEARCH;
    if (rec->ExceptionFlags & EXC_UNWIND_MASK) {
        if (fi->max_state)
            local_unwind(r, fi, -1);
        return CXX_DISP_CONTINUE_SEARCH;
    }
    uint32_t flags = eh_flags(fi);
#define IN_SCOPE(tb) (!within || ((tb)->low > within->high && (tb)->high <= within->catch_high))
    if (!fi->ntry && !(flags & FI_EHNOEXCEPT_FLAG))
        return CXX_DISP_CONTINUE_SEARCH;

    int is_cxx = cxx_is_cxx_exception(rec);
    cxx_exception_record translated;
    if (is_cxx && !rec->ExceptionInformation[2]) { /* throw; */
        cxx_exception_record *cur = cxx_rethrow_record();
        if (!cur) {
            aw_log("C++ exception: throw; with no exception being handled");
            cxx_terminate();
        }
        rec = cur;
    } else if (!is_cxx && fi->ntry) {
        int st = r->state;
        for (uint32_t i = 0; i < fi->ntry; i++)
            if (IN_SCOPE(&fi->tries[i]) && st >= fi->tries[i].low && st <= fi->tries[i].high) {
                if (translate(rec, ctx, &translated)) {
                    rec = &translated;
                    is_cxx = 1;
                }
                break;
            }
    }
    cxx_thrown t = {0};
    if (is_cxx)
        cxx_thrown_of(rec, &t);
    /* catch(...) takes structured exceptions too, unless the function was built with /EHs */
    int any_takes_seh = !(flags & FI_EHS_FLAG);

    int st = r->state;
    for (uint32_t i = 0; i < fi->ntry; i++) {
        const try_block *tb = &fi->tries[i];
        if (!IN_SCOPE(tb) || st < tb->low || st > tb->high)
            continue;
        for (int k = 0; k < tb->ncatches; k++) {
            const handler_type *h = &tb->handlers[k];
            int any = 0;
            const cxx_catchable_type *ct = NULL;
            if (is_cxx)
                ct = cxx_match(h->adjectives, h->type, &t, &any);
            else
                any = (!h->type || !h->type->name[0]) && any_takes_seh;
            if (ct || any)
                catch_it(rec, r, ctx, fi, tb, h, ct, &t, marker);
        }
    }
    if (is_cxx && !within && (flags & FI_EHNOEXCEPT_FLAG)) {
        aw_log("C++ exception leaves a noexcept function");
        cxx_terminate();
    }
    return CXX_DISP_CONTINUE_SEARCH;
}

int AWCDECL aw_cxx_frame_handler_x86(cxx_exception_record *rec, ehreg *r, void *ctx, void *dc,
                                     const func_info *fi) __attribute__((used));
int AWCDECL aw_cxx_frame_handler_x86(cxx_exception_record *rec, ehreg *r, void *ctx, void *dc, const func_info *fi)
{
    (void)dc;
    return frame_handler(rec, r, ctx, fi, NULL, NULL);
}

/* __CxxFrameHandler(rec, frame, ctx, dc) with eax = FuncInfo: forwards eax as a fifth argument */
#define FRAME_HANDLER_ENTRY(sym)                                                                         \
    ".globl " sym "\n.type " sym ",@function\n" sym ":\n"                                              \
    "\tpush %eax\n"                                                                                    \
    "\tpush 20(%esp)\n\tpush 20(%esp)\n\tpush 20(%esp)\n\tpush 20(%esp)\n"                             \
    "\tcall aw_cxx_frame_handler_x86\n"                                                                \
    "\tadd $20, %esp\n"                                                                                \
    "\tret\n"
__asm__(".text\n" FRAME_HANDLER_ENTRY("__aw_msvcrt___CxxFrameHandler3"));
void AWCDECL __aw_msvcrt___CxxFrameHandler3(void);
AW_EXPORT_ENTRY(msvcrt, "__CxxFrameHandler3", __aw_msvcrt___CxxFrameHandler3)
__asm__(".globl __aw_msvcrt___CxxFrameHandler\n.set __aw_msvcrt___CxxFrameHandler, __aw_msvcrt___CxxFrameHandler3\n"
        ".globl __aw_msvcrt___CxxFrameHandler2\n.set __aw_msvcrt___CxxFrameHandler2, __aw_msvcrt___CxxFrameHandler3\n");
void AWCDECL __aw_msvcrt___CxxFrameHandler(void);
void AWCDECL __aw_msvcrt___CxxFrameHandler2(void);
AW_EXPORT_ENTRY(msvcrt, "__CxxFrameHandler", __aw_msvcrt___CxxFrameHandler)
AW_EXPORT_ENTRY(msvcrt, "__CxxFrameHandler2", __aw_msvcrt___CxxFrameHandler2)

/* __CxxLongjmpUnwind(jmp_buf): the unwind function _setjmp3 records for a C++ frame; longjmp calls
 * it (stdcall) to run the destructors of the target frame down to the saved state */
typedef struct {
    uintptr_t ebp, ebx, edi, esi, esp, eip, registration, trylevel, cookie, unwind_func, unwind_data[6];
} jump_buffer;

APICC(msvcrt, WINAPI, void, __CxxLongjmpUnwind, (jump_buffer * jb))
{
    ehreg *r = (ehreg *)jb->registration;
    const func_info *fi = (const func_info *)jb->unwind_data[0];
    if (r && fi && magic_ok(fi))
        local_unwind(r, fi, (int)jb->trylevel);
}

/* _EH_prolog: the shared prolog of MSVC functions with C++ EH built for size. On entry eax holds
 * the handler thunk and [esp] the return address into the function:
 *   push -1; push eax; push fs:[0]; mov fs:[0], esp; push ebp(old) ... ebp = frame */
void AWCDECL __aw_msvcrt__EH_prolog(void);
AW_EXPORT_ENTRY(msvcrt, "_EH_prolog", __aw_msvcrt__EH_prolog)
__asm__(".text\n"
        ".globl __aw_msvcrt__EH_prolog\n"
        ".type __aw_msvcrt__EH_prolog,@function\n"
        "__aw_msvcrt__EH_prolog:\n"
        "\tpush $-1\n"               /* state */
        "\tpush %eax\n"              /* handler */
        "\tpush %fs:0\n"             /* next */
        "\tmov %esp, %fs:0\n"
        "\tmov 12(%esp), %eax\n"     /* the return address */
        "\tmov %ebp, 12(%esp)\n"     /* the caller's ebp, where the return address was */
        "\tlea 12(%esp), %ebp\n"     /* the frame: ebp-0x0c is the registration */
        "\tpush %eax\n"
        "\tret\n"
        ".size __aw_msvcrt__EH_prolog, .-__aw_msvcrt__EH_prolog\n");
