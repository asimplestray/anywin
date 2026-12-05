/* anywin runtime - MSVC C++ exception support (vcruntime140) and RTTI.
 *
 * _CxxThrowException raises the C++ exception code 0xE06D7363 through the runtime's Windows x64
 * SEH dispatcher (seh.c) with the MSVC parameters (magic, object, ThrowInfo, image base).
 * __CxxFrameHandler3/4 are the language handlers of MSVC-compiled C++ frames. They do not
 * implement catch blocks or destructor unwinding yet: they let the exception pass (continue
 * search), so a C++ exception thrown by MSVC code ends as an unhandled exception that is
 * reported, instead of being silently mishandled. Frames compiled by MinGW (libgcc's SEH
 * personality) are unaffected.
 *
 * __RTDynamicCast / __RTCastToVoid / __RTtypeid walk the x64 RTTI a MSVC image emits:
 *   vftable[-1] -> RTTICompleteObjectLocator (image-relative RVAs and pSelf on x64)
 *     -> RTTIClassHierarchyDescriptor -> RTTIBaseClassArray -> RTTIBaseClassDescriptor (PMD)
 *     -> TypeDescriptor (".?AVname@scope@@")
 * The algorithm follows the one in Microsoft's vcruntime140: the source class is located in the
 * hierarchy by its this-pointer displacement, the target must be unique and accessible, and the
 * result is the target subtree's PMD-adjusted address. A reference cast that fails throws
 * std::bad_cast (msvcp_exc.c).
 *
 * __current_exception / __current_exception_context are per-thread slots that vcruntime's
 * startup code and the unhandled-exception filter read. */
#include "msvcp.h"
#include "modules.h"

#define CXX_EXCEPTION 0xE06D7363u
#define CXX_MAGIC 0x19930520u
#define EXCEPTION_NONCONTINUABLE 1

extern void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);

static __thread void *cur_exception;
static __thread void *cur_context;

API(msvcrt, void **, __current_exception, (void)) { return &cur_exception; }
API(msvcrt, void **, __current_exception_context, (void)) { return &cur_context; }

API(msvcrt, void, _CxxThrowException, (void *obj, void *throw_info))
{
    ULONG_PTR args[4];
    int mi = aw_mod_find_addr((uint64_t)(uintptr_t)throw_info);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    args[0] = CXX_MAGIC;
    args[1] = (ULONG_PTR)obj;
    args[2] = (ULONG_PTR)throw_info;
    args[3] = m ? (ULONG_PTR)m->base : 0;
    TRACE("_CxxThrowException(obj=%p, throwinfo=%p)", obj, throw_info);
    __aw_kernel32_RaiseException(CXX_EXCEPTION, EXCEPTION_NONCONTINUABLE, 4, args);
}

/* language handlers: ExceptionContinueSearch (1) for dispatch and unwind alike */
static int warned;
static int cxx_handler(void *rec)
{
    if (rec && *(DWORD *)rec == CXX_EXCEPTION && !__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
        aw_log("C++ exception passes through an MSVC C++ frame: catch blocks of MSVC-compiled code are not "
               "supported");
    return 1;
}
API(msvcrt, int, __CxxFrameHandler4, (void *rec, uint64_t frame, void *ctx, void *dc))
{
    (void)frame, (void)ctx, (void)dc;
    return cxx_handler(rec);
}
API(msvcrt, int, __CxxFrameHandler3, (void *rec, uint64_t frame, void *ctx, void *dc))
{
    (void)frame, (void)ctx, (void)dc;
    return cxx_handler(rec);
}

/* msvcrt.dll's name for the same x64 language handler */
ALIAS(msvcrt, __CxxFrameHandler, __aw_msvcrt___CxxFrameHandler3);

/* std::exception's message storage (vcruntime's __std_exception_data) */
typedef struct {
    const char *what;
    BYTE do_free;
} std_exception_data;

API(msvcrt, void, __std_exception_copy, (const std_exception_data *from, std_exception_data *to))
{
    if (from->do_free && from->what) {
        char *s = strdup(from->what);
        to->what = s;
        to->do_free = s != NULL;
    } else {
        to->what = from->what;
        to->do_free = 0;
    }
}

API(msvcrt, void, __std_exception_destroy, (std_exception_data *d))
{
    if (d->do_free)
        free((void *)d->what);
    d->what = NULL;
    d->do_free = 0;
}

/* pointer-to-member displacement of a base class: this + mdisp, through the vbtable when pdisp >= 0 */
typedef struct {
    int mdisp, pdisp, vdisp;
} PMD;

API(msvcrt, void *, __AdjustPointer, (void *p, const PMD *pmd))
{
    char *r = (char *)p + pmd->mdisp;
    if (pmd->pdisp >= 0) {
        const char *vbt = *(const char **)((char *)p + pmd->pdisp);
        r += *(const int *)(vbt + pmd->vdisp) + pmd->pdisp;
    }
    return r;
}

/* ---- RTTI ---------------------------------------------------------------------------------------
 * Layouts of <rttidata.h>, all offsets image-relative (int) on x64:
 *
 *   TypeDescriptor              { void *pVFTable; void *spare; char name[]; }   name at +16
 *   RTTICompleteObjectLocator   { signature, offset, cdOffset, pTypeDescriptor, pClassDescriptor,
 *                                 pSelf }                                      24 bytes
 *   RTTIClassHierarchyDescriptor{ signature, attributes, numBaseClasses, pBaseClassArray } 16 bytes
 *   RTTIBaseClassDescriptor     { pTypeDescriptor, numContainedBases, PMD, attributes,
 *                                 pClassDescriptor }                           28 bytes
 *   RTTIBaseClassArray          { int arrayOfBaseClassDescriptors[]; }
 *
 * The base class array is a depth-first preorder of the complete class and its bases; the first
 * entry describes the complete class. numContainedBases is the number of entries in that class's
 * subtree, so [i+1, i+numContainedBases] are its bases. PMD.pdisp is -1 when the base is not
 * virtual; otherwise the vbtable pointer lives at complete+pdisp and the base displacement is the
 * int at vbtable+vdisp. */
typedef struct {
    void *vftable;
    void *spare;
    char name[];
} rtti_type_descriptor;

typedef struct {
    int32_t pTypeDescriptor;
    uint32_t numContainedBases;
    int32_t mdisp, pdisp, vdisp;
    uint32_t attributes;
    int32_t pClassHierarchyDescriptor;
} rtti_base_class_descriptor;

typedef struct {
    uint32_t signature;
    uint32_t attributes;
    uint32_t numBaseClasses;
    int32_t pBaseClassArray;
} rtti_class_hierarchy_descriptor;

typedef struct {
    uint32_t signature;
    uint32_t offset;
    uint32_t cdOffset;
    int32_t pTypeDescriptor;
    int32_t pClassDescriptor;
    int32_t pSelf;
} rtti_complete_object_locator;

_Static_assert(offsetof(rtti_type_descriptor, name) == 16, "TypeDescriptor name");
_Static_assert(sizeof(rtti_base_class_descriptor) == 28, "RTTIBaseClassDescriptor");
_Static_assert(sizeof(rtti_class_hierarchy_descriptor) == 16, "RTTIClassHierarchyDescriptor");
_Static_assert(sizeof(rtti_complete_object_locator) == 24, "RTTICompleteObjectLocator");

/* RTTIBaseClassDescriptor::attributes */
#define BCD_NOTVISIBLE 0x01
#define BCD_AMBIGUOUS 0x02
#define BCD_PRIVORPROTBASE 0x04
#define BCD_PRIVORPROTINCOMPOBJ 0x08
#define BCD_VBOFCONTOBJ 0x10
#define BCD_NONPOLYMORPHIC 0x20

/* RTTIClassHierarchyDescriptor::attributes */
#define CHD_MULTINH 0x01
#define CHD_VIRTINH 0x02

static const void *rtti_at(uintptr_t base, int32_t rva) { return (const void *)(base + (intptr_t)rva); }

/* The module an object locator's RVAs are relative to. Locators in a PE image carry pSelf (the RVA
 * of the locator itself); the runtime's own tables (msvcp_exc.c) do too. Old-style locators
 * (signature 0) are resolved through the module registry like RtlPcToFileHeader. */
static uintptr_t rtti_image_base(const rtti_complete_object_locator *col)
{
    if (col->signature != 0 && col->pSelf != 0)
        return (uintptr_t)col - (intptr_t)col->pSelf;
    int mi = aw_mod_find_addr((uint64_t)(uintptr_t)col);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    return m ? (uintptr_t)m->base : (uintptr_t)col;
}

/* The complete object of the vftable at `inptr`: the locator's `offset` is the displacement of
 * that vftable in the complete class. A nonzero cdOffset is the distance to the constructor
 * displacement (vtordisp) that construction of a virtual base subobject leaves in front of it. */
static char *rtti_complete_object(void *inptr, const rtti_complete_object_locator *col)
{
    int32_t disp = 0;
    if (col->cdOffset)
        disp = *(const int32_t *)((const char *)inptr - col->cdOffset);
    return (char *)inptr - disp - (int32_t)col->offset;
}

/* this-pointer displacement of base `b` from the complete object */
static intptr_t rtti_pmd(const char *obj, const rtti_base_class_descriptor *b)
{
    intptr_t off = b->mdisp;
    if (b->pdisp >= 0) {
        const char *vbt = *(const char *const *)(obj + b->pdisp);
        off += *(const int32_t *)(vbt + b->vdisp) + b->pdisp;
    }
    return off;
}

/* TypeDescriptors are compared by address first and by decorated name second: the same type from
 * two images has a different descriptor but the same ".?AV..." text. */
static int rtti_td_equal(const rtti_type_descriptor *a, const rtti_type_descriptor *b)
{
    if (a == b)
        return 1;
    if (!a || !b)
        return 0;
    return strcmp(a->name, b->name) == 0;
}

/* the locator of the object's vftable: vftable[-1] holds a pointer to it */
static const rtti_complete_object_locator *rtti_locate(void *obj)
{
    void *vft = *(void **)obj;
    return vft ? *(const rtti_complete_object_locator *const *)((char *)vft - sizeof(void *)) : NULL;
}

API(msvcrt, void *, __RTCastToVoid, (void *obj))
{
    if (!obj)
        return NULL;
    const rtti_complete_object_locator *col = rtti_locate(obj);
    return col ? rtti_complete_object(obj, col) : NULL;
}

/* typeid(x) of a polymorphic lvalue: the type descriptor of the object's complete type. */
static void *rt_typeid(void *obj)
{
    if (!obj) {
        msvcp_throw_later(MX_BAD_TYPEID, "Attempted a typeid of NULL pointer!", 0);
        return NULL;
    }
    const rtti_complete_object_locator *col = rtti_locate(obj);
    if (!col) {
        msvcp_throw_later(MX_BAD_TYPEID, "Attempted a typeid of a non-polymorphic object!", 0);
        return NULL;
    }
    return (void *)rtti_at(rtti_image_base(col), col->pTypeDescriptor);
}

AW_EXPORT_THROWING(msvcrt, "__RTtypeid", void *, aw_RTtypeid, (void *obj))
{
    return rt_typeid(obj);
}

/* One pass over the base class array. Returns the unique target base descriptor whose this-pointer
 * displacement is *target_off, or NULL when the target is absent/ambiguous/inaccessible. The
 * source descriptor is matched by its own this-pointer displacement, because an ambiguous base
 * appears more than once in the array and only one occurrence is the subobject the cast starts
 * from. MSVC's own implementation distinguishes the downcast and crosscast cases the same way:
 * a target whose subtree contains the source is a downcast (the intermediate bases must be
 * accessible), anything else is a crosscast (the two endpoints must be accessible). */
static const rtti_base_class_descriptor *rtti_find_target(uintptr_t base, const rtti_class_hierarchy_descriptor *chd,
                                                          const char *obj, intptr_t src_off,
                                                          const rtti_type_descriptor *src_td,
                                                          const rtti_type_descriptor *dst_td,
                                                          intptr_t *dst_off)
{
    const int32_t *bca = rtti_at(base, chd->pBaseClassArray);
    uint32_t n = chd->numBaseClasses;
    const rtti_base_class_descriptor *target = NULL, *source = NULL;
    int32_t ti = -1, si = -1;

    for (uint32_t i = 0; i < n; i++) {
        const rtti_base_class_descriptor *b = rtti_at(base, bca[i]);
        const rtti_type_descriptor *td = rtti_at(base, b->pTypeDescriptor);
        if (rtti_td_equal(td, dst_td)) {
            if (target && rtti_pmd(obj, target) != rtti_pmd(obj, b))
                return NULL; /* the same type at two subobjects: ambiguous */
            if (!target) {
                target = b;
                ti = (int32_t)i;
            }
        }
        if (rtti_td_equal(td, src_td) && rtti_pmd(obj, b) == src_off) {
            source = b;
            si = (int32_t)i;
        }
    }
    (void)ti;
    (void)si;
    (void)source;
    if (!target || (target->attributes & (BCD_NOTVISIBLE | BCD_AMBIGUOUS)))
        return NULL;
    if (source && (source->attributes & BCD_NOTVISIBLE))
        return NULL;
    /* the path between a target and a source that contain one another must be public */
    if (source) {
        int32_t lo = ti < si ? ti : si, hi = ti < si ? si : ti;
        const rtti_base_class_descriptor *outer = ti < si ? target : source;
        if ((uint32_t)(hi - lo) <= outer->numContainedBases) {
            for (int32_t j = lo + 1; j <= hi; j++) {
                const rtti_base_class_descriptor *b = rtti_at(base, bca[j]);
                if (b->attributes & (BCD_NOTVISIBLE | BCD_PRIVORPROTBASE | BCD_PRIVORPROTINCOMPOBJ))
                    return NULL;
            }
        }
    }
    *dst_off = rtti_pmd(obj, target);
    return target;
}

static void *rt_dynamic_cast(void *inptr, int vfdelta, void *src_td, void *dst_td, int is_reference)
{
    if (!inptr)
        return NULL;
    const rtti_complete_object_locator *col = rtti_locate(inptr);
    if (!col) {
        if (is_reference)
            msvcp_throw_later(MX_BAD_CAST, "Bad dynamic_cast!", 0);
        return NULL;
    }
    uintptr_t base = rtti_image_base(col);
    char *obj = rtti_complete_object(inptr, col);
    intptr_t src_off = (char *)inptr - vfdelta - obj;
    const rtti_class_hierarchy_descriptor *chd = rtti_at(base, col->pClassDescriptor);
    intptr_t dst_off = 0;
    void *ret = NULL;

    if (rtti_find_target(base, chd, obj, src_off, src_td, dst_td, &dst_off))
        ret = obj + dst_off;
    if (!ret && is_reference)
        msvcp_throw_later(MX_BAD_CAST, "Bad dynamic_cast!", 0);
    return ret;
}

void *WINAPI aw_RTDynamicCast_impl(void *inptr, int vfdelta, void *src_td, void *dst_td, int is_reference)
{
    return rt_dynamic_cast(inptr, vfdelta, src_td, dst_td, is_reference);
}

/* The generic MSVCP_THROWING stub passes only the register arguments to its impl; this entry point
 * has a fifth argument on the stack (isReference), so it gets a stub that copies it down into the
 * callee's argument home area and then raises a queued exception as usual. */
extern void *AWCDECL __aw_msvcrt___RTDynamicCast(void *inptr, int vfdelta, void *src_td, void *dst_td,
                                                int is_reference);
AW_EXPORT_ENTRY(msvcrt, "__RTDynamicCast", __aw_msvcrt___RTDynamicCast);
__asm__(".text\n\t.p2align 4\n"
        ".globl __aw_msvcrt___RTDynamicCast\n"
        "__aw_msvcrt___RTDynamicCast:\n"
        "\tsub $0x28, %rsp\n"
        "\tmov 0x50(%rsp), %rax\n" /* caller's fifth argument */
        "\tmov %rax, 0x20(%rsp)\n"
        "\tcall aw_RTDynamicCast_impl\n"
        "\tmov msvcp_pend_flag@gottpoff(%rip), %rcx\n"
        "\tcmpl $0, %fs:(%rcx)\n"
        "\tjne 1f\n"
        "\tadd $0x28, %rsp\n"
        "\tret\n"
        "1:\tcall msvcp_pending_take\n"
        "\tadd $0x28, %rsp\n"
        "\tmov %rax, %r9\n"
        "\tmov $0xE06D7363, %ecx\n"
        "\tmov $1, %edx\n"
        "\tmov $4, %r8d\n"
        "\tjmp __aw_kernel32_RaiseException\n");
