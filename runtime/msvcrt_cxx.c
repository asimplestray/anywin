/* C++ runtime entry points of msvcrt.dll / vcruntime140 that compiled MSVC code imports directly
 * (namespace msvcrt): std::type_info support, the classic std::exception, ::terminate, and
 * operator new / delete. x64 and x86: each export has both decorated names (MN in msvcp.h); on x86
 * the members are __thiscall and everything else __cdecl, std::exception is 12 bytes and size_t is
 * `I` in the names.
 *
 * type_info follows vcruntime's __std_type_info_data layout { _UndecoratedName, _DecoratedName[] }:
 * the readable name is produced on first use by __unDName (msvcrt_undname.c) and cached in the
 * object, the cache block being chained on the root node the caller passes. msvcrt.dll's older
 * type_info has the same first two fields.
 *
 * std::exception is the msvcrt.dll class { vptr, what, do_free }, with a private vtable for the
 * objects these entry points build. operator new loops
 * through the new handler (_callnewh) like MSVC and throws std::bad_alloc (msvcp_exc.c) when no
 * handler is set or it gives up. */
#include "msvcp.h"
#include <errno.h>
#include <pthread.h>

extern char *aw_undname(const char *name, unsigned flags); /* msvcrt_undname.c, malloc'd */
extern int AWCDECL __aw_msvcrt__callnewh(size_t size);
extern void AWCDECL __aw_msvcrt_terminate(void);

/* ---- type_info ----------------------------------------------------------------------------- */

typedef struct {
    const char *undecorated;
    char decorated[1]; /* ".?AVname@@" */
} std_type_info_data;

typedef struct type_info_node {
    void *mem;
    struct type_info_node *next;
} type_info_node;

API(msvcrt, int, __std_type_info_compare, (const std_type_info_data *a, const std_type_info_data *b))
{
    if (a == b)
        return 0;
    return strcmp(a->decorated + 1, b->decorated + 1);
}

/* also taken by __clean_type_info_names_internal (msvcrt_cxx110.c) */
pthread_mutex_t aw_ti_lock = PTHREAD_MUTEX_INITIALIZER;
#define ti_lock aw_ti_lock

/* type_info::name(): "class Foo" for ".?AVFoo@@". Cached in the object; when the name cannot be
 * undecorated the decorated text (without the leading '.') is the name. */
API(msvcrt, const char *, __std_type_info_name, (std_type_info_data * d, type_info_node *root))
{
    const char *cached = __atomic_load_n(&d->undecorated, __ATOMIC_ACQUIRE);
    if (cached)
        return cached;
    pthread_mutex_lock(&ti_lock);
    cached = d->undecorated;
    if (!cached) {
        char *n = aw_undname(d->decorated + 1, 0x2800); /* UNDNAME_32_BIT_DECODE | UNDNAME_NO_ARGUMENTS */
        if (!n)
            n = strdup(d->decorated + 1);
        if (n) {
            size_t l = strlen(n);
            while (l && n[l - 1] == ' ')
                n[--l] = 0;
            type_info_node *node = malloc(sizeof *node);
            if (node) {
                node->mem = n;
                if (root) {
                    node->next = root->next;
                    root->next = node;
                } else {
                    node->next = NULL; /* no list to chain on: released with the process */
                }
            }
            __atomic_store_n(&d->undecorated, n, __ATOMIC_RELEASE);
            cached = n;
        }
    }
    pthread_mutex_unlock(&ti_lock);
    return cached;
}

/* msvcrt.dll's type_info destructor. The cached name belongs to the list it was chained on, so
 * nothing is released here. */
AW_EXPORT_MEMBER(msvcrt, "??1type_info@@UEAA@XZ", "??1type_info@@UAE@XZ", void, aw_type_info_dtor, (void *self))
{
    (void)self;
}

/* ---- std::exception ------------------------------------------------------------------------ */

typedef struct {
    void *const *vt;
    const char *what;
    unsigned char do_free; /* a bool in the MSVC class (a program that treats it as an int reads the
                            * padding too, so the padding is cleared by the constructors) */
    unsigned char pad[3];
} std_exc;
_Static_assert(sizeof(std_exc) == (AW_X86 ? 12 : 24), "std::exception layout");

static void exc_destroy(std_exc *e)
{
    if (e->do_free && e->what)
        free((void *)e->what);
    e->what = NULL;
    e->do_free = 0;
    memset(e->pad, 0, sizeof e->pad);
}

static void *exc_vt[2];

static void exc_set(std_exc *e, const char *what, int copy)
{
    e->vt = exc_vt;
    e->do_free = 0;
    memset(e->pad, 0, sizeof e->pad);
    e->what = what;
    if (copy && what) {
        char *s = strdup(what);
        if (s) {
            e->what = s;
            e->do_free = 1;
        }
    }
}

void aw_std_exception_init(void *e, const char *what, int copy)
{
    exc_set(e, what, copy);
}

void aw_std_exception_destroy(void *e)
{
    exc_destroy(e);
}

/* exception::exception(const char *const &what, int no_copy): a non-zero flag keeps the pointer */
AW_EXPORT_MEMBER(msvcrt, "??0exception@@QEAA@AEBQEBDH@Z",
                 "??0exception@@QAE@ABQBDH@Z",
                 std_exc *, aw_exception_ctor, (std_exc * e, const char *const *what, int no_copy))
{
    exc_set(e, what ? *what : NULL, !no_copy);
    return e;
}

AW_EXPORT_MEMBER(msvcrt, "??0exception@@QEAA@AEBV0@@Z",
                 "??0exception@@QAE@ABV0@@Z",
                 std_exc *, aw_exception_copy, (std_exc * e, const std_exc *from))
{
    exc_set(e, from->what, from->do_free);
    return e;
}

AW_EXPORT_MEMBER(msvcrt, "??1exception@@UEAA@XZ",
                 "??1exception@@UAE@XZ",
                 void, aw_exception_dtor, (std_exc * e))
{
    exc_destroy(e);
}

AW_EXPORT_MEMBER(msvcrt, "?what@exception@@UEBAPEBDXZ",
                 "?what@exception@@UBEPBDXZ",
                 const char *, aw_exception_what, (const std_exc *e))
{
    return e->what ? e->what : "Unknown exception";
}

/* scalar deleting destructor (vtable slot 0) */
static void *AW_THISCALL exc_scalar_dtor(std_exc *e, unsigned flags)
{
    exc_destroy(e);
    if (flags & 1)
        free(e);
    return e;
}

__attribute__((constructor)) static void exc_vt_init(void)
{
    exc_vt[0] = (void *)exc_scalar_dtor;
    exc_vt[1] = (void *)aw_exception_what;
}

/* ---- terminate ----------------------------------------------------------------------------- */

AW_EXPORT_FN(msvcrt, "?terminate@@YAXXZ", "?terminate@@YAXXZ", void, aw_cxx_terminate, (void))
{
    __aw_msvcrt_terminate();
}

/* ---- operator new / delete ------------------------------------------------------------------ */

/* operator new loops through the new handler (_callnewh) like MSVC; when there is none, or it gives
 * up, std::bad_alloc is thrown by the shared thrower of msvcp_exc.c (raised from the entry stub, so
 * the SEH walk starts in the caller's frame) */
static void *new_impl(size_t n)
{
    for (;;) {
        void *p = malloc(n ? n : 1);
        if (p)
            return p;
        if (!__aw_msvcrt__callnewh(n)) {
            msvcp_throw_later(MX_BAD_ALLOC, "bad allocation", 0);
            return NULL;
        }
    }
}

/* void *operator new(size_t) and operator new[](size_t) */
AW_EXPORT_FN_THROWING(msvcrt, "??2@YAPEAX_K@Z", "??2@YAPAXI@Z", void *, aw_op_new, (size_t n))
{
    return new_impl(n);
}

AW_EXPORT_FN_THROWING(msvcrt, "??_U@YAPEAX_K@Z", "??_U@YAPAXI@Z", void *, aw_op_new_array, (size_t n))
{
    return new_impl(n);
}

/* void operator delete(void *) and operator delete[](void *) */
AW_EXPORT_FN(msvcrt, "??3@YAXPEAX@Z", "??3@YAXPAX@Z", void, aw_op_delete, (void *p))
{
    free(p);
}

AW_EXPORT_FN(msvcrt, "??_V@YAXPEAX@Z", "??_V@YAXPAX@Z", void, aw_op_delete_array, (void *p))
{
    free(p);
}

/* the sized forms MSVC 2015+ emits for deleting destructors: the size is not needed by malloc */
AW_EXPORT_FN(msvcrt, "??3@YAXPEAX_K@Z", "??3@YAXPAXI@Z", void, aw_op_delete_sized, (void *p, size_t n))
{
    (void)n;
    free(p);
}

AW_EXPORT_FN(msvcrt, "??_V@YAXPEAX_K@Z", "??_V@YAXPAXI@Z", void, aw_op_delete_array_sized, (void *p, size_t n))
{
    (void)n;
    free(p);
}
