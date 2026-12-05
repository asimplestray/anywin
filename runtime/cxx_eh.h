/* anywin runtime - MSVC C++ exception handling, shared by the x86-64 and x86 frame handlers.
 *
 * The data MSVC emits for a throw site and for a function with try/catch, as laid out by both
 * targets. On x86-64 every reference in these tables is a 32-bit RVA: the throw tables
 * (ThrowInfo, CatchableType, TypeDescriptor) relative to the image base the thrower passes in
 * ExceptionInformation[3], the function tables relative to the image base of the function. On x86
 * the same 32-bit fields hold absolute pointers. cxx_ptr() resolves either form.
 *
 *   ThrowInfo          { attributes, pmfnUnwind, pForwardCompat, pCatchableTypeArray }
 *   CatchableTypeArray { nCatchableTypes, arrayOfCatchableTypes[] }
 *   CatchableType      { properties, pType, PMD thisDisplacement, sizeOrOffset, copyFunction }
 *   TypeDescriptor     { pVFTable, spare, name[] }        (name at +16 on x86-64, +8 on x86)
 *
 * The exception itself is RaiseException(0xE06D7363, EXCEPTION_NONCONTINUABLE, n,
 * {0x19930520, object, ThrowInfo[, image base]}) with n = 4 on x86-64 and 3 on x86. `throw;`
 * raises it with object and ThrowInfo NULL: the frame handler substitutes the exception being
 * handled.
 *
 * Per thread, the runtime keeps the stack of exceptions whose catch block is running (cxx_catch):
 * `throw;`, std::current_exception, __current_exception and std::uncaught_exceptions read it, and
 * it decides when an exception object is destroyed (when the last catch block that holds it ends,
 * unless it leaves by rethrowing that same object). */
#ifndef AW_CXX_EH_H
#define AW_CXX_EH_H
#include "aw.h"

#define CXX_EXCEPTION 0xE06D7363u
#define CXX_MAGIC_VC6 0x19930520u
#define CXX_MAGIC_VC7 0x19930521u
#define CXX_MAGIC_VC8 0x19930522u
#define CXX_PURE_MAGIC 0x01994000u
#define CXX_NPARAMS (AW_X86 ? 3 : 4)

/* ThrowInfo.attributes */
#define TI_IsConst 0x01
#define TI_IsVolatile 0x02
#define TI_IsUnaligned 0x04
#define TI_IsPure 0x08
#define TI_IsWinRT 0x10

/* CatchableType.properties */
#define CT_IsSimpleType 0x01
#define CT_ByReferenceOnly 0x02
#define CT_HasVirtualBase 0x04
#define CT_IsWinRTHandle 0x08
#define CT_IsStdBadAlloc 0x10

/* HandlerType.adjectives */
#define HT_IsConst 0x01
#define HT_IsVolatile 0x02
#define HT_IsUnaligned 0x04
#define HT_IsReference 0x08
#define HT_IsResumable 0x10
#define HT_IsStdDotDot 0x40
#define HT_IsBadAllocCompat 0x80
#define HT_IsComplusEh 0x80000000u

/* FuncInfo.EHFlags (magic >= 0x19930522) */
#define FI_EHS_FLAG 0x01      /* /EHs: catch(...) does not catch structured exceptions */
#define FI_DYNSTKALIGN_FLAG 0x02
#define FI_EHNOEXCEPT_FLAG 0x04

typedef struct {
    void *vftable;
    void *spare;
    char name[];
} cxx_type_descriptor;

typedef struct {
    int32_t mdisp, pdisp, vdisp;
} cxx_pmd;

typedef struct {
    uint32_t properties;
    int32_t type;          /* cxx_type_descriptor */
    cxx_pmd off;
    int32_t size;
    int32_t copy;          /* copy constructor (x86: thiscall) */
} cxx_catchable_type;

typedef struct {
    int32_t count;
    int32_t types[];       /* cxx_catchable_type */
} cxx_catchable_type_array;

typedef struct {
    uint32_t attributes;
    int32_t unwind;        /* destructor of the thrown object (x86: thiscall) */
    int32_t forward_compat;
    int32_t catchable;     /* cxx_catchable_type_array */
} cxx_throw_info;

_Static_assert(sizeof(cxx_catchable_type) == 28, "CatchableType");
_Static_assert(sizeof(cxx_throw_info) == 16, "ThrowInfo");

/* An RVA (x86-64) or an absolute pointer (x86) of a 32-bit table field; 0 is NULL in both */
static inline void *cxx_ptr(uintptr_t base, int32_t v)
{
    if (!v)
        return NULL;
#if AW_X86
    (void)base;
    return (void *)(uintptr_t)(uint32_t)v;
#else
    return (void *)(base + (intptr_t)v);
#endif
}

/* Windows exception structures in the runtime's own word size (seh.c / seh_x86.c layouts) */
typedef struct cxx_exception_record {
    DWORD ExceptionCode, ExceptionFlags;
    struct cxx_exception_record *ExceptionRecord;
    void *ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} cxx_exception_record;
_Static_assert(sizeof(cxx_exception_record) == (AW_X86 ? 80 : 152), "EXCEPTION_RECORD");

#define EXC_NONCONTINUABLE 0x01
#define EXC_UNWINDING 0x02
#define EXC_EXIT_UNWIND 0x04
#define EXC_TARGET_UNWIND 0x20
#define EXC_UNWIND_MASK (EXC_UNWINDING | EXC_EXIT_UNWIND)

/* ExceptionContinueExecution / ExceptionContinueSearch */
#define CXX_DISP_CONTINUE_EXECUTION 0
#define CXX_DISP_CONTINUE_SEARCH 1

/* the thrown object, its ThrowInfo and the base its RVAs are relative to */
typedef struct {
    void *object;
    const cxx_throw_info *ti;
    uintptr_t base;
} cxx_thrown;

/* A C++ exception record (any of the three magic numbers, ThrowInfo not NULL) */
int cxx_is_cxx_exception(const cxx_exception_record *rec);
void cxx_thrown_of(const cxx_exception_record *rec, cxx_thrown *t);

/* A running catch block (innermost first). The record is a copy: the original lives on the
 * stack of the raise and is reused. */
typedef struct cxx_catch {
    struct cxx_catch *prev;
    cxx_exception_record rec;
    void *context;          /* CONTEXT of the raise (__current_exception_context) */
    cxx_thrown thrown;
    int rethrown;           /* left by `throw;` of this same object: it lives on */
} cxx_catch;

/* `throw;`: the record of the exception being handled, NULL when there is none */
cxx_exception_record *cxx_rethrow_record(void);
/* Before calling a catch block: the exception is caught (std::uncaught_exceptions drops), and
 * becomes the current one. *e is the caller's storage, linked until cxx_catch_end. */
void cxx_catch_begin(cxx_catch *e, const cxx_exception_record *rec, void *context);
/* After the catch block: normal = it returned; otherwise an exception `leaving` (may be NULL)
 * unwinds it. Destroys the object when no other running catch block holds it and it is not being
 * rethrown. Unlinks e (and anything above it). */
void cxx_catch_end(cxx_catch *e, int normal, const cxx_exception_record *leaving);

/* Matching a catch clause: the CatchableType of the thrown type the handler accepts, NULL when it
 * does not. A handler without a type (catch(...)) matches with *any = 1 and returns NULL. */
const cxx_catchable_type *cxx_match(uint32_t adjectives, const cxx_type_descriptor *htype, const cxx_thrown *t,
                                    int *any);
/* Copies the thrown object into the catch clause's parameter at dest */
void cxx_build_catch_object(void *dest, uint32_t adjectives, const cxx_type_descriptor *htype,
                            const cxx_catchable_type *ct, const cxx_thrown *t);
void cxx_destroy_object(const cxx_thrown *t);
/* Moves the thrown object of a C++ exception record to the heap (copy, then destroy the original),
 * for an exception whose thrower's frame goes away before it is caught (a translator's throw) */
void cxx_relocate_thrown(cxx_exception_record *rec);
/* A heap copy of the thrown object (copy constructor of its exact type), NULL on failure; and
 * handing such a copy to the runtime, which frees it when the exception's last catch ends */
void *cxx_copy_object(const cxx_thrown *t);
int cxx_own_heap_object(void *p);

/* std::terminate (handler set with set_terminate, then abort) */
void cxx_terminate(void) __attribute__((noreturn));
/* _set_se_translator: the translator of the calling thread, or NULL */
void *cxx_se_translator(void);

/* Frames whose state comes from the runtime rather than from the instruction pointer: after a catch
 * clause is chosen, the frame that holds it has been unwound to the try block's start, but its
 * instruction pointer (seen when an exception later leaves the catch block) still lies inside the
 * try block. Keyed by the establisher frame; per thread. */
/* skip: the index in the try map of the try block whose catch runs; the frame's search then only
 * looks at the try blocks after it (the map lists the innermost first, so these are the ones around
 * it). -1: none */
void cxx_state_set(uintptr_t frame, int state, int skip);
int cxx_state_get(uintptr_t frame, int *state, int *skip);
void cxx_state_clear(uintptr_t frame);
void cxx_state_purge(uintptr_t sp); /* drops frames below sp (they were abandoned) */

/* std::uncaught_exceptions bookkeeping */
void cxx_throw_counted(void);
#endif
