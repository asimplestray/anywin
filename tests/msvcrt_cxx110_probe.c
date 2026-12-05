/* Probe for the msvcr110 C++ runtime entry points of runtime/msvcrt_cxx110.c: the std::exception
 * family (constructors, copy, assignment, destructor, what, the vtables), std::bad_cast, the
 * type_info members on a hand-built object, the C++ _set_new_handler, the exception_ptr helpers,
 * __CppXcptFilter, __crtSetUnhandledExceptionFilter / __crtUnhandledException and the context
 * captures. Objects are laid out by hand (MSVC x64 layout, no CRT); built with clang for the mingw
 * target, tests/msvcrt_cxx110.sh makes the msvcr110 import library from the IMP declarations.
 * Prints name=ok|FAIL and failures=N. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
static int str_eq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

#define IMP(ret, name, args, mangled) __declspec(dllimport) ret name args __asm__(mangled)

IMP(void *, ex_ctor0, (void *), "??0exception@std@@QEAA@XZ");
IMP(void *, ex_ctor_str, (void *, const char *const *), "??0exception@std@@QEAA@AEBQEBD@Z");
IMP(void *, ex_ctor_nc, (void *, const char *const *, int), "??0exception@std@@QEAA@AEBQEBDH@Z");
IMP(void *, ex_copy, (void *, const void *), "??0exception@std@@QEAA@AEBV01@@Z");
IMP(void, ex_dtor, (void *), "??1exception@std@@UEAA@XZ");
IMP(const char *, ex_what, (const void *), "?what@exception@std@@UEBAPEBDXZ");
IMP(void *, ex_assign, (void *, const void *), "??4exception@std@@QEAAAEAV01@AEBV01@@Z");
IMP(void *, bc_ctor, (void *, const char *), "??0bad_cast@std@@QEAA@PEBD@Z");
IMP(void *, bc_ctor_def, (void *), "??_Fbad_cast@std@@QEAAXXZ");
IMP(void *, bc_copy, (void *, const void *), "??0bad_cast@std@@QEAA@AEBV01@@Z");
IMP(void, bc_dtor, (void *), "??1bad_cast@std@@UEAA@XZ");

IMP(unsigned char, ti_eq, (const void *, const void *), "??8type_info@@QEBA_NAEBV0@@Z");
IMP(unsigned char, ti_ne, (const void *, const void *), "??9type_info@@QEBA_NAEBV0@@Z");
IMP(unsigned char, ti_before, (const void *, const void *), "?before@type_info@@QEBA_NAEBV1@@Z");
IMP(const char *, ti_raw, (const void *), "?raw_name@type_info@@QEBAPEBDXZ");
IMP(const char *, ti_name, (const void *, void *), "?name@type_info@@QEBAPEBDPEAU__type_info_node@@@Z");
IMP(const char *, ti_name_int, (const void *, void *),
    "?_name_internal_method@type_info@@QEBAPEBDPEAU__type_info_node@@@Z");
IMP(void, ti_dtor_int, (void *), "?_type_info_dtor_internal_method@type_info@@QEAAXXZ");
IMP(void, ti_clean, (void *), "__clean_type_info_names_internal");

typedef int(__cdecl *nh_t)(size_t);
IMP(nh_t, set_nh, (nh_t), "?_set_new_handler@@YAP6AH_K@ZP6AH0@Z@Z");
IMP(nh_t, set_nh_int, (int), "?_set_new_handler@@YAP6AH_K@ZH@Z");
IMP(int, callnewh, (size_t), "_callnewh");

IMP(void, xp_create, (void *), "?__ExceptionPtrCreate@@YAXPEAX@Z");
IMP(void, xp_destroy, (void *), "?__ExceptionPtrDestroy@@YAXPEAX@Z");
IMP(void, xp_copy, (void *, const void *), "?__ExceptionPtrCopy@@YAXPEAXPEBX@Z");
IMP(void, xp_assign, (void *, const void *), "?__ExceptionPtrAssign@@YAXPEAXPEBX@Z");
IMP(unsigned char, xp_bool, (const void *), "?__ExceptionPtrToBool@@YA_NPEBX@Z");
IMP(unsigned char, xp_cmp, (const void *, const void *), "?__ExceptionPtrCompare@@YA_NPEBX0@Z");
IMP(void, xp_current, (void *), "?__ExceptionPtrCurrentException@@YAXPEAX@Z");
IMP(void, xp_rethrow, (const void *), "?__ExceptionPtrRethrow@@YAXPEBX@Z");
IMP(void, xp_copy_exc, (void *, const void *, const void *), "?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z");

IMP(int, cpp_xcpt_filter, (DWORD, void *), "__CppXcptFilter");
IMP(int, crt_unhandled, (void *), "__crtUnhandledException");
IMP(void *, crt_set_uef, (void *), "__crtSetUnhandledExceptionFilter");
IMP(int, crt_terminate, (UINT), "__crtTerminateProcess");
IMP(void, crt_dbg_hook, (int), "__crt_debugger_hook");
IMP(void, crt_cap_cur, (void *), "__crtCaptureCurrentContext");
IMP(void, crt_cap_prev, (void *), "__crtCapturePreviousContext");
IMP(void, local_unwind, (void *, void *), "_local_unwind");

static int failures;
static void check(const char *name, int ok)
{
    char b[160];
    int n = 0;
    while (name[n] && n < 120) { b[n] = name[n]; n++; }
    b[n++] = '=';
    b[n++] = ok ? 'o' : 'F';
    b[n++] = ok ? 'k' : 'A';
    if (!ok) { b[n++] = 'I'; b[n++] = 'L'; failures++; }
    b[n++] = '\n';
    DWORD w;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n, &w, NULL);
}

typedef struct { void **vt; const char *what; unsigned char do_free; } exc_t;
static void **vtof(const void *e) { return ((const exc_t *)e)->vt; }
static const char *vwhat(void *e) { return ((const char *(__cdecl *)(void *))vtof(e)[1])(e); }
static void vdtor(void *e, unsigned flags) { ((void *(__cdecl *)(void *, unsigned))vtof(e)[0])(e, flags); }

/* the type_info objects of the VS2012 layout: vptr, cached name, decorated name */
typedef struct { void *vptr; const char *data; char d_name[24]; } tinfo_t;
typedef struct tnode { void *mem; struct tnode *next; } tnode;

static int nh_calls;
static int __cdecl nh1(size_t n) { nh_calls += (int)n; return 1; }
static int __cdecl nh2(size_t n) { (void)n; return 0; }

static LONG WINAPI uef1(EXCEPTION_POINTERS *p) { (void)p; return EXCEPTION_CONTINUE_SEARCH; }
static LONG WINAPI uef2(EXCEPTION_POINTERS *p) { (void)p; return EXCEPTION_CONTINUE_SEARCH; }

static void test_exception(void)
{
    exc_t a, b, c;
    memset(&a, 0xAA, sizeof a); /* a stale padding must not be read as do_free */
    ex_ctor0(&a);
    check("exc_default_what", str_eq(ex_what(&a), "Unknown exception"));
    check("exc_vptr_set", a.vt != NULL && a.what == NULL && !a.do_free);
    check("exc_vt_what", str_eq(vwhat(&a), "Unknown exception"));
    ex_dtor(&a);

    const char *msg = "boom";
    memset(&a, 0xAA, sizeof a);
    ex_ctor_str(&a, &msg);
    check("exc_str_copied", a.what != msg && str_eq(ex_what(&a), "boom") && a.do_free == 1);
    memset(&b, 0xAA, sizeof b);
    ex_copy(&b, &a);
    check("exc_copy_owns_own_copy", b.what != a.what && str_eq(ex_what(&b), "boom") && b.do_free == 1);
    check("exc_copy_same_vtable", b.vt == a.vt);
    ex_dtor(&a);
    check("exc_dtor_clears", a.what == NULL && a.do_free == 0);
    check("exc_copy_survives_source", str_eq(vwhat(&b), "boom"));
    vdtor(&b, 0); /* scalar deleting destructor without delete */
    check("exc_vt_dtor_clears", b.what == NULL);

    memset(&a, 0xAA, sizeof a);
    ex_ctor_nc(&a, &msg, 0);
    check("exc_nocopy_keeps_pointer", a.what == msg && a.do_free == 0);
    memset(&b, 0xAA, sizeof b);
    ex_copy(&b, &a);
    check("exc_copy_of_nocopy_shares", b.what == msg && b.do_free == 0);

    memset(&c, 0xAA, sizeof c);
    const char *msg2 = "other";
    ex_ctor_str(&c, &msg2);
    ex_assign(&c, &b); /* c owned a copy of "other": released; b shares msg */
    check("exc_assign_shares", c.what == msg && c.do_free == 0);
    ex_dtor(&c);
    ex_ctor_str(&c, &msg2);
    ex_assign(&b, &c); /* source owns: copied */
    check("exc_assign_copies", b.what != c.what && str_eq(b.what, "other") && b.do_free == 1);
    ex_assign(&b, &b);
    check("exc_assign_self", str_eq(b.what, "other"));
    ex_dtor(&b);
    ex_dtor(&c);
}

static void test_bad_cast(void)
{
    exc_t e, a, b;
    ex_ctor0(&e);
    memset(&a, 0xAA, sizeof a);
    bc_ctor(&a, "Bad dynamic_cast!");
    check("bc_what", str_eq(ex_what(&a), "Bad dynamic_cast!") && a.do_free == 1);
    check("bc_vt_what", str_eq(vwhat(&a), "Bad dynamic_cast!"));
    check("bc_own_vtable", a.vt != e.vt && a.vt[1] != NULL);
    memset(&b, 0xAA, sizeof b);
    bc_copy(&b, &a);
    check("bc_copy", b.vt == a.vt && b.what != a.what && str_eq(vwhat(&b), "Bad dynamic_cast!"));
    bc_dtor(&a);
    check("bc_dtor", a.what == NULL && str_eq(vwhat(&b), "Bad dynamic_cast!"));
    vdtor(&b, 0);
    check("bc_vt_dtor", b.what == NULL);
    bc_ctor_def(&a);
    check("bc_default_message", str_eq(vwhat(&a), "bad cast"));
    bc_dtor(&a);
    ex_dtor(&e);
}

static void ti_make(tinfo_t *t, const char *dec)
{
    int i = 0;
    memset(t, 0, sizeof *t);
    while (dec[i]) { t->d_name[i] = dec[i]; i++; }
}

static void test_type_info(void)
{
    tinfo_t foo, foo2, bar;
    tnode root = {0, 0};
    ti_make(&foo, ".?AVfoo@@");
    ti_make(&foo2, ".?AVfoo@@");
    ti_make(&bar, ".?AUbar@ns@@");
    check("ti_equal", ti_eq(&foo, &foo2) == 1 && ti_eq(&foo, &foo) == 1);
    check("ti_equal_diff", ti_eq(&foo, &bar) == 0);
    check("ti_not_equal", ti_ne(&foo, &bar) == 1 && ti_ne(&foo, &foo2) == 0);
    foo2.d_name[0] = ','; /* only the text behind the first character counts */
    check("ti_skips_leading_dot", ti_eq(&foo, &foo2) == 1);
    foo2.d_name[0] = '.';
    check("ti_before", ti_before(&foo, &bar) != ti_before(&bar, &foo) && !ti_before(&foo, &foo2));
    check("ti_raw_name", ti_raw(&foo) == foo.d_name && str_eq(ti_raw(&foo), ".?AVfoo@@"));

    const char *n = ti_name_int(&foo, &root);
    check("ti_name_foo", n && str_eq(n, "class foo"));
    check("ti_name_cached", foo.data == n && ti_name_int(&foo, &root) == n && ti_name(&foo, &root) == n);
    check("ti_name_chained", root.next != NULL && root.next->mem == n);
    const char *nb = ti_name(&bar, &root);
    check("ti_name_bar", nb && str_eq(nb, "struct ns::bar"));
    check("ti_name_two_nodes", root.next && root.next->next);
    ti_dtor_int(&foo);
    ti_clean(&root);
    check("ti_clean_empties_list", root.next == NULL);
    /* the objects are left with their stale cache, as with the real library; a fresh one recomputes */
    tinfo_t baz;
    ti_make(&baz, ".?AVbaz@@");
    check("ti_name_after_clean", str_eq(ti_name(&baz, &root), "class baz") && root.next != NULL);
    ti_clean(&root);
}

static void test_new_handler(void)
{
    nh_t old = set_nh(nh1);
    check("nh_initial_null", old == NULL);
    check("nh_callnewh_uses_it", callnewh(5) == 1 && nh_calls == 5);
    old = set_nh(nh2);
    check("nh_returns_previous", old == nh1);
    check("nh_callnewh_gives_up", callnewh(1) == 0);
    old = set_nh_int(0);
    check("nh_int_clears", old == nh2 && callnewh(1) == 0);
    old = set_nh(NULL);
    check("nh_cleared", old == NULL);
}

typedef struct { void *blk, *spare; } xp_t;

static void test_exception_ptr(void)
{
    xp_t a, b, c;
    memset(&a, 0xAA, sizeof a);
    xp_create(&a);
    check("xp_create_null", xp_bool(&a) == 0);
    memset(&b, 0xAA, sizeof b);
    xp_copy(&b, &a);
    xp_create(&c);
    check("xp_copy_null", xp_bool(&b) == 0 && xp_cmp(&a, &b) == 1);
    xp_assign(&c, &b);
    check("xp_assign_null", xp_bool(&c) == 0);
    xp_current(&a); /* outside a catch block there is no current exception */
    check("xp_current_none", xp_bool(&a) == 0);
    xp_destroy(&a);
    xp_destroy(&b);
    xp_destroy(&c);
}

static __attribute__((noinline)) int in_cap_cur(CONTEXT *c)
{
    crt_cap_cur(c);
    return 1;
}
static __attribute__((noinline)) int in_cap_prev(CONTEXT *c)
{
    crt_cap_prev(c);
    return 2;
}
static __attribute__((noinline)) int outer_cap_prev(CONTEXT *c)
{
    volatile int r = in_cap_prev(c);
    return r + 1;
}

static void test_crt_plumbing(void)
{
    check("cppxcpt_other_code", cpp_xcpt_filter(0xC0000005u, NULL) == EXCEPTION_CONTINUE_SEARCH);
    EXCEPTION_RECORD rec;
    CONTEXT ctx0;
    EXCEPTION_POINTERS ep;
    memset(&rec, 0, sizeof rec);
    rec.ExceptionCode = 0xE06D7363u;
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx0;
    check("cppxcpt_cxx_code", cpp_xcpt_filter(0xE06D7363u, &ep) == EXCEPTION_CONTINUE_SEARCH);

    void *old = crt_set_uef((void *)uef1);
    check("crt_uef_initial", old == NULL);
    old = crt_set_uef((void *)uef2);
    check("crt_uef_returns_previous", old == (void *)uef1);
    old = SetUnhandledExceptionFilter(uef1);
    check("crt_uef_same_slot_as_kernel32", old == (void *)uef2);
    rec.ExceptionCode = 0xC0000094u;
    int r = crt_unhandled(&ep);
    check("crt_unhandled_executes_handler", r == EXCEPTION_EXECUTE_HANDLER);
    check("crt_unhandled_drops_filter", SetUnhandledExceptionFilter(NULL) == NULL);
    crt_dbg_hook(0);
    check("crt_debugger_hook", 1);
    void *volatile imp1 = (void *)crt_terminate, *volatile imp2 = (void *)local_unwind;
    check("crt_terminate_local_unwind_resolved", imp1 != NULL && imp2 != NULL);

    static CONTEXT __attribute__((aligned(16))) c;
    volatile char local;
    memset(&c, 0, sizeof c);
    in_cap_cur(&c);
    check("cap_cur_rip_in_caller", c.Rip - (ULONG_PTR)in_cap_cur < 0x80 && c.Rip != 0);
    check("cap_cur_rsp_sane", c.Rsp - (ULONG_PTR)&local + 0x4000 < 0x8000);
    memset(&c, 0, sizeof c);
    outer_cap_prev(&c);
    check("cap_prev_rip_in_outer", c.Rip - (ULONG_PTR)outer_cap_prev < 0x80 && c.Rip != 0);
    check("cap_prev_rsp_sane", c.Rsp - (ULONG_PTR)&local + 0x4000 < 0x8000);
}

void entry(void)
{
    test_exception();
    test_bad_cast();
    test_type_info();
    test_new_handler();
    test_exception_ptr();
    test_crt_plumbing();
    char b[32] = "failures=";
    int n = 9, f = failures;
    if (f >= 10) b[n++] = '0' + f / 10;
    b[n++] = '0' + f % 10;
    b[n++] = '\n';
    DWORD w;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n, &w, NULL);
    ExitProcess(failures ? 1 : 0);
}
