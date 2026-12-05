/* anywin runtime - C++ runtime entry points of msvcr110 (Visual C++ 2012) beyond msvcrt_cxx.c, x64 and x86.
 *
 * The 2012 runtime moved exception into namespace std and gave it its own decorated names; the
 * class is the one msvcrt_cxx.c builds ({ vptr, what, do_free }), so the std:: constructors, the
 * destructor and what() are thin entry points over aw_std_exception_init / _destroy (msvcp.h) and
 * the same vtable. std::bad_cast has the same base layout and a vtable of its own. Also here:
 *   - the type_info members the 2012 headers inline calls to (operator==, !=, before, name,
 *     raw_name, _Name_base, the destructor helpers) and __clean_type_info_names_internal, over the
 *     name cache of msvcrt_cxx.c. type_info is { vptr, _M_data (cached readable name), _M_d_name[] }
 *     (decorated, with the leading '.'): comparisons are strcmp of the names behind the '.', as in
 *     the real library.
 *   - _set_new_handler in its C++ spelling (shares the handler of _callnewh, which operator new loops
 *     through).
 *   - the exception_ptr helpers of cxx_exception_ptr.c under msvcrt too (msvcr110 exports the
 *     __ExceptionPtr* functions itself, msvcp140 only from 2015 on).
 *   - the CRT's exception plumbing: __CppXcptFilter, __crtUnhandledException, __crtTerminateProcess,
 *     __crtSetUnhandledExceptionFilter, __crt_debugger_hook; on x64 __crtCaptureCurrentContext,
 *     __crtCapturePreviousContext and _local_unwind (the x86 library has none of the three). */
#include "msvcp.h"
#include <pthread.h>

typedef struct {
    void *const *vt;
    const char *what;
    unsigned char do_free;
    unsigned char pad[3]; /* cleared by aw_std_exception_init */
} exc_t;
_Static_assert(sizeof(exc_t) == (AW_X86 ? 12 : 24), "std::exception layout");

extern const char *AW_THISCALL aw_exception_what(const exc_t *e);

/* ---- std::exception -------------------------------------------------------------------------- */

/* the std:: constructors build the object with the vftable (and RTTI) of msvcp_exc.c, so typeid and
 * dynamic_cast see a real std::exception */
static exc_t *exc_make(exc_t *e, const char *what, int copy, int cls)
{
    aw_std_exception_init(e, what, copy);
    e->vt = (void *const *)msvcp_exc_vtable(cls);
    return e;
}

AW_EXPORT_MEMBER(msvcrt, "??0exception@std@@QEAA@XZ", "??0exception@std@@QAE@XZ", exc_t *, aw_std_exc_ctor0,
                 (exc_t * e))
{
    return exc_make(e, NULL, 0, MX_EXCEPTION);
}

/* exception(const char *const &what): the message is copied */
AW_EXPORT_MEMBER(msvcrt, "??0exception@std@@QEAA@AEBQEBD@Z", "??0exception@std@@QAE@ABQBD@Z", exc_t *,
                 aw_std_exc_ctor_str, (exc_t * e, const char *const *what))
{
    return exc_make(e, what ? *what : NULL, 1, MX_EXCEPTION);
}

/* exception(const char *const &what, int): the pointer is kept, whatever the integer */
AW_EXPORT_MEMBER(msvcrt, "??0exception@std@@QEAA@AEBQEBDH@Z", "??0exception@std@@QAE@ABQBDH@Z", exc_t *,
                 aw_std_exc_ctor_nocopy, (exc_t * e, const char *const *what, int dummy))
{
    (void)dummy;
    return exc_make(e, what ? *what : NULL, 0, MX_EXCEPTION);
}

AW_EXPORT_MEMBER(msvcrt, "??0exception@std@@QEAA@AEBV01@@Z", "??0exception@std@@QAE@ABV01@@Z", exc_t *,
                 aw_std_exc_copy, (exc_t * e, const exc_t *from))
{
    return exc_make(e, from->what, from->do_free, MX_EXCEPTION);
}

AW_EXPORT_MEMBER(msvcrt, "??1exception@std@@UEAA@XZ", "??1exception@std@@UAE@XZ", void, aw_std_exc_dtor, (exc_t * e))
{
    aw_std_exception_destroy(e);
}

AW_EXPORT_MEMBER(msvcrt, "?what@exception@std@@UEBAPEBDXZ", "?what@exception@std@@UBEPBDXZ", const char *,
                 aw_std_exc_what, (const exc_t *e))
{
    return aw_exception_what(e);
}

/* exception::_Tidy and _Copy_str, which the library's own members use */
AW_EXPORT_MEMBER(msvcrt, "?_Tidy@exception@std@@AEAAXXZ", "?_Tidy@exception@std@@AAEXXZ", void, aw_std_exc_tidy,
                 (exc_t * e))
{
    aw_std_exception_destroy(e);
}

AW_EXPORT_MEMBER(msvcrt, "?_Copy_str@exception@std@@AEAAXPEBD@Z", "?_Copy_str@exception@std@@AAEXPBD@Z", void,
                 aw_std_exc_copy_str, (exc_t * e, const char *what))
{
    if (what) {
        char *s = strdup(what);
        if (s) {
            e->what = s;
            e->do_free = 1;
        }
    }
}

/* operator=: the message is copied when the source owns its copy, shared otherwise */
static exc_t *exc_assign(exc_t *e, const exc_t *from)
{
    if (e != from) {
        const char *w = from->what;
        int own = from->do_free;
        aw_std_exception_destroy(e);
        e->what = w;
        e->do_free = 0;
        if (own && w) {
            char *s = strdup(w);
            e->what = s;
            e->do_free = s != NULL;
        }
    }
    return e;
}

AW_EXPORT_MEMBER(msvcrt, "??4exception@std@@QEAAAEAV01@AEBV01@@Z", "??4exception@std@@QAEAAV01@ABV01@@Z", exc_t *,
                 aw_std_exc_assign, (exc_t * e, const exc_t *from))
{
    return exc_assign(e, from);
}

/* ---- std::bad_cast --------------------------------------------------------------------------- */

static exc_t *bc_make(exc_t *e, const char *what, int copy)
{
    return exc_make(e, what, copy, MX_BAD_CAST);
}

/* bad_cast(const char *message): the message is copied */
AW_EXPORT_MEMBER(msvcrt, "??0bad_cast@std@@QEAA@PEBD@Z", "??0bad_cast@std@@QAE@PBD@Z", exc_t *, aw_bad_cast_ctor,
                 (exc_t * e, const char *what))
{
    return bc_make(e, what, 1);
}

/* the default-argument closure: bad_cast() is bad_cast("bad cast") */
AW_EXPORT_MEMBER(msvcrt, "??_Fbad_cast@std@@QEAAXXZ", "??_Fbad_cast@std@@QAEXXZ", exc_t *, aw_bad_cast_ctor_default,
                 (exc_t * e))
{
    return bc_make(e, "bad cast", 1);
}

/* the private bad_cast(const char *const *): the pointer is kept */
AW_EXPORT_MEMBER(msvcrt, "??0bad_cast@std@@AEAA@PEBQEBD@Z", "??0bad_cast@std@@AAE@PBQBD@Z", exc_t *,
                 aw_bad_cast_ctor_nocopy, (exc_t * e, const char *const *what))
{
    return bc_make(e, what ? *what : NULL, 0);
}

AW_EXPORT_MEMBER(msvcrt, "??0bad_cast@std@@QEAA@AEBV01@@Z", "??0bad_cast@std@@QAE@ABV01@@Z", exc_t *,
                 aw_bad_cast_copy, (exc_t * e, const exc_t *from))
{
    return bc_make(e, from->what, from->do_free);
}

AW_EXPORT_MEMBER(msvcrt, "??1bad_cast@std@@UEAA@XZ", "??1bad_cast@std@@UAE@XZ", void, aw_bad_cast_dtor, (exc_t * e))
{
    aw_std_exception_destroy(e);
}

AW_EXPORT_MEMBER(msvcrt, "??4bad_cast@std@@QEAAAEAV01@AEBV01@@Z", "??4bad_cast@std@@QAEAAV01@ABV01@@Z", exc_t *,
                 aw_bad_cast_assign, (exc_t * e, const exc_t *from))
{
    return exc_assign(e, from);
}

/* ---- type_info ------------------------------------------------------------------------------- */

typedef struct ti_node {
    void *mem;
    struct ti_node *next;
} ti_node;

extern pthread_mutex_t aw_ti_lock; /* msvcrt_cxx.c: guards the name cache and its list */
extern const char *AWCDECL __aw_msvcrt___std_type_info_name(void *data, ti_node *root);

/* the object is { vptr, _M_data, _M_d_name[] }: the cache slot and the decorated name follow the vptr */
#define TI_DATA(t) ((void *)((const char *)(t) + sizeof(void *)))
#define TI_DECORATED(t) ((const char *)(t) + 2 * sizeof(void *))

static const char *ti_name(const void *t, ti_node *root)
{
    return __aw_msvcrt___std_type_info_name(TI_DATA(t), root);
}

/* the type names are equal when the decorated names behind their leading '.' are */
AW_EXPORT_MEMBER(msvcrt, "??8type_info@@QEBA_NAEBV0@@Z", "??8type_info@@QBE_NABV0@@Z", BYTE, aw_ti_equal,
                 (const void *a, const void *b))
{
    return strcmp(TI_DECORATED(a) + 1, TI_DECORATED(b) + 1) == 0;
}

AW_EXPORT_MEMBER(msvcrt, "??9type_info@@QEBA_NAEBV0@@Z", "??9type_info@@QBE_NABV0@@Z", BYTE, aw_ti_not_equal,
                 (const void *a, const void *b))
{
    return strcmp(TI_DECORATED(a) + 1, TI_DECORATED(b) + 1) != 0;
}

AW_EXPORT_MEMBER(msvcrt, "?before@type_info@@QEBA_NAEBV1@@Z", "?before@type_info@@QBE_NABV1@@Z", BYTE, aw_ti_before,
                 (const void *a, const void *b))
{
    return strcmp(TI_DECORATED(a) + 1, TI_DECORATED(b) + 1) < 0;
}

AW_EXPORT_MEMBER(msvcrt, "?raw_name@type_info@@QEBAPEBDXZ", "?raw_name@type_info@@QBEPBDXZ", const char *,
                 aw_ti_raw_name, (const void *t))
{
    return TI_DECORATED(t);
}

/* name(root): the readable name, made on first use and chained on `root` for __clean_type_info_names */
AW_EXPORT_MEMBER(msvcrt, "?name@type_info@@QEBAPEBDPEAU__type_info_node@@@Z",
                 "?name@type_info@@QBEPBDPAU__type_info_node@@@Z", const char *, aw_ti_name,
                 (const void *t, ti_node *root))
{
    return ti_name(t, root);
}

AW_EXPORT_MEMBER(msvcrt, "?_name_internal_method@type_info@@QEBAPEBDPEAU__type_info_node@@@Z",
                 "?_name_internal_method@type_info@@QBEPBDPAU__type_info_node@@@Z", const char *,
                 aw_ti_name_internal_method, (const void *t, ti_node *root))
{
    return ti_name(t, root);
}

AW_EXPORT_FN(msvcrt, "?_Name_base@type_info@@CAPEBDPEBV1@PEAU__type_info_node@@@Z",
             "?_Name_base@type_info@@CAPBDPBV1@PAU__type_info_node@@@Z", const char *, aw_ti_name_base,
             (const void *t, ti_node *root))
{
    return ti_name(t, root);
}

AW_EXPORT_FN(msvcrt, "?_Name_base_internal@type_info@@CAPEBDPEBV1@PEAU__type_info_node@@@Z",
             "?_Name_base_internal@type_info@@CAPBDPBV1@PAU__type_info_node@@@Z", const char *,
             aw_ti_name_base_internal, (const void *t, ti_node *root))
{
    return ti_name(t, root);
}

/* The readable name of an object belongs to the node list it was chained on (the destructor is not told
 * which), so releasing it is left to __clean_type_info_names_internal; nothing else is owned. */
AW_EXPORT_MEMBER(msvcrt, "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
                 "?_type_info_dtor_internal_method@type_info@@QAEXXZ", void, aw_ti_dtor_method, (void *t))
{
    (void)t;
}

AW_EXPORT_FN(msvcrt, "?_Type_info_dtor@type_info@@CAXPEAV1@@Z", "?_Type_info_dtor@type_info@@CAXPAV1@@Z", void,
             aw_ti_dtor, (void *t))
{
    (void)t;
}

AW_EXPORT_FN(msvcrt, "?_Type_info_dtor_internal@type_info@@CAXPEAV1@@Z",
             "?_Type_info_dtor_internal@type_info@@CAXPAV1@@Z", void, aw_ti_dtor_internal, (void *t))
{
    (void)t;
}

/* frees every readable name chained on the root node (not the root itself, which is static data) */
API(msvcrt, void, __clean_type_info_names_internal, (ti_node * root))
{
    if (!root)
        return;
    pthread_mutex_lock(&aw_ti_lock);
    ti_node *n = root->next;
    root->next = NULL;
    while (n) {
        ti_node *next = n->next;
        free(n->mem);
        free(n);
        n = next;
    }
    pthread_mutex_unlock(&aw_ti_lock);
}

/* ---- new handler ------------------------------------------------------------------------------ */

typedef int(AWCDECL *new_handler_fn)(size_t);
extern new_handler_fn AWCDECL __aw_msvcrt__set_new_handler(new_handler_fn fn);
extern int AWCDECL __aw_msvcrt__set_new_mode(int mode);

/* _PNH _set_new_handler(_PNH): the handler operator new calls through _callnewh; returns the old one */
AW_EXPORT_FN(msvcrt, "?_set_new_handler@@YAP6AH_K@ZP6AH0@Z@Z", "?_set_new_handler@@YAP6AHI@ZP6AHI@Z@Z",
             new_handler_fn, aw_cxx_set_new_handler, (new_handler_fn fn))
{
    return __aw_msvcrt__set_new_handler(fn);
}

/* _PNH _set_new_handler(int): the integer overload only ever clears the handler */
AW_EXPORT_FN(msvcrt, "?_set_new_handler@@YAP6AH_K@ZH@Z", "?_set_new_handler@@YAP6AHI@ZH@Z", new_handler_fn,
             aw_cxx_set_new_handler_int, (int zero))
{
    (void)zero;
    return __aw_msvcrt__set_new_handler(NULL);
}

AW_EXPORT_FN(msvcrt, "?_set_new_mode@@YAHH@Z", "?_set_new_mode@@YAHH@Z", int, aw_cxx_set_new_mode, (int mode))
{
    return __aw_msvcrt__set_new_mode(mode);
}

/* ---- exception_ptr ---------------------------------------------------------------------------- */
/* msvcr110 exports the __ExceptionPtr* functions itself: cxx_exception_ptr.c, whose code they are,
 * exports them under msvcrt as well as under msvcp140. */

/* ---- CRT exception plumbing ------------------------------------------------------------------- */

extern int AWCDECL __aw_msvcrt__XcptFilter(DWORD code, void *info);
extern void *WINAPI __aw_kernel32_SetUnhandledExceptionFilter(void *filter);
extern int WINAPI __aw_kernel32_UnhandledExceptionFilter(void *ep);
extern BOOL WINAPI __aw_kernel32_TerminateProcess(HANDLE h, UINT code);

/* __CppXcptFilter(code, ep): a C++ exception (0xE06D7363) goes through _XcptFilter, any other code is
 * not the C++ runtime's to answer (EXCEPTION_CONTINUE_SEARCH) */
API(msvcrt, int, __CppXcptFilter, (DWORD code, void *ep))
{
    if (code == 0xE06D7363u)
        return __aw_msvcrt__XcptFilter(code, ep);
    return 0;
}

/* the CRT's last resort: no program filter any more, then the default handling of the exception */
API(msvcrt, int, __crtUnhandledException, (void *ep))
{
    __aw_kernel32_SetUnhandledExceptionFilter(NULL);
    return __aw_kernel32_UnhandledExceptionFilter(ep);
}

API(msvcrt, int, __crtTerminateProcess, (UINT code))
{
    return __aw_kernel32_TerminateProcess((HANDLE)(intptr_t)-1, code);
}

API(msvcrt, void *, __crtSetUnhandledExceptionFilter, (void *filter))
{
    return __aw_kernel32_SetUnhandledExceptionFilter(filter);
}

/* no debugger is ever attached to an anywin program: nothing to tell it (the x86 library names it
 * _crt_debugger_hook) */
API(msvcrt, void, __crt_debugger_hook, (int why))
{
    (void)why;
}

API(msvcrt, void, _crt_debugger_hook, (int why))
{
    (void)why;
}

#if !AW_X86
/* __crtCaptureCurrentContext(ctx): the context of the caller, as RtlCaptureContext(ctx) called there
 * has it (Rip = return address, Rsp as after the return). The entry is the capture itself. */
__asm__(".text\n"
        ".globl aw_crt_capture_current\n"
        "aw_crt_capture_current:\n"
        "\tjmp __aw_kernel32_RtlCaptureContext\n");
void WINAPI aw_crt_capture_current(void *ctx);
AW_EXPORT_ASM(msvcrt, "__crtCaptureCurrentContext", aw_crt_capture_current);

extern void *WINAPI __aw_ntdll_RtlLookupFunctionEntry(uint64_t pc, uint64_t *imagebase, void *history);
extern void *WINAPI __aw_ntdll_RtlVirtualUnwind(uint32_t type, uint64_t imagebase, uint64_t pc, void *rf, void *ctx,
                                                 void **hdata, uint64_t *est, void *ctxptrs);

/* one RtlVirtualUnwind step of the context's function (a frame without unwind data is left as it is,
 * as the real library does) */
void WINAPI aw_crt_unwind_step(uint8_t *ctx) __attribute__((used));
void WINAPI aw_crt_unwind_step(uint8_t *ctx)
{
    uint64_t pc = *(uint64_t *)(ctx + 0xf8), base = 0, est = 0;
    void *hd = NULL;
    void *rf = __aw_ntdll_RtlLookupFunctionEntry(pc, &base, NULL);
    if (rf)
        __aw_ntdll_RtlVirtualUnwind(0, base, pc, rf, ctx, &hd, &est, NULL);
}

/* __crtCapturePreviousContext(ctx): the context of the caller's caller. The caller's context is
 * captured first (Rip and Rsp are those of the return into the caller: the capture ran inside this
 * stub), then its function is unwound once. */
__asm__(".text\n"
        ".globl aw_crt_capture_previous\n"
        "aw_crt_capture_previous:\n"
        "\tpush %rcx\n"
        "\tsub $0x20, %rsp\n"
        "\tcall __aw_kernel32_RtlCaptureContext\n"
        "\tadd $0x20, %rsp\n"
        "\tpop %rcx\n"
        "\tmov (%rsp), %rax\n"       /* return address into the caller */
        "\tmov %rax, 0xf8(%rcx)\n"   /* Rip */
        "\tlea 8(%rsp), %rax\n"      /* rsp once the return has run */
        "\tmov %rax, 0x98(%rcx)\n"   /* Rsp */
        "\tsub $0x28, %rsp\n"
        "\tcall aw_crt_unwind_step\n"
        "\tadd $0x28, %rsp\n"
        "\tret\n");
void WINAPI aw_crt_capture_previous(void *ctx);
AW_EXPORT_ASM(msvcrt, "__crtCapturePreviousContext", aw_crt_capture_previous);

/* _local_unwind(frame, target): RtlUnwind(frame, target, NULL, NULL); entered by a jump so that the
 * context RtlUnwind captures is the caller's */
__asm__(".text\n"
        ".globl aw_local_unwind\n"
        "aw_local_unwind:\n"
        "\txor %r8d, %r8d\n"
        "\txor %r9d, %r9d\n"
        "\tjmp __aw_ntdll_RtlUnwind\n");
void WINAPI aw_local_unwind(void *frame, void *target);
AW_EXPORT_ASM(msvcrt, "_local_unwind", aw_local_unwind);
#endif
