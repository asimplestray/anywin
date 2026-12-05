// Concurrency Runtime entry points of msvcr110 (runtime/msvcrt_concrt.c), compiled by clang for the
// MSVC targets and linked without a CRT. The ConcRT classes are declared here the way <concrt.h> declares
// them, so clang's own MSVC name mangling produces the imported names (on x86: __thiscall members, the
// __stdcall _RunAndWait). Each check prints "ok <name>" or "FAIL <name>"; the last line is
// "concrt: <checks> checks, <fails> failures".
#include <stddef.h>
#include <stdint.h>

extern "C" {
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(HANDLE, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) HANDLE __stdcall CreateThread(void *, size_t, unsigned long(__stdcall *)(void *), void *,
                                                    unsigned long, unsigned long *);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(HANDLE, unsigned long);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE);
__declspec(dllimport) void __stdcall Sleep(unsigned long);
__declspec(dllimport) unsigned long __stdcall GetTickCount(void);
__declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
}

static void test_misc();
namespace Concurrency {
__declspec(dllimport) void *__cdecl Alloc(size_t);
__declspec(dllimport) void __cdecl Free(void *);

class __declspec(dllimport) critical_section {
public:
    critical_section();
    ~critical_section();
    void lock();
    bool try_lock();
    bool try_lock_for(unsigned int);
    void unlock();
    critical_section &native_handle();
    class __declspec(dllimport) scoped_lock {
    public:
        explicit scoped_lock(critical_section &);
        ~scoped_lock();
    private:
        critical_section &_M_cs;
        double _M_node[sizeof(void *) == 8 ? 5 : 3];
    };
private:
    void *_M_buf[sizeof(void *) == 8 ? 7 : 8];
};

class __declspec(dllimport) event {
public:
    event();
    ~event();
    size_t wait(unsigned int timeout = 0xFFFFFFFF);
    void set();
    void reset();
private:
    void *_M_buf[sizeof(void *) == 8 ? 9 : 10];
};

class improper_lock { // caught by type name only
public:
    void *vt;
    const char *what;
};

class __declspec(dllimport) invalid_operation {
public:
    invalid_operation(const char *);
    invalid_operation();
    void *vt;
    const char *msg;
    void *flag;
};
class __declspec(dllimport) task_canceled {
public:
    task_canceled();
    void *vt;
    const char *msg;
    void *flag;
};

class __declspec(dllimport) CurrentScheduler {
public:
    static void __cdecl ScheduleTask(void(__cdecl *)(void *), void *);
    static unsigned int __cdecl GetNumberOfVirtualProcessors();
};
class __declspec(dllimport) Context {
public:
    static bool __cdecl IsCurrentTaskCollectionCanceling();
};

namespace details {
__declspec(dllimport) unsigned int __cdecl _GetConcurrency();
__declspec(dllimport) unsigned long __cdecl Log2(size_t);
__declspec(dllimport) void __cdecl _ReportUnobservedException();

class __declspec(dllimport) _Condition_variable {
public:
    _Condition_variable();
    ~_Condition_variable();
    void wait(critical_section &);
    bool wait_for(critical_section &, unsigned int);
    void notify_one();
    void notify_all();
private:
    void *_M_buf[sizeof(void *) == 8 ? 8 : 9];
};

class __declspec(dllimport) _ReentrantPPLLock {
public:
    _ReentrantPPLLock();
    void _Acquire(void *);
    void _Release();
    class __declspec(dllimport) _Scoped_lock {
    public:
        explicit _Scoped_lock(_ReentrantPPLLock &);
        ~_Scoped_lock();
    private:
        _ReentrantPPLLock &_M_lock;
        double _M_node[5];
    };
private:
    critical_section _M_cs;
    long _M_count;
    volatile long _M_owner;
};

class __declspec(dllimport) _NonReentrantPPLLock {
public:
    _NonReentrantPPLLock();
    void _Acquire(void *);
    void _Release();
    class __declspec(dllimport) _Scoped_lock {
    public:
        explicit _Scoped_lock(_NonReentrantPPLLock &);
        ~_Scoped_lock();
    private:
        _NonReentrantPPLLock &_M_lock;
        double _M_node[5];
    };
private:
    critical_section _M_cs;
};

class __declspec(dllimport) _SpinLock {
public:
    explicit _SpinLock(volatile long &);
    ~_SpinLock();
private:
    volatile long &_M_flag;
};

template <unsigned int _YieldCount> class _SpinWait {
public:
    typedef void(__cdecl *_YieldFunction)();
    _SpinWait(_YieldFunction f) : _M_currentSpin(0), _M_currentYield(0), _M_state(0), _M_yieldFunction(f) {}
    __declspec(dllimport) bool _SpinOnce();
private:
    unsigned long _M_currentSpin, _M_currentYield;
    int _M_state;
    _YieldFunction _M_yieldFunction;
};

class __declspec(dllimport) _Context {
public:
    static void __cdecl _Yield();
    static void __cdecl _Oversubscribe(bool);
};
__declspec(dllimport) void __cdecl _UnderlyingYield();

class __declspec(dllimport) _StackGuard {
    static size_t &__cdecl _GetCurrentInlineDepth(); // private, as in <concrt.h>
    friend void ::test_misc();
};
class __declspec(dllimport) _CurrentScheduler {
public:
    static void __cdecl _ScheduleTask(void(__cdecl *)(void *), void *);
};

class _CancellationTokenRegistration;
class __declspec(dllimport) _CancellationTokenState {
public:
    static _CancellationTokenState *__cdecl _NewTokenState();
    _CancellationTokenRegistration *_RegisterCallback(void(__cdecl *)(void *), void *, int = 1);
    void _DeregisterCallback(_CancellationTokenRegistration *);
    void _Cancel();
};

// _Chore / _UnrealizedChore as <concrt.h> lays them out; chores live on the ConcRT heap
class _UnrealizedChore {
public:
    virtual ~_UnrealizedChore() {}
    void(__cdecl *m_pFunction)(void *);
    void *_M_pTaskCollection;
    void(__cdecl *_M_pChoreFunction)(_UnrealizedChore *);
    bool _M_fRuntimeOwnsLifetime;
    bool _M_fDetached;
    _UnrealizedChore() : m_pFunction(0), _M_pTaskCollection(0), _M_pChoreFunction(0), _M_fRuntimeOwnsLifetime(false), _M_fDetached(false) {}
    static void *operator new(size_t n) { return Alloc(n); }
    static void operator delete(void *p) { Free(p); }
};

enum _TaskCollectionStatus { _NotComplete, _Completed, _Canceled };

class __declspec(dllimport) _TaskCollection {
public:
    _TaskCollection();
    _TaskCollection(_CancellationTokenState *);
    ~_TaskCollection();
    void _Schedule(_UnrealizedChore *);
    _TaskCollectionStatus __stdcall _RunAndWait(_UnrealizedChore * = 0);
    void _Cancel();
    bool _IsCanceling();
private:
    void *_M_buf[0x100 / sizeof(void *)];
};

class _AsyncTaskCollection {
public:
    __declspec(dllimport) static _AsyncTaskCollection *__cdecl _NewCollection(_CancellationTokenState *);
    void **vt;
    volatile long refs;
    _TaskCollection coll; // _M_taskCollection
private:
    _AsyncTaskCollection();
};
} // namespace details
} // namespace Concurrency

using namespace Concurrency;
using namespace Concurrency::details;

// without a CRT
extern "C" {
const void *type_info_vftable[4] __asm__("??_7type_info@@6B@") = {0, 0, 0, 0};
int __cdecl atexit(void(__cdecl *)(void)) { return 0; }
int _fltused;
}
void operator delete(void *, size_t) noexcept {}
void operator delete(void *) noexcept {}

static int checks, fails;
static void out(const char *s)
{
    unsigned long n = 0, len = 0;
    while (s[len])
        len++;
    WriteFile(GetStdHandle((unsigned long)-11), s, len, &n, 0);
}
static void check(const char *name, bool ok)
{
    checks++;
    if (!ok)
        fails++;
    out(ok ? "ok " : "FAIL ");
    out(name);
    out("\n");
}
static bool streq(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}
static void outnum(unsigned long v)
{
    char b[16];
    int i = 15;
    b[i] = 0;
    do
        b[--i] = (char)('0' + v % 10);
    while (v /= 10);
    out(b + i);
}

typedef const char *(__thiscall *what_fn)(void *);
typedef void *(__thiscall *sdd_fn)(void *, unsigned);
typedef void(__thiscall *destroy_fn)(void *);
static const char *vwhat(void *o) { return ((what_fn)(*(void ***)o)[1])(o); }
static void vdtor(void *o) { ((sdd_fn)(*(void ***)o)[0])(o, 0); }

static HANDLE spawn(unsigned long(__stdcall *fn)(void *), void *arg) { return CreateThread(0, 0, fn, arg, 0, 0); }
static void join(HANDLE h)
{
    WaitForSingleObject(h, 0xFFFFFFFF);
    CloseHandle(h);
}

// ---- critical_section ---------------------------------------------------------------------------------
static critical_section *g_cs;
static volatile long g_flag;
static unsigned long __stdcall try_other(void *) { return g_cs->try_lock() ? 1 : 0; }
static unsigned long __stdcall try_for_other(void *)
{
    unsigned long t0 = GetTickCount();
    bool got = g_cs->try_lock_for(60);
    unsigned long dt = GetTickCount() - t0;
    if (got)
        g_cs->unlock();
    return (got ? 1 : 0) | (dt >= 40 ? 2 : 0);
}
static unsigned long __stdcall lock_holder(void *)
{
    g_cs->lock();
    g_flag = 1;
    Sleep(80);
    g_flag = 2;
    g_cs->unlock();
    return 0;
}
unsigned long g_ret;
static unsigned long __stdcall try_ret(void *a)
{
    g_ret = ((unsigned long(__stdcall *)(void *))a)(0);
    return 0;
}

static void test_cs()
{
    critical_section cs;
    g_cs = &cs;
    check("cs_native_handle", &cs.native_handle() == &cs);
    cs.lock();
    HANDLE h = spawn(try_ret, (void *)try_other);
    WaitForSingleObject(h, 0xFFFFFFFF);
    check("cs_try_lock_other_fails", g_ret == 0);
    CloseHandle(h);
    h = spawn(try_ret, (void *)try_for_other);
    WaitForSingleObject(h, 0xFFFFFFFF);
    check("cs_try_lock_for_times_out", g_ret == 2);
    CloseHandle(h);
    bool thrown = false;
    try {
        cs.lock();
    } catch (improper_lock &) {
        thrown = true;
    }
    check("cs_recursive_lock_throws_improper_lock", thrown);
    check("cs_try_lock_self_fails", !cs.try_lock());
    cs.unlock();
    check("cs_try_lock_free", cs.try_lock());
    cs.unlock();
    h = spawn(try_ret, (void *)try_for_other);
    WaitForSingleObject(h, 0xFFFFFFFF);
    check("cs_try_lock_for_free", (g_ret & 1) == 1);
    CloseHandle(h);
    // blocking lock waits for another holder
    g_flag = 0;
    h = spawn(lock_holder, 0);
    while (!g_flag)
        Sleep(1);
    cs.lock();
    check("cs_lock_waits_for_holder", g_flag == 2);
    cs.unlock();
    join(h);
    {
        critical_section::scoped_lock sl(cs);
        check("cs_scoped_lock_holds", !cs.try_lock() || (cs.unlock(), false));
    }
    check("cs_scoped_lock_releases", cs.try_lock());
    cs.unlock();
}

// ---- PPL locks ------------------------------------------------------------------------------------------------
static _NonReentrantPPLLock *g_nr;
static unsigned long __stdcall nr_try(void *)
{
    // a second thread blocks until the holder releases
    g_nr->_Acquire(0);
    long f = g_flag;
    g_nr->_Release();
    return f == 3 ? 1 : 0;
}
static void test_ppl()
{
    _ReentrantPPLLock r;
    {
        _ReentrantPPLLock::_Scoped_lock a(r);
        _ReentrantPPLLock::_Scoped_lock b(r); // reentrant
        r._Acquire(0);
        r._Release();
    }
    r._Acquire(0);
    r._Release();
    check("ppl_reentrant_nesting", true);
    _NonReentrantPPLLock nr;
    g_nr = &nr;
    bool thrown = false;
    nr._Acquire(0);
    try {
        nr._Acquire(0);
    } catch (improper_lock &) {
        thrown = true;
    }
    check("ppl_nonreentrant_recursion_throws", thrown);
    g_flag = 0;
    HANDLE h = spawn(try_ret, (void *)nr_try);
    Sleep(30);
    g_flag = 3;
    nr._Release();
    join(h);
    check("ppl_nonreentrant_blocks_other", g_ret == 1);
    {
        _NonReentrantPPLLock::_Scoped_lock a(nr);
    }
    nr._Acquire(0);
    nr._Release();
    check("ppl_nonreentrant_scoped", true);
}
void *operator new(size_t, void *p) noexcept { return p; }

// ---- spin lock / spin wait --------------------------------------------------------------------------------
static int g_yields;
static void __cdecl count_yield() { g_yields++; }
static volatile long g_spin_flag;
static volatile long g_spin_counter;
static unsigned long __stdcall spin_worker(void *)
{
    for (int i = 0; i < 20000; i++) {
        _SpinLock l(g_spin_flag);
        g_spin_counter = g_spin_counter + 1;
    }
    return 0;
}
static void test_spin()
{
    HANDLE a = spawn(spin_worker, 0), b = spawn(spin_worker, 0);
    join(a);
    join(b);
    check("spinlock_mutual_exclusion", g_spin_counter == 40000 && g_spin_flag == 0);
    _SpinWait<1> w(count_yield);
    int trues = 0;
    while (w._SpinOnce() && trues < 100000)
        trues++;
    // multi-processor: 4000 spins, then one yield, then block (false); single processor: yield, false
    check("spinwait_progression", (trues == 4001 && g_yields == 1) || (trues == 0 && g_yields == 1));
    g_yields = 0;
    _SpinWait<0> w0(count_yield);
    trues = 0;
    while (w0._SpinOnce() && trues < 100000)
        trues++;
    check("spinwait0_no_yield", (trues == 4000 && g_yields == 0) || (trues == 0 && g_yields == 1));
}

// ---- event / condition variable --------------------------------------------------------------------------
static event *g_ev;
static unsigned long __stdcall set_later(void *)
{
    Sleep(40);
    g_ev->set();
    return 0;
}
static critical_section *g_ccs;
static _Condition_variable *g_cv;
static volatile int g_ready;
static unsigned long __stdcall cv_notifier(void *)
{
    Sleep(30);
    g_ccs->lock();
    g_ready = 1;
    g_cv->notify_one();
    g_ccs->unlock();
    return 0;
}
static void test_event_cv()
{
    event e;
    g_ev = &e;
    check("event_initially_unset", e.wait(0) == (size_t)-1);
    unsigned long t0 = GetTickCount();
    check("event_wait_timeout", e.wait(50) == (size_t)-1 && GetTickCount() - t0 >= 40);
    HANDLE h = spawn(set_later, 0);
    check("event_wait_set_by_other", e.wait() == 0);
    join(h);
    check("event_stays_set", e.wait(0) == 0 && e.wait(10) == 0);
    e.reset();
    check("event_reset", e.wait(0) == (size_t)-1);

    critical_section cs;
    _Condition_variable cv;
    g_ccs = &cs;
    g_cv = &cv;
    cs.lock();
    t0 = GetTickCount();
    bool n = cv.wait_for(cs, 40);
    check("cv_wait_for_timeout", !n && GetTickCount() - t0 >= 30 && !cs.try_lock());
    g_ready = 0;
    h = spawn(cv_notifier, 0);
    while (!g_ready)
        cv.wait(cs);
    check("cv_wait_notified_relocked", g_ready == 1 && !cs.try_lock());
    cs.unlock();
    join(h);
    cv.notify_all();
    check("cv_notify_without_waiters", true);
}

// ---- lightweight tasks -------------------------------------------------------------------------------------
static volatile long g_task_runs;
static event *g_task_done;
static unsigned long g_main_tid, g_task_tid;
static void __cdecl light_task(void *p)
{
    g_task_tid = GetCurrentThreadId();
    __atomic_add_fetch(&g_task_runs, (long)(intptr_t)p, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&g_task_runs, __ATOMIC_ACQUIRE) == 3)
        g_task_done->set();
}
static void test_tasks()
{
    event done;
    g_task_done = &done;
    g_main_tid = GetCurrentThreadId();
    CurrentScheduler::ScheduleTask(light_task, (void *)1);
    _CurrentScheduler::_ScheduleTask(light_task, (void *)2);
    check("schedule_task_runs", done.wait(5000) == 0 && g_task_runs == 3);
    check("schedule_task_other_thread", g_task_tid != 0 && g_task_tid != g_main_tid);
    check("vproc_count", CurrentScheduler::GetNumberOfVirtualProcessors() == _GetConcurrency() && _GetConcurrency() >= 1);
}

// ---- task collections ---------------------------------------------------------------------------------------
static volatile long g_runs, g_deleted, g_canceling_seen;
static event *g_gate;
struct count_chore : _UnrealizedChore {
    volatile long *counter;
    bool wait_gate;
    ~count_chore() { __atomic_add_fetch(&g_deleted, 1, __ATOMIC_ACQ_REL); }
    static void __cdecl run(void *p)
    {
        count_chore *c = (count_chore *)p;
        if (c->wait_gate)
            g_gate->wait();
        if (Context::IsCurrentTaskCollectionCanceling())
            __atomic_add_fetch(&g_canceling_seen, 1, __ATOMIC_ACQ_REL);
        __atomic_add_fetch(c->counter, 1, __ATOMIC_ACQ_REL);
    }
};
static count_chore *make_chore(bool gate = false)
{
    count_chore *c = new count_chore;
    c->m_pFunction = count_chore::run;
    c->counter = &g_runs;
    c->wait_gate = gate;
    c->_M_fRuntimeOwnsLifetime = true;
    return c;
}
static void __cdecl nest_run(void *p)
{
    _TaskCollection inner;
    for (int i = 0; i < 3; i++)
        inner._Schedule(make_chore());
    if (inner._RunAndWait() == _Completed)
        count_chore::run(p);
}
static void async_release(_AsyncTaskCollection *a)
{
    if (__atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL) == 0)
        ((destroy_fn)a->vt[1])(a);
}
static volatile long g_cb_runs;
static void __cdecl token_cb(void *p) { __atomic_add_fetch(&g_cb_runs, (long)(intptr_t)p, __ATOMIC_ACQ_REL); }

static void test_collections()
{
    // the PPL path: an _AsyncTaskCollection with the "none" token, each chore holding a reference
    _AsyncTaskCollection *a = _AsyncTaskCollection::_NewCollection((_CancellationTokenState *)2);
    check("async_new", a && a->refs == 1);
    const int N = 64;
    for (int i = 0; i < N; i++) {
        __atomic_add_fetch(&a->refs, 1, __ATOMIC_ACQ_REL); // _ScheduleWithAutoInline's _Reference()
        a->coll._Schedule(make_chore());
    }
    // the inline path: _RunAndWait(chore) runs the chore on this thread first
    __atomic_add_fetch(&a->refs, 1, __ATOMIC_ACQ_REL);
    _TaskCollectionStatus st = a->coll._RunAndWait(make_chore());
    check("async_run_and_wait_completed", st == _Completed);
    check("async_all_chores_ran", g_runs == N + 1);
    check("async_runtime_owned_chores_deleted", g_deleted == N + 1);
    check("async_chore_refs_released", a->refs == 1);
    check("not_canceling_outside", !Context::IsCurrentTaskCollectionCanceling());
    bool thrown = false;
    count_chore *twice = make_chore();
    twice->_M_fRuntimeOwnsLifetime = false;
    twice->_M_pTaskCollection = &a->coll; // already scheduled
    try {
        a->coll._Schedule(twice);
    } catch (...) {
        thrown = true;
    }
    check("schedule_twice_throws", thrown);
    delete twice;
    g_deleted = 0;
    async_release(a);

    // cancellation: chores that have not started are skipped, _RunAndWait says _Canceled
    event gate;
    g_gate = &gate;
    _TaskCollection tc;
    g_runs = 0;
    g_deleted = 0;
    g_canceling_seen = 0;
    unsigned int n = _GetConcurrency();
    unsigned int blockers = n + 1;
    for (unsigned int i = 0; i < blockers; i++)
        tc._Schedule(make_chore(true));
    Sleep(50);
    for (int i = 0; i < 16; i++)
        tc._Schedule(make_chore());
    tc._Cancel();
    check("tc_is_canceling", tc._IsCanceling());
    gate.set();
    st = tc._RunAndWait();
    check("tc_canceled_status", st == _Canceled);
    check("tc_canceled_skips_unstarted", g_runs < (long)(blockers + 16));
    check("tc_canceled_all_deleted", g_deleted == (long)(blockers + 16));
    check("tc_canceling_seen_inside", g_canceling_seen >= 1);
    check("tc_reusable_after_cancel", !tc._IsCanceling());
    g_runs = 0;
    tc._Schedule(make_chore());
    check("tc_reuse_completes", tc._RunAndWait() == _Completed && g_runs == 1);

    // nested waits: more chores than workers, each waiting on a collection of its own, do not starve
    // the pool (a wait runs its collection's queued chores inline)
    g_runs = 0;
    g_deleted = 0;
    _TaskCollection outer;
    unsigned int nn = 4 * _GetConcurrency();
    for (unsigned int i = 0; i < nn; i++) {
        count_chore *c = make_chore();
        c->m_pFunction = nest_run;
        outer._Schedule(c);
    }
    check("nested_waits_complete", outer._RunAndWait() == _Completed && g_runs == (long)(nn * 4) && g_deleted == (long)(nn * 4));

    // cancellation tokens
    _CancellationTokenState *tok = _CancellationTokenState::_NewTokenState();
    _CancellationTokenRegistration *r1 = tok->_RegisterCallback(token_cb, (void *)1);
    _CancellationTokenRegistration *r2 = tok->_RegisterCallback(token_cb, (void *)10);
    tok->_DeregisterCallback(r2);
    _TaskCollection *ttc = new (Alloc(sizeof(_TaskCollection))) _TaskCollection(tok);
    check("token_not_canceled", *(volatile long *)((char *)tok + 2 * sizeof(void *)) == 0 && !ttc->_IsCanceling());
    tok->_Cancel();
    check("token_cancel_runs_callbacks", g_cb_runs == 1);
    check("token_flag_set", *(volatile long *)((char *)tok + 2 * sizeof(void *)) == 1);
    check("token_cancels_collection", ttc->_IsCanceling());
    _CancellationTokenRegistration *r3 = tok->_RegisterCallback(token_cb, (void *)100);
    check("token_register_after_cancel_runs_now", g_cb_runs == 101);
    ttc->~_TaskCollection();
    Free(ttc);
    // drop the caller references of the registrations and the token (inline _Release)
    struct rc {
        void **vt;
        volatile long refs;
    };
    _CancellationTokenRegistration *regs[3] = {r1, r2, r3};
    for (int i = 0; i < 3; i++) {
        rc *x = (rc *)regs[i];
        if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL) == 0)
            ((destroy_fn)x->vt[1])(x);
    }
    rc *t = (rc *)tok;
    check("token_refcount", t->refs == 1);
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL) == 0)
        ((destroy_fn)t->vt[1])(t);
}

// ---- small helpers and exception classes ---------------------------------------------------------------------
static void test_misc()
{
    check("log2", Log2(1) == 0 && Log2(1024) == 10 && Log2(1025) == 10);
    size_t &d = _StackGuard::_GetCurrentInlineDepth();
    d++;
    check("inline_depth_per_thread", &_StackGuard::_GetCurrentInlineDepth() == &d && d == 1);
    d--;
    _Context::_Oversubscribe(true);
    _Context::_Oversubscribe(false);
    _Context::_Yield();
    _UnderlyingYield();
    check("yield_oversubscribe", true);
    void *p = Alloc(100);
    check("alloc", p != 0);
    Free(p);

    invalid_operation io("bad op");
    check("invalid_operation_what", streq(vwhat(&io), "bad op"));
    vdtor(&io);
    invalid_operation io2;
    check("invalid_operation_default_what", streq(vwhat(&io2), "Unknown exception"));
    task_canceled tcx;
    check("task_canceled_what", streq(vwhat(&tcx), "Unknown exception"));
}

extern "C" void __cdecl entry(void)
{
    test_cs();
    test_ppl();
    test_spin();
    test_event_cv();
    test_tasks();
    test_collections();
    test_misc();
    out("concrt: ");
    outnum((unsigned long)checks);
    out(" checks, ");
    outnum((unsigned long)fails);
    out(" failures\n");
    ExitProcess(fails ? 1 : 0);
}
