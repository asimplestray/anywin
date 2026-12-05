// MSVC C++ exception handling, compiled by clang for the MSVC targets (x86_64-pc-windows-msvc:
// __CxxFrameHandler3 tables and catch funclets; i686-pc-windows-msvc: fs:[0] registrations and
// catch blocks run on the function's ebp) and linked without a CRT: the runtime supplies
// _CxxThrowException, the frame handler and the helpers. Each check prints "ok <n>" or
// "FAIL <n>"; the last line is "cxx_eh: <checks> checks, <fails> failures".
//   argv "noexcept"   an exception leaves a noexcept function: the terminate handler runs, then abort
//   argv "uncaught"   nothing catches: the process ends with the exception code reported
#include <stddef.h>
#include <stdint.h>

extern "C" {
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(HANDLE, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) void __stdcall RaiseException(unsigned long, unsigned long, unsigned long, const uintptr_t *);
__declspec(dllimport) const char *__stdcall GetCommandLineA(void);
__declspec(dllimport) HANDLE __stdcall CreateThread(void *, size_t, unsigned long(__stdcall *)(void *), void *,
                                                    unsigned long, unsigned long *);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(HANDLE, unsigned long);
__declspec(dllimport) int __cdecl __uncaught_exceptions(void);
typedef void(__cdecl *terminate_handler)(void);
__declspec(dllimport) terminate_handler __cdecl set_terminate(terminate_handler);
typedef void(__cdecl *se_translator)(unsigned, void *);
__declspec(dllimport) se_translator __cdecl _set_se_translator(se_translator);
__declspec(dllimport) void __cdecl abort(void);
}

// std::exception_ptr, as <exception> reaches it (msvcp140)
struct xptr {
    void *a, *b;
};
#ifdef _M_IX86
#define XPN(x64, x86) x86
#else
#define XPN(x64, x86) x64
#endif
extern "C" {
__declspec(dllimport) void xp_create(xptr *) __asm__(XPN("?__ExceptionPtrCreate@@YAXPEAX@Z", "?__ExceptionPtrCreate@@YAXPAX@Z"));
__declspec(dllimport) void xp_destroy(xptr *) __asm__(XPN("?__ExceptionPtrDestroy@@YAXPEAX@Z", "?__ExceptionPtrDestroy@@YAXPAX@Z"));
__declspec(dllimport) void xp_copy(xptr *, const xptr *) __asm__(XPN("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", "?__ExceptionPtrCopy@@YAXPAXPBX@Z"));
__declspec(dllimport) void xp_current(xptr *) __asm__(XPN("?__ExceptionPtrCurrentException@@YAXPEAX@Z", "?__ExceptionPtrCurrentException@@YAXPAX@Z"));
__declspec(dllimport) void xp_rethrow(const xptr *) __asm__(XPN("?__ExceptionPtrRethrow@@YAXPEBX@Z", "?__ExceptionPtrRethrow@@YAXPBX@Z"));
__declspec(dllimport) bool xp_to_bool(const xptr *) __asm__(XPN("?__ExceptionPtrToBool@@YA_NPEBX@Z", "?__ExceptionPtrToBool@@YA_NPBX@Z"));
}

// without a CRT: the type_info vftable (a COMDAT the CRT normally provides), the operator delete
// of the deleting destructors (never called: nothing is allocated) and atexit (globals' destructors)
extern "C" {
const void *type_info_vftable[4] __asm__("??_7type_info@@6B@") = {0, 0, 0, 0};
int __cdecl atexit(void (__cdecl *)(void)) { return 0; }
}
void operator delete(void *, size_t) noexcept {}

static int checks, fails;
static void out(const char *s)
{
    unsigned long n = 0, len = 0;
    while (s[len])
        len++;
    WriteFile(GetStdHandle((unsigned long)-11), s, len, &n, 0);
}
static void outn(long v)
{
    char b[24];
    int i = 23;
    int neg = v < 0;
    unsigned long u = neg ? -v : v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        b[--i] = '-';
    out(b + i);
}
static void check(int cond, int n)
{
    checks++;
    if (!cond)
        fails++;
    out(cond ? "ok " : "FAIL ");
    outn(n);
    out("\n");
}

static volatile int sink;
__declspec(noinline) static void opaque() { sink = sink + 1; }

// ---- objects with observable lifetimes ---------------------------------------------------------
static int ctors, dtors, copies;
struct Tracked {
    int v;
    __declspec(noinline) explicit Tracked(int x) : v(x) { ctors++; }
    __declspec(noinline) Tracked(const Tracked &o) : v(o.v) { copies++; }
    __declspec(noinline) ~Tracked() { dtors++; }
};

struct Base {
    int b;
    Base() : b(11) {}
    virtual ~Base() {}
    virtual int id() const { return 1; }
};
struct Other {
    int o[3];
    Other() { o[0] = o[1] = o[2] = 7; }
    virtual ~Other() {}
    virtual int oid() const { return 70; }
};
struct Derived : Base, Other { // Other sits at a non-zero offset
    int d;
    Derived() : d(22) {}
    int id() const override { return 2; }
    int oid() const override { return 72; }
};

struct VBase {
    int vb;
    VBase() : vb(5) {}
    virtual ~VBase() {}
};
struct Mid1 : virtual VBase {
    int m1 = 1;
};
struct Mid2 : virtual VBase {
    int m2 = 2;
};
static int vcopies;
struct Diamond : Mid1, Mid2 {
    int dd = 9;
    Diamond() {}
    Diamond(const Diamond &o) : VBase(o), Mid1(o), Mid2(o), dd(o.dd) { vcopies++; }
};

// ---- throwing helpers ---------------------------------------------------------------------------
__declspec(noinline) static void throw_int(int v) { throw v; }
__declspec(noinline) static void throw_tracked(int v)
{
    Tracked local(100); // destroyed by the unwind
    opaque();
    throw Tracked(v);
}
__declspec(noinline) static void throw_derived() { throw Derived(); }
static Derived g_derived;
__declspec(noinline) static void throw_derived_ptr() { throw &g_derived; }
__declspec(noinline) static void throw_cstr() { throw "const text"; }
__declspec(noinline) static void throw_diamond() { throw Diamond(); }

static int order[8], norder;
struct Order {
    int id;
    explicit Order(int i) : id(i) {}
    ~Order() { order[norder++] = id; }
};
__declspec(noinline) static void depth3() { Order o(3); opaque(); throw_int(33); }
__declspec(noinline) static void depth2() { Order o(2); opaque(); depth3(); opaque(); }
__declspec(noinline) static void depth1() { Order o(1); opaque(); depth2(); opaque(); }

__declspec(noinline) static int recurse(int n)
{
    Tracked t(n);
    if (!n)
        throw_int(4242);
    return recurse(n - 1) + t.v;
}

static int uncaught_seen = -1;
struct UncaughtProbe {
    ~UncaughtProbe() { uncaught_seen = __uncaught_exceptions(); }
};
__declspec(noinline) static void throw_with_probe()
{
    UncaughtProbe p;
    opaque();
    throw_int(1);
}

// a destructor that handles an exception of its own while an unwind is running
static int dtor_inner_caught;
struct DtorCatches {
    ~DtorCatches()
    {
        try {
            throw_int(77);
        } catch (int v) {
            dtor_inner_caught = v;
        }
    }
};
__declspec(noinline) static void throw_through_dtor_catches()
{
    DtorCatches d;
    opaque();
    throw_int(78);
}

// ---- tests ---------------------------------------------------------------------------------------
static void t_basic()
{
    int got = 0;
    try {
        throw_int(5);
    } catch (int v) {
        got = v;
    }
    check(got == 5, 1);

    got = 0;
    try {
        throw_int(6);
    } catch (long) {
        got = -1;
    } catch (int v) {
        got = v;
    }
    check(got == 6, 2);
}

static void t_objects()
{
    ctors = dtors = copies = 0;
    int got = 0;
    try {
        throw_tracked(9);
    } catch (Tracked t) { // by value: a copy
        got = t.v;
    }
    check(got == 9, 3);
    check(ctors == 2 && copies >= 1 && dtors == ctors + copies, 4);

    ctors = dtors = copies = 0;
    got = 0;
    try {
        throw_tracked(10);
    } catch (const Tracked &t) { // by reference: no copy
        got = t.v;
        check(dtors == 1, 5); // the local of throw_tracked, before the catch block
    }
    check(got == 10 && copies == 0 && dtors == 2, 6);
}

static void t_hierarchy()
{
    int id = 0, oid = 0, b = 0;
    try {
        throw_derived();
    } catch (const Base &e) {
        id = e.id();
        b = e.b;
    }
    check(id == 2 && b == 11, 7);
    try {
        throw_derived();
    } catch (Other &e) { // a base at a non-zero offset
        oid = e.oid();
        check(e.o[2] == 7, 8);
    }
    check(oid == 72, 9);
    const void *p = 0;
    try {
        throw_derived_ptr();
    } catch (Other *e) {
        p = e;
    }
    check(p == static_cast<Other *>(&g_derived), 10);
    int which = 0;
    try {
        throw_cstr();
    } catch (char *) {
        which = 1;
    } catch (const char *s) {
        which = s[0] == 'c' ? 2 : 3;
    }
    check(which == 2, 11);
    vcopies = 0;
    int dd = 0, vb = 0;
    try {
        throw_diamond();
    } catch (Diamond d) { // copy constructor of a class with a virtual base
        dd = d.dd;
        vb = d.vb;
    }
    check(dd == 9 && vb == 5 && vcopies >= 1, 12);
    vb = 0;
    try {
        throw_diamond();
    } catch (VBase &v) { // a virtual base: located through the vbtable
        vb = v.vb;
    }
    check(vb == 5, 13);
}

static void t_unwind()
{
    norder = 0;
    int got = 0;
    try {
        depth1();
    } catch (int v) {
        got = v;
    }
    check(got == 33 && norder == 3 && order[0] == 3 && order[1] == 2 && order[2] == 1, 14);
    ctors = dtors = copies = 0;
    got = 0;
    try {
        recurse(200);
    } catch (int v) {
        got = v;
    }
    check(got == 4242 && ctors == 201 && dtors == 201, 15);
}

static void t_catch_all()
{
    int got = 0;
    try {
        throw_derived();
    } catch (int) {
        got = 1;
    } catch (...) {
        got = 2;
    }
    check(got == 2, 16);
}

static void t_rethrow()
{
    ctors = dtors = copies = 0;
    int inner = 0, outer = 0;
    try {
        try {
            throw_tracked(40);
        } catch (Tracked &t) {
            inner = t.v;
            throw; // the same object goes on
        }
    } catch (Tracked &t) {
        outer = t.v;
        check(dtors == 1, 17); // only the local: the thrown object is alive
    }
    check(inner == 40 && outer == 40 && dtors == 2 && copies == 0, 18);

    // a new exception from a catch block: the first object is destroyed, the new one caught outside
    ctors = dtors = copies = 0;
    int got = 0;
    try {
        try {
            throw_tracked(50);
        } catch (Tracked &) {
            throw_int(51);
        }
    } catch (int v) {
        got = v;
    }
    check(got == 51 && dtors == 2, 19);

    // try/catch inside a catch block
    got = 0;
    int first = 0;
    try {
        throw_int(60);
    } catch (int v) {
        first = v;
        try {
            throw_int(61);
        } catch (int w) {
            got = w;
        }
        check(first == 60, 20);
    }
    check(got == 61 && first == 60, 21);

    // rethrow caught inside the same catch block, then the outer catch goes on with the object
    ctors = dtors = copies = 0;
    int v1 = 0, v2 = 0;
    try {
        throw_tracked(70);
    } catch (Tracked &t) {
        try {
            throw;
        } catch (Tracked &u) {
            v1 = u.v;
        }
        v2 = t.v; // still alive
        check(dtors == 1, 22);
    }
    check(v1 == 70 && v2 == 70 && dtors == 2, 23);
}

static void t_uncaught()
{
    uncaught_seen = -1;
    try {
        throw_with_probe();
    } catch (int) {
    }
    check(uncaught_seen == 1, 24);
    check(__uncaught_exceptions() == 0, 25);
    dtor_inner_caught = 0;
    int got = 0;
    try {
        throw_through_dtor_catches();
    } catch (int v) {
        got = v;
    }
    check(got == 78 && dtor_inner_caught == 77, 26);
}

// a structured exception passes catch clauses (/EHs) and is not a C++ exception
static void t_seh()
{
    int got = 0;
    try {
        try {
            RaiseException(0xE0001234u, 0, 0, 0);
        } catch (int) {
            got = -1;
        }
    } catch (int) {
        got = -2;
    }
    (void)got;
}

struct Translated {
    unsigned code;
};
static void __cdecl translator(unsigned code, void *)
{
    throw Translated{code};
}
static void t_translator()
{
    se_translator old = _set_se_translator(translator);
    unsigned got = 0;
    try {
        RaiseException(0xE0004321u, 0, 0, 0);
    } catch (const Translated &t) {
        got = t.code;
    }
    _set_se_translator(old);
    check(got == 0xE0004321u, 27);
}

static unsigned long __stdcall thread_main(void *arg)
{
    int got = 0;
    try {
        throw_int(*(int *)arg);
    } catch (int v) {
        got = v;
    }
    return (unsigned long)got;
}
static int thread_result;
static unsigned long __stdcall thread_entry(void *arg)
{
    thread_result = (int)thread_main(arg);
    return 0;
}
static void t_thread()
{
    static int v = 99;
    HANDLE h = CreateThread(0, 0, thread_entry, &v, 0, 0);
    WaitForSingleObject(h, 0xffffffff);
    check(thread_result == 99, 28);
}

static xptr thread_xp;
static unsigned long __stdcall thread_capture(void *)
{
    try {
        throw_tracked(88);
    } catch (...) {
        xp_current(&thread_xp);
    }
    return 0;
}
static void t_exception_ptr()
{
    xptr p, q;
    xp_create(&p);
    xp_current(&p);
    check(!xp_to_bool(&p), 29); // no exception being handled
    ctors = dtors = copies = 0;
    try {
        throw_tracked(80);
    } catch (Tracked &) {
        xp_current(&p);
    }
    check(xp_to_bool(&p), 30);
    xp_copy(&q, &p);
    int got = 0, again = 0;
    try {
        xp_rethrow(&q);
    } catch (const Tracked &t) {
        got = t.v;
    }
    try {
        xp_rethrow(&p);
    } catch (Tracked &t) {
        again = t.v;
    }
    check(got == 80 && again == 80, 31);
    xp_destroy(&q);
    xp_destroy(&p);
    check(ctors + copies == dtors, 32); // every copy the exception_ptr made is gone
    // captured in a thread, rethrown here (what std::future does)
    xp_create(&thread_xp);
    HANDLE h = CreateThread(0, 0, thread_capture, 0, 0, 0);
    WaitForSingleObject(h, 0xffffffff);
    got = 0;
    try {
        xp_rethrow(&thread_xp);
    } catch (Tracked &t) {
        got = t.v;
    }
    xp_destroy(&thread_xp);
    check(got == 88, 33);
}

// the library's exceptions are caught by their names: these declarations give the same type
// descriptors (".?AVbad_cast@std@@") as <typeinfo>
namespace std {
class bad_cast {
  public:
    virtual ~bad_cast();
};
class bad_typeid {
  public:
    virtual ~bad_typeid();
};
} // namespace std
struct Poly {
    virtual ~Poly() {}
};
struct PolyA : Poly {};
struct PolyB : Poly {};
static PolyA poly_a;
static PolyB poly_b;
__declspec(noinline) static Poly *make_poly(int b) { return b ? (Poly *)&poly_b : (Poly *)&poly_a; }
static void t_rtti_throws()
{
    int got = 0;
    try {
        PolyB &r = dynamic_cast<PolyB &>(*make_poly(0));
        (void)r;
    } catch (std::bad_cast &) {
        got = 1;
    } catch (...) {
        got = 2;
    }
    check(got == 1, 34);
    got = 0;
    Poly *volatile np = 0;
    try {
        const void *volatile n = &typeid(*np);
        (void)n;
    } catch (std::bad_typeid &) {
        got = 1;
    } catch (...) {
        got = 2;
    }
    check(got == 1, 35);
}

static void __cdecl on_terminate()
{
    out("terminate handler\n");
    ExitProcess(42);
}
__declspec(noinline) static void leaves_noexcept() noexcept { throw_int(3); }

static int has_arg(const char *name)
{
    const char *c = GetCommandLineA();
    for (; *c; c++) {
        const char *a = c, *b = name;
        while (*b && *a == *b)
            a++, b++;
        if (!*b)
            return 1;
    }
    return 0;
}

extern "C" int entry()
{
    if (has_arg("noexcept")) {
        set_terminate(on_terminate);
        // through a pointer that may throw, or the try below would be optimized away: the
        // terminate cleanup clang puts in a noexcept function runs when the stack unwinds
        void (*volatile fp)() = leaves_noexcept;
        try {
            fp();
        } catch (...) {
        }
        out("not terminated\n");
        ExitProcess(1);
    }
    if (has_arg("uncaught")) {
        throw_int(1);
        ExitProcess(1);
    }
    t_basic();
    t_objects();
    t_hierarchy();
    t_unwind();
    t_catch_all();
    t_rethrow();
    t_uncaught();
    t_translator();
    t_thread();
    t_exception_ptr();
    t_rtti_throws();
    (void)t_seh;
    out("cxx_eh: ");
    outn(checks);
    out(" checks, ");
    outn(fails);
    out(" failures\n");
    ExitProcess(fails ? 1 : 0);
    return 0;
}
