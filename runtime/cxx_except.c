/* anywin runtime - MSVC C++ exceptions: the parts both architectures share (see cxx_eh.h).
 *
 *   _CxxThrowException        raises 0xE06D7363 with the MSVC parameters of the target
 *   matching / catch objects   which catch clause takes a thrown type, and the copy it gets
 *   catch block bookkeeping    the running catch blocks of a thread, `throw;`, the lifetime of the
 *                              thrown object, std::uncaught_exceptions
 *   terminate / set_terminate, _set_se_translator, __current_exception(_context), and the
 *   __Cxx* helpers vcruntime exports for code that handles C++ exceptions by hand.
 * The frame handlers themselves are architecture specific: cxx_frame_x64.c (FH3 / FH4 tables and
 * catch funclets) and cxx_frame_x86.c (fs:[0] registrations, catch blocks on the function's ebp). */
#include "cxx_eh.h"
#include "modules.h"
#include <unistd.h>

extern void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);
extern void AWCDECL __aw_msvcrt_abort(void);

/* ---- per-thread state ---------------------------------------------------------------------- */
static __thread cxx_catch *catch_top;
static __thread void *cur_exception;   /* EXCEPTION_RECORD * of the innermost running catch block */
static __thread void *cur_context;
static __thread int uncaught;          /* thrown and not yet caught */

static void current_sync(void)
{
    cur_exception = catch_top ? &catch_top->rec : NULL;
    cur_context = catch_top ? catch_top->context : NULL;
}

API(msvcrt, void **, __current_exception, (void)) { return &cur_exception; }
API(msvcrt, void **, __current_exception_context, (void)) { return &cur_context; }

API(msvcrt, int, __uncaught_exception, (void)) { return uncaught > 0; }
API(msvcrt, int, __uncaught_exceptions, (void)) { return uncaught; }
/* msvcrt.dll's old name: a pointer to the per-thread counter */
API(msvcrt, int *, __processing_throw, (void)) { return &uncaught; }

void cxx_throw_counted(void) { uncaught++; }

/* a structured exception handler (__except) takes a C++ exception: it is caught too */
void cxx_seh_caught(const void *rec)
{
    if (uncaught > 0 && cxx_is_cxx_exception(rec))
        uncaught--;
}

/* ---- records ------------------------------------------------------------------------------- */
int cxx_is_cxx_exception(const cxx_exception_record *rec)
{
    if (rec->ExceptionCode != CXX_EXCEPTION || rec->NumberParameters < (DWORD)CXX_NPARAMS)
        return 0;
    ULONG_PTR m = rec->ExceptionInformation[0];
    return m == CXX_MAGIC_VC6 || m == CXX_MAGIC_VC7 || m == CXX_MAGIC_VC8 || m == CXX_PURE_MAGIC;
}

void cxx_thrown_of(const cxx_exception_record *rec, cxx_thrown *t)
{
    t->object = (void *)rec->ExceptionInformation[1];
    t->ti = (const cxx_throw_info *)rec->ExceptionInformation[2];
#if AW_X86
    t->base = 0;
#else
    t->base = rec->NumberParameters >= 4 ? (uintptr_t)rec->ExceptionInformation[3] : 0;
#endif
}

cxx_exception_record *cxx_rethrow_record(void)
{
    return catch_top ? &catch_top->rec : NULL;
}

void cxx_catch_begin(cxx_catch *e, const cxx_exception_record *rec, void *context)
{
    memset(e, 0, sizeof *e);
    e->rec = *rec;
    e->rec.ExceptionFlags &= ~(EXC_UNWIND_MASK | EXC_TARGET_UNWIND);
    e->rec.ExceptionRecord = NULL;
    e->context = context;
    if (cxx_is_cxx_exception(&e->rec))
        cxx_thrown_of(&e->rec, &e->thrown);
    e->prev = catch_top;
    catch_top = e;
    if (uncaught > 0)
        uncaught--;
    current_sync();
}

/* another running catch block (below e) holds the same object: it is not ours to destroy */
static int object_shared(const cxx_catch *below, const void *obj)
{
    for (const cxx_catch *c = below; c; c = c->prev)
        if (c->thrown.object == obj)
            return 1;
    return 0;
}

void cxx_catch_end(cxx_catch *e, int normal, const cxx_exception_record *leaving)
{
    /* entries above e were abandoned without their end (a longjmp out of a catch block) */
    cxx_catch *c = catch_top;
    while (c && c != e)
        c = c->prev;
    if (!c) /* not linked any more: ended already */
        return;
    catch_top = e->prev;
    current_sync();
    if (!e->thrown.object)
        return;
    if (!normal && leaving && cxx_is_cxx_exception(leaving)) {
        cxx_thrown t;
        cxx_thrown_of(leaving, &t);
        if (t.object == e->thrown.object)
            return; /* rethrown: the exception goes on */
    }
    if (e->rethrown || object_shared(e->prev, e->thrown.object))
        return;
    cxx_destroy_object(&e->thrown);
}

/* ---- calling the thrown object's special members --------------------------------------------- */
#if AW_X86
typedef void(AW_THISCALL *dtor_fn)(void *);
typedef void(AW_THISCALL *copy_fn)(void *, const void *);
typedef void(AW_THISCALL *copy_vb_fn)(void *, const void *, int);
#else
typedef void(WINAPI *dtor_fn)(void *);
typedef void(WINAPI *copy_fn)(void *, const void *);
typedef void(WINAPI *copy_vb_fn)(void *, const void *, int);
#endif

/* thrown objects moved to the heap (cxx_relocate_thrown): freed once destroyed */
#define NHEAP 16
static __thread void *heap_objs[NHEAP];
static __thread int nheap;

void cxx_destroy_object(const cxx_thrown *t)
{
    if (!t->object || !t->ti)
        return;
    dtor_fn d = (dtor_fn)cxx_ptr(t->base, t->ti->unwind);
    if (d)
        d(t->object);
    for (int i = 0; i < nheap; i++)
        if (heap_objs[i] == t->object) {
            free(t->object);
            heap_objs[i] = heap_objs[--nheap];
            break;
        }
}

void *cxx_copy_object(const cxx_thrown *t)
{
    if (!t->object || !t->ti)
        return NULL;
    const cxx_catchable_type_array *cta = cxx_ptr(t->base, t->ti->catchable);
    const cxx_catchable_type *ct = cta && cta->count > 0 ? cxx_ptr(t->base, cta->types[0]) : NULL;
    if (!ct) /* the first catchable type is the thrown type itself */
        return NULL;
    void *p = malloc(ct->size > 0 ? (size_t)ct->size : 1);
    if (!p)
        return NULL;
    void *cp = cxx_ptr(t->base, ct->copy);
    if ((ct->properties & CT_IsSimpleType) || !cp)
        memcpy(p, t->object, (size_t)ct->size);
    else if (ct->properties & CT_HasVirtualBase)
        ((copy_vb_fn)cp)(p, t->object, 1);
    else
        ((copy_fn)cp)(p, t->object);
    return p;
}

int cxx_own_heap_object(void *p)
{
    if (nheap == NHEAP)
        return 0;
    heap_objs[nheap++] = p;
    return 1;
}

void cxx_relocate_thrown(cxx_exception_record *rec)
{
    cxx_thrown t;
    cxx_thrown_of(rec, &t);
    if (nheap == NHEAP)
        return;
    void *p = cxx_copy_object(&t);
    if (!p)
        return;
    cxx_destroy_object(&t); /* the original (freed too if it was a relocated one) */
    cxx_own_heap_object(p);
    rec->ExceptionInformation[1] = (ULONG_PTR)p;
}

/* this + PMD: through the vbtable when pdisp >= 0 */
static void *adjust(void *p, const cxx_pmd *pmd)
{
    char *r = (char *)p + pmd->mdisp;
    if (pmd->pdisp >= 0) {
        const char *vbt = *(const char **)((char *)p + pmd->pdisp);
        r += *(const int *)(vbt + pmd->vdisp) + pmd->pdisp;
    }
    return r;
}

static int td_equal(const cxx_type_descriptor *a, const cxx_type_descriptor *b)
{
    return a == b || (a && b && !strcmp(a->name, b->name));
}

const cxx_catchable_type *cxx_match(uint32_t adjectives, const cxx_type_descriptor *htype, const cxx_thrown *t,
                                    int *any)
{
    *any = 0;
    if (!htype || !htype->name[0]) {
        *any = 1;
        return NULL;
    }
    if (!t->ti)
        return NULL;
    const cxx_catchable_type_array *cta = cxx_ptr(t->base, t->ti->catchable);
    if (!cta)
        return NULL;
    for (int32_t i = 0; i < cta->count; i++) {
        const cxx_catchable_type *ct = cxx_ptr(t->base, cta->types[i]);
        if (!ct || !td_equal(cxx_ptr(t->base, ct->type), htype))
            continue;
        if ((ct->properties & CT_ByReferenceOnly) && !(adjectives & HT_IsReference))
            continue;
        /* a pointer to const (volatile, unaligned) is not caught by a pointer to non-const */
        if ((t->ti->attributes & TI_IsConst) && !(adjectives & HT_IsConst))
            continue;
        if ((t->ti->attributes & TI_IsVolatile) && !(adjectives & HT_IsVolatile))
            continue;
        if ((t->ti->attributes & TI_IsUnaligned) && !(adjectives & HT_IsUnaligned))
            continue;
        return ct;
    }
    return NULL;
}

void cxx_build_catch_object(void *dest, uint32_t adjectives, const cxx_type_descriptor *htype,
                            const cxx_catchable_type *ct, const cxx_thrown *t)
{
    if (!dest || !ct || !htype || !htype->name[0] || !t->object)
        return;
    if (adjectives & HT_IsReference) {
        *(void **)dest = adjust(t->object, &ct->off);
    } else if (ct->properties & CT_IsSimpleType) {
        memcpy(dest, t->object, (size_t)ct->size);
        /* a pointer is converted to the base class the clause names */
        if (ct->size == (int32_t)sizeof(void *) && *(void **)dest)
            *(void **)dest = adjust(*(void **)dest, &ct->off);
    } else {
        void *src = adjust(t->object, &ct->off);
        void *cp = cxx_ptr(t->base, ct->copy);
        if (!cp)
            memcpy(dest, src, (size_t)ct->size);
        else if (ct->properties & CT_HasVirtualBase)
            ((copy_vb_fn)cp)(dest, src, 1);
        else
            ((copy_fn)cp)(dest, src);
    }
}

/* ---- frames with a runtime-tracked state ------------------------------------------------------ */
#define NSTATES 64
static __thread struct {
    uintptr_t frame;
    int state, skip;
} states[NSTATES];
static __thread int nstates;

void cxx_state_set(uintptr_t frame, int state, int skip)
{
    for (int i = 0; i < nstates; i++)
        if (states[i].frame == frame) {
            states[i].state = state;
            states[i].skip = skip;
            return;
        }
    if (nstates == NSTATES)
        aw_fatal("C++ exceptions: too many nested catch blocks");
    states[nstates].frame = frame;
    states[nstates].state = state;
    states[nstates].skip = skip;
    nstates++;
}

int cxx_state_get(uintptr_t frame, int *state, int *skip)
{
    for (int i = 0; i < nstates; i++)
        if (states[i].frame == frame) {
            *state = states[i].state;
            *skip = states[i].skip;
            return 1;
        }
    return 0;
}

void cxx_state_clear(uintptr_t frame)
{
    for (int i = 0; i < nstates; i++)
        if (states[i].frame == frame) {
            states[i] = states[--nstates];
            return;
        }
}

void cxx_state_purge(uintptr_t sp)
{
    for (int i = 0; i < nstates;)
        if (states[i].frame < sp)
            states[i] = states[--nstates];
        else
            i++;
}

/* ---- terminate, translators ------------------------------------------------------------------ */
typedef void(AWCDECL *terminate_handler)(void);
typedef void(AWCDECL *se_translator)(unsigned code, void *ep);
static __thread terminate_handler term_handler; /* per thread, as in the Microsoft CRT */
static __thread se_translator translator;

void cxx_terminate(void)
{
    terminate_handler h = term_handler;
    if (h) {
        term_handler = NULL;
        h();
    }
    fflush(stdout);
    __aw_msvcrt_abort();
    _exit(3);
}

API(msvcrt, terminate_handler, set_terminate, (terminate_handler h))
{
    terminate_handler old = term_handler;
    term_handler = h;
    return old;
}

API(msvcrt, terminate_handler, _get_terminate, (void)) { return term_handler; }

API(msvcrt, se_translator, _set_se_translator, (se_translator t))
{
    se_translator old = translator;
    translator = t;
    return old;
}

void *cxx_se_translator(void) { return (void *)translator; }

/* ---- throwing -------------------------------------------------------------------------------- */
#if AW_X86
/* __stdcall on x86 (MSVC declares it so; the CRT's other functions are cdecl) */
APICC(msvcrt, WINAPI, void, _CxxThrowException, (void *obj, const cxx_throw_info *ti))
{
    ULONG_PTR args[3] = {CXX_MAGIC_VC6, (ULONG_PTR)obj, (ULONG_PTR)ti};
    if (ti && (ti->attributes & TI_IsPure))
        args[0] = CXX_PURE_MAGIC;
    uncaught++;
    TRACE("_CxxThrowException(obj=%p, throwinfo=%p)", obj, (void *)ti);
    __aw_kernel32_RaiseException(CXX_EXCEPTION, EXC_NONCONTINUABLE, 3, args);
}
#else
/* x64: the SEH walk starts at the caller of RaiseException and cannot cross a runtime C frame, so
 * the entry point is a stub that has the PE caller's frame as its own: it calls the helper for the
 * parameters (the helper is ms_abi: the program's callee-saved registers survive) and tail-jumps
 * into RaiseException. */
static __thread ULONG_PTR throw_args[4];

ULONG_PTR *WINAPI aw_cxx_throw_args(void *obj, const cxx_throw_info *ti) __attribute__((used));
ULONG_PTR *WINAPI aw_cxx_throw_args(void *obj, const cxx_throw_info *ti)
{
    int mi = ti ? aw_mod_find_addr((uint64_t)(uintptr_t)ti) : -1;
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    throw_args[0] = ti && (ti->attributes & TI_IsPure) ? CXX_PURE_MAGIC : CXX_MAGIC_VC6;
    throw_args[1] = (ULONG_PTR)obj;
    throw_args[2] = (ULONG_PTR)ti;
    throw_args[3] = m ? (ULONG_PTR)m->base : 0;
    uncaught++;
    TRACE("_CxxThrowException(obj=%p, throwinfo=%p)", obj, (void *)ti);
    return throw_args;
}

void WINAPI __aw_msvcrt__CxxThrowException(void *obj, const void *ti);
AW_EXPORT_ENTRY(msvcrt, "_CxxThrowException", __aw_msvcrt__CxxThrowException)
__asm__(".text\n\t.p2align 4\n"
        ".globl __aw_msvcrt__CxxThrowException\n"
        "__aw_msvcrt__CxxThrowException:\n"
        "\tsub $0x28, %rsp\n"
        "\tcall aw_cxx_throw_args\n"
        "\tadd $0x28, %rsp\n"
        "\tmov %rax, %r9\n"
        "\tmov $0xE06D7363, %ecx\n"
        "\tmov $1, %edx\n"
        "\tmov $4, %r8d\n"
        "\tjmp __aw_kernel32_RaiseException\n");
#endif

/* ---- helpers for code that handles C++ exceptions itself (vcruntime exports) ------------------ */
typedef struct {
    cxx_exception_record *rec;
    void *ctx;
} cxx_exception_pointers;

/* __CxxDetectRethrow(ep): a `throw;` record gets the current exception's parameters */
API(msvcrt, int, __CxxDetectRethrow, (cxx_exception_pointers * ep))
{
    if (!ep || !ep->rec || !cxx_is_cxx_exception(ep->rec) || ep->rec->ExceptionInformation[2])
        return 0;
    cxx_exception_record *cur = cxx_rethrow_record();
    if (!cur)
        return 0;
    memcpy(ep->rec->ExceptionInformation, cur->ExceptionInformation, sizeof cur->ExceptionInformation);
    ep->rec->NumberParameters = cur->NumberParameters;
    uncaught++;
    return 1;
}

API(msvcrt, unsigned, __CxxQueryExceptionSize, (void)) { return (unsigned)sizeof(cxx_catch); }

/* __CxxRegisterExceptionObject(ep, frame_info): the exception becomes the current one, as a catch
 * block's does; frame_info is storage of __CxxQueryExceptionSize() bytes */
API(msvcrt, int, __CxxRegisterExceptionObject, (cxx_exception_pointers * ep, void *frame_info))
{
    if (!ep || !ep->rec || !frame_info)
        return 0;
    if (cxx_is_cxx_exception(ep->rec) && !ep->rec->ExceptionInformation[2]) {
        cxx_exception_record *cur = cxx_rethrow_record();
        if (cur)
            *ep->rec = *cur;
    }
    cxx_catch_begin(frame_info, ep->rec, ep->ctx);
    return 1;
}

API(msvcrt, void, __CxxUnregisterExceptionObject, (void *frame_info, int in_rethrow))
{
    if (!frame_info)
        return;
    cxx_catch *e = frame_info;
    e->rethrown = in_rethrow;
    cxx_catch_end(e, 1, NULL);
}

/* __CxxExceptionFilter(ep, type, adjectives, copy): EXCEPTION_EXECUTE_HANDLER when a catch clause
 * of that type takes the exception; *copy receives the clause's object */
API(msvcrt, int, __CxxExceptionFilter, (cxx_exception_pointers * ep, const cxx_type_descriptor *type, int adjectives,
                                        void **copy))
{
    if (!ep || !ep->rec)
        return 0;
    if (!cxx_is_cxx_exception(ep->rec))
        return type ? 0 : 1;
    cxx_thrown t;
    cxx_thrown_of(ep->rec, &t);
    if (!t.ti) {
        cxx_exception_record *cur = cxx_rethrow_record();
        if (!cur)
            return 0;
        cxx_thrown_of(cur, &t);
    }
    int any;
    const cxx_catchable_type *ct = cxx_match((uint32_t)adjectives, type, &t, &any);
    if (any)
        return 1;
    if (!ct)
        return 0;
    if (copy)
        cxx_build_catch_object(copy, (uint32_t)adjectives, type, ct, &t);
    return 1;
}

/* __CxxFrameHandler: msvcrt.dll's name for the language handler; the frame handler files alias
 * it. _is_exception_typeof(type, ep): whether the exception is of a C++ type */
API(msvcrt, int, _is_exception_typeof, (const cxx_type_descriptor *type, cxx_exception_pointers *ep))
{
    if (!ep || !ep->rec || !cxx_is_cxx_exception(ep->rec))
        return 0;
    cxx_thrown t;
    cxx_thrown_of(ep->rec, &t);
    int any;
    return cxx_match(0, type, &t, &any) != NULL;
}
