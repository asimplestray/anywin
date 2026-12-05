/* The Concurrency Runtime (ConcRT) entry points of msvcr110 and later that compiled code imports
 * directly (namespace msvcrt): the cooperative locks (critical_section, the PPL locks, _SpinLock,
 * _SpinWait), event, _Condition_variable, the task collections behind the PPL (_TaskCollection,
 * _AsyncTaskCollection, _UnrealizedChore), cancellation token states, lightweight tasks
 * (CurrentScheduler::ScheduleTask), Concurrency::Alloc/Free and the ConcRT exception classes.
 * x64 and x86: each export has both decorated names (MN in msvcp.h).
 *
 * Objects the caller allocates have MSVC's size; only the fields that compiled inline code reads
 * keep MSVC's offsets (the reference count and vftable of the _RefCounter classes, the cancellation
 * flag of a token state, the _UnrealizedChore fields, the task collection inside an
 * _AsyncTaskCollection). Everything else is the runtime's own state, smaller than MSVC's.
 *
 * Locks and waits are futex based. A "context" is the Win32 thread: a critical_section is not
 * recursive, and locking it twice on one thread throws improper_lock like ConcRT.
 *
 * Scheduling: one process-wide FIFO of work items run by a pool of Win32 threads (the program's
 * callbacks see a TEB), one per processor, created on demand and kept. ConcRT blocks cooperatively: a
 * worker that blocks in a ConcRT wait (lock, event, condition variable, task collection wait) or
 * declares oversubscription lets the pool start another worker so that queued work keeps running.
 * Waiting on a task collection first runs that collection's queued chores inline on the waiting
 * thread, as ConcRT does, so nested waits cannot starve the pool. A canceled collection skips the
 * chores that have not started. An exception that escapes a chore is not captured (ConcRT rethrows
 * it from _RunAndWait): it is an unhandled exception of the worker thread. The PPL catches every
 * exception of a task itself, so tasks never let one escape. */
#include "msvcp.h"
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
extern BOOL WINAPI __aw_kernel32_SwitchToThread(void);
extern BOOL WINAPI __aw_kernel32_TerminateProcess(HANDLE h, UINT code);

#define COOPERATIVE_TIMEOUT_INFINITE 0xFFFFFFFFu
#define COOPERATIVE_WAIT_TIMEOUT ((size_t)-1)
#define TOKEN_NONE ((void *)2) /* _CancellationTokenState::_None() */
#define TOKEN_VALID(t) ((t) != NULL && (void *)(t) != TOKEN_NONE)

enum { TC_NOT_COMPLETE = 0, TC_COMPLETED = 1, TC_CANCELED = 2 }; /* _TaskCollectionStatus */

/* ---- futex helpers ------------------------------------------------------------------------------- */
/* x86 is built with a 64-bit time_t: its timespec is the one futex_time64 takes (SYS_futex reads a
 * 32-bit pair there) */
#if defined(__i386__) && defined(SYS_futex_time64)
#define FUTEX_NR SYS_futex_time64
#else
#define FUTEX_NR SYS_futex
#endif
static void fx_wake(volatile int *a, int n) { syscall(FUTEX_NR, a, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0); }

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* sleeps while *a == v, until `deadline` (ms, monotonic; -1 = none); 0 = woken or *a changed,
 * ETIMEDOUT once the deadline has passed */
static int fx_wait(volatile int *a, int v, int64_t deadline)
{
    struct timespec ts, *tp = NULL;
    if (deadline >= 0) {
        int64_t left = deadline - now_ms();
        if (left <= 0)
            return ETIMEDOUT;
        ts.tv_sec = left / 1000;
        ts.tv_nsec = (left % 1000) * 1000000;
        tp = &ts;
    }
    if (syscall(FUTEX_NR, a, FUTEX_WAIT_PRIVATE, v, tp, NULL, 0) < 0 && errno == ETIMEDOUT)
        return ETIMEDOUT;
    return 0;
}

static int64_t deadline_of(unsigned ms) { return ms == COOPERATIVE_TIMEOUT_INFINITE ? -1 : now_ms() + ms; }

static unsigned ncpu(void)
{
    static unsigned n;
    unsigned v = __atomic_load_n(&n, __ATOMIC_RELAXED);
    if (!v) {
        long c = sysconf(_SC_NPROCESSORS_ONLN);
        v = c > 0 ? (unsigned)c : 1;
        __atomic_store_n(&n, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* ---- the worker pool ------------------------------------------------------------------------------ */
typedef struct tc tc;
typedef struct chore chore;

typedef struct work {
    struct work *next, *prev;
    tc *coll;                     /* a chore of this collection; NULL: a lightweight task */
    chore *ch;
    void(AWCDECL *fn)(void *);    /* lightweight task */
    void *arg;
} work;

static pthread_mutex_t pool_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_cv = PTHREAD_COND_INITIALIZER;
static work *wq_head, *wq_tail;
static int n_workers, n_idle, n_blocked, n_oversub;
static __thread int tl_worker;       /* this thread is a pool worker */
static __thread int tl_attached;     /* this thread has used the runtime's scheduler */
static __thread int tl_oversub;      /* nesting of _Oversubscribe(true) */
static __thread tc *tl_cur_tc;       /* collection of the chore running on this thread */
static __thread size_t tl_inline_depth; /* _StackGuard */

static void run_work(work *w);

static DWORD AWCALL worker_main(void *unused)
{
    (void)unused;
    tl_worker = tl_attached = 1;
    pthread_mutex_lock(&pool_mx);
    for (;;) {
        while (!wq_head) {
            n_idle++;
            pthread_cond_wait(&pool_cv, &pool_mx);
            n_idle--;
        }
        work *w = wq_head;
        wq_head = w->next;
        if (wq_head)
            wq_head->prev = NULL;
        else
            wq_tail = NULL;
        pthread_mutex_unlock(&pool_mx);
        run_work(w);
        pthread_mutex_lock(&pool_mx);
    }
    return 0;
}

/* pool_mx held: start a worker when work is queued, none is idle and fewer than one per processor
 * (plus the oversubscribed ones) are running */
static void pool_grow_locked(void)
{
    if (!wq_head || n_idle > 0)
        return;
    int running = n_workers - n_blocked;
    if (running >= (int)ncpu() + n_oversub)
        return;
    HANDLE h = aw_create_thread(worker_main, NULL, 0, 0, NULL);
    if (h) {
        n_workers++;
        __aw_kernel32_CloseHandle(h);
    }
}

static void pool_push(work *w)
{
    tl_attached = 1;
    w->next = NULL;
    pthread_mutex_lock(&pool_mx);
    w->prev = wq_tail;
    if (wq_tail)
        wq_tail->next = w;
    else
        wq_head = w;
    wq_tail = w;
    if (n_idle > 0)
        pthread_cond_signal(&pool_cv);
    else
        pool_grow_locked();
    pthread_mutex_unlock(&pool_mx);
}

/* a worker about to block in a ConcRT wait lets another worker take the queued work */
static void block_begin(void)
{
    tl_attached = 1;
    if (!tl_worker)
        return;
    pthread_mutex_lock(&pool_mx);
    n_blocked++;
    pool_grow_locked();
    pthread_mutex_unlock(&pool_mx);
}

static void block_end(void)
{
    if (!tl_worker)
        return;
    pthread_mutex_lock(&pool_mx);
    n_blocked--;
    pthread_mutex_unlock(&pool_mx);
}

/* every chore completion bumps this word; collection waits sleep on it */
static volatile int done_seq;
static volatile int done_waiters;

static void done_signal(void)
{
    __atomic_add_fetch(&done_seq, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&done_waiters, __ATOMIC_ACQUIRE))
        fx_wake(&done_seq, INT_MAX);
}

/* ---- the lock under critical_section ---------------------------------------------------------------- */
typedef struct {
    volatile int state;   /* 0 free, 1 held, 2 held with waiters */
    volatile DWORD owner; /* thread id of the holder, 0 when free */
} cr_lock;

static int lk_try(cr_lock *l)
{
    int z = 0;
    if (__atomic_compare_exchange_n(&l->state, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        l->owner = aw_current_tid();
        return 1;
    }
    return 0;
}

/* 1 = acquired, 0 = timed out */
static int lk_acquire_until(cr_lock *l, int64_t deadline)
{
    for (int spin = 0; spin < 100; spin++) {
        if (lk_try(l))
            return 1;
        __builtin_ia32_pause();
    }
    int ok = 1;
    block_begin();
    while (__atomic_exchange_n(&l->state, 2, __ATOMIC_ACQUIRE) != 0) {
        if (fx_wait(&l->state, 2, deadline) == ETIMEDOUT) {
            ok = 0;
            break;
        }
    }
    block_end();
    if (ok)
        l->owner = aw_current_tid();
    return ok;
}

static void lk_release(cr_lock *l)
{
    l->owner = 0;
    if (__atomic_exchange_n(&l->state, 0, __ATOMIC_RELEASE) == 2)
        fx_wake(&l->state, 1);
}

static int lk_mine(const cr_lock *l) { return l->state && l->owner == aw_current_tid(); }

/* ---- critical_section (x64 56 bytes, x86 32) ------------------------------------------------------ */
typedef struct {
    cr_lock lk;
} critical_section;

static void cs_lock_impl(critical_section *cs)
{
    tl_attached = 1;
    if (lk_mine(&cs->lk)) {
        msvcp_throw_later(MX_CR_IMPROPER_LOCK, "Lock already taken", 0);
        return;
    }
    lk_acquire_until(&cs->lk, -1);
}

AW_EXPORT_MEMBER(msvcrt, "??0critical_section@Concurrency@@QEAA@XZ", "??0critical_section@Concurrency@@QAE@XZ",
                 critical_section *, aw_cs_ctor, (critical_section * cs))
{
    cs->lk.state = 0;
    cs->lk.owner = 0;
    return cs;
}

AW_EXPORT_MEMBER(msvcrt, "??1critical_section@Concurrency@@QEAA@XZ", "??1critical_section@Concurrency@@QAE@XZ",
                 void, aw_cs_dtor, (critical_section * cs))
{
    (void)cs;
}

AW_EXPORT_MEMBER_THROWING(msvcrt, "?lock@critical_section@Concurrency@@QEAAXXZ",
                          "?lock@critical_section@Concurrency@@QAEXXZ", void, aw_cs_lock, (critical_section * cs))
{
    cs_lock_impl(cs);
}

AW_EXPORT_MEMBER(msvcrt, "?try_lock@critical_section@Concurrency@@QEAA_NXZ",
                 "?try_lock@critical_section@Concurrency@@QAE_NXZ", BYTE, aw_cs_try_lock, (critical_section * cs))
{
    tl_attached = 1;
    return (BYTE)lk_try(&cs->lk);
}

AW_EXPORT_MEMBER(msvcrt, "?try_lock_for@critical_section@Concurrency@@QEAA_NI@Z",
                 "?try_lock_for@critical_section@Concurrency@@QAE_NI@Z", BYTE, aw_cs_try_lock_for,
                 (critical_section * cs, unsigned ms))
{
    tl_attached = 1;
    if (lk_try(&cs->lk))
        return 1;
    if (lk_mine(&cs->lk) || ms == 0)
        return 0;
    return (BYTE)lk_acquire_until(&cs->lk, deadline_of(ms));
}

AW_EXPORT_MEMBER(msvcrt, "?unlock@critical_section@Concurrency@@QEAAXXZ",
                 "?unlock@critical_section@Concurrency@@QAEXXZ", void, aw_cs_unlock, (critical_section * cs))
{
    lk_release(&cs->lk);
}

AW_EXPORT_MEMBER(msvcrt, "?native_handle@critical_section@Concurrency@@QEAAAEAV12@XZ",
                 "?native_handle@critical_section@Concurrency@@QAEAAV12@XZ", critical_section *, aw_cs_native,
                 (critical_section * cs))
{
    return cs;
}

/* critical_section::scoped_lock { critical_section &; node buffer } */
typedef struct {
    critical_section *cs;
} cs_scoped;

AW_EXPORT_MEMBER_THROWING(msvcrt, "??0scoped_lock@critical_section@Concurrency@@QEAA@AEAV12@@Z",
                          "??0scoped_lock@critical_section@Concurrency@@QAE@AAV12@@Z", cs_scoped *, aw_cs_scoped_ctor,
                          (cs_scoped * s, critical_section *cs))
{
    s->cs = cs;
    cs_lock_impl(cs);
    return s;
}

AW_EXPORT_MEMBER(msvcrt, "??1scoped_lock@critical_section@Concurrency@@QEAA@XZ",
                 "??1scoped_lock@critical_section@Concurrency@@QAE@XZ", void, aw_cs_scoped_dtor, (cs_scoped * s))
{
    lk_release(&s->cs->lk);
}

/* ---- _NonReentrantPPLLock { critical_section } and _ReentrantPPLLock { critical_section; long count;
 * long owner } (MSVC offsets kept: x64 0x38 / 0x3c, x86 0x20 / 0x24) ------------------------------------ */
#define CS_SIZE (AW_X86 ? 32 : 56)
typedef struct {
    critical_section cs;
    char pad[CS_SIZE - sizeof(critical_section)];
} nr_ppllock;
typedef struct {
    critical_section cs;
    char pad[CS_SIZE - sizeof(critical_section)];
    volatile int32_t count;
    volatile int32_t owner;
} r_ppllock;
_Static_assert(sizeof(r_ppllock) == CS_SIZE + 8, "_ReentrantPPLLock layout");

AW_EXPORT_MEMBER(msvcrt, "??0_NonReentrantPPLLock@details@Concurrency@@QEAA@XZ",
                 "??0_NonReentrantPPLLock@details@Concurrency@@QAE@XZ", nr_ppllock *, aw_nrppl_ctor, (nr_ppllock * l))
{
    aw_cs_ctor(&l->cs);
    return l;
}

AW_EXPORT_MEMBER_THROWING(msvcrt, "?_Acquire@_NonReentrantPPLLock@details@Concurrency@@QEAAXPEAX@Z",
                          "?_Acquire@_NonReentrantPPLLock@details@Concurrency@@QAEXPAX@Z", void, aw_nrppl_acquire,
                          (nr_ppllock * l, void *node))
{
    (void)node;
    cs_lock_impl(&l->cs);
}

AW_EXPORT_MEMBER(msvcrt, "?_Release@_NonReentrantPPLLock@details@Concurrency@@QEAAXXZ",
                 "?_Release@_NonReentrantPPLLock@details@Concurrency@@QAEXXZ", void, aw_nrppl_release, (nr_ppllock * l))
{
    lk_release(&l->cs.lk);
}

static void rppl_acquire(r_ppllock *l)
{
    int32_t me = (int32_t)aw_current_tid();
    if (__atomic_load_n(&l->owner, __ATOMIC_RELAXED) == me) {
        l->count++;
        return;
    }
    tl_attached = 1;
    lk_acquire_until(&l->cs.lk, -1);
    __atomic_store_n(&l->owner, me, __ATOMIC_RELAXED);
    l->count = 1;
}

static void rppl_release(r_ppllock *l)
{
    if (--l->count == 0) {
        __atomic_store_n(&l->owner, -1, __ATOMIC_RELAXED);
        lk_release(&l->cs.lk);
    }
}

AW_EXPORT_MEMBER(msvcrt, "??0_ReentrantPPLLock@details@Concurrency@@QEAA@XZ",
                 "??0_ReentrantPPLLock@details@Concurrency@@QAE@XZ", r_ppllock *, aw_rppl_ctor, (r_ppllock * l))
{
    aw_cs_ctor(&l->cs);
    l->count = 0;
    l->owner = -1;
    return l;
}

AW_EXPORT_MEMBER(msvcrt, "?_Acquire@_ReentrantPPLLock@details@Concurrency@@QEAAXPEAX@Z",
                 "?_Acquire@_ReentrantPPLLock@details@Concurrency@@QAEXPAX@Z", void, aw_rppl_acquire,
                 (r_ppllock * l, void *node))
{
    (void)node;
    rppl_acquire(l);
}

AW_EXPORT_MEMBER(msvcrt, "?_Release@_ReentrantPPLLock@details@Concurrency@@QEAAXXZ",
                 "?_Release@_ReentrantPPLLock@details@Concurrency@@QAEXXZ", void, aw_rppl_release, (r_ppllock * l))
{
    rppl_release(l);
}

/* the _Scoped_lock of each: { lock &; node buffer } */
typedef struct {
    void *lock;
} ppl_scoped;

AW_EXPORT_MEMBER_THROWING(msvcrt, "??0_Scoped_lock@_NonReentrantPPLLock@details@Concurrency@@QEAA@AEAV123@@Z",
                          "??0_Scoped_lock@_NonReentrantPPLLock@details@Concurrency@@QAE@AAV123@@Z", ppl_scoped *,
                          aw_nrppl_scoped_ctor, (ppl_scoped * s, nr_ppllock *l))
{
    s->lock = l;
    cs_lock_impl(&l->cs);
    return s;
}

AW_EXPORT_MEMBER(msvcrt, "??1_Scoped_lock@_NonReentrantPPLLock@details@Concurrency@@QEAA@XZ",
                 "??1_Scoped_lock@_NonReentrantPPLLock@details@Concurrency@@QAE@XZ", void, aw_nrppl_scoped_dtor,
                 (ppl_scoped * s))
{
    lk_release(&((nr_ppllock *)s->lock)->cs.lk);
}

AW_EXPORT_MEMBER(msvcrt, "??0_Scoped_lock@_ReentrantPPLLock@details@Concurrency@@QEAA@AEAV123@@Z",
                 "??0_Scoped_lock@_ReentrantPPLLock@details@Concurrency@@QAE@AAV123@@Z", ppl_scoped *,
                 aw_rppl_scoped_ctor, (ppl_scoped * s, r_ppllock *l))
{
    s->lock = l;
    rppl_acquire(l);
    return s;
}

AW_EXPORT_MEMBER(msvcrt, "??1_Scoped_lock@_ReentrantPPLLock@details@Concurrency@@QEAA@XZ",
                 "??1_Scoped_lock@_ReentrantPPLLock@details@Concurrency@@QAE@XZ", void, aw_rppl_scoped_dtor,
                 (ppl_scoped * s))
{
    rppl_release(s->lock);
}

/* ---- _SpinWait<_YieldCount> { ulong spin; ulong yield; _SpinState state; void (*yield_fn)(); } ---------- */
typedef struct {
    uint32_t spin, yield;
    int state;
    void(AWCDECL *yield_fn)(void);
} spin_wait;
enum { SW_INITIAL, SW_SPIN, SW_YIELD, SW_BLOCK, SW_SINGLE };

static unsigned spin_count(void) { return ncpu() > 1 ? 4000 : 0; }

static void sw_reset(spin_wait *s, uint32_t yields)
{
    unsigned n = spin_count();
    s->state = SW_INITIAL;
    if (n == 0) {
        s->state = SW_SINGLE;
    } else {
        s->spin = n;
        s->yield = yields;
        s->state = SW_SPIN;
    }
}

/* the spin -> yield -> block progression of ConcRT's _SpinWait; `yields` is the template's yield count
 * (_SpinWait<1>: one yield before blocking; _SpinWait<0>: none) */
static BYTE sw_spin_once(spin_wait *s, uint32_t yields)
{
    for (;;) {
        switch (s->state) {
        case SW_INITIAL:
            sw_reset(s, yields);
            continue;
        case SW_SPIN:
            __builtin_ia32_pause();
            if (--s->spin == 0)
                s->state = s->yield ? SW_YIELD : SW_BLOCK;
            return 1;
        case SW_YIELD:
            if (--s->yield == 0)
                s->state = SW_BLOCK;
            s->yield_fn();
            return 1;
        case SW_BLOCK:
            sw_reset(s, yields);
            return 0;
        case SW_SINGLE:
            s->yield_fn();
            return 0;
        default:
            return 0;
        }
    }
}

AW_EXPORT_MEMBER(msvcrt, "?_SpinOnce@?$_SpinWait@$00@details@Concurrency@@QEAA_NXZ",
                 "?_SpinOnce@?$_SpinWait@$00@details@Concurrency@@QAE_NXZ", BYTE, aw_spinwait1_once, (spin_wait * s))
{
    return sw_spin_once(s, 1);
}

AW_EXPORT_MEMBER(msvcrt, "?_SpinOnce@?$_SpinWait@$0A@@details@Concurrency@@QEAA_NXZ",
                 "?_SpinOnce@?$_SpinWait@$0A@@details@Concurrency@@QAE_NXZ", BYTE, aw_spinwait0_once, (spin_wait * s))
{
    return sw_spin_once(s, 0);
}

/* yields the processor: Context::Yield and the platform yield of _SpinWait */
AW_EXPORT_FN(msvcrt, "?_UnderlyingYield@details@Concurrency@@YAXXZ", "?_UnderlyingYield@details@Concurrency@@YAXXZ",
             void, aw_underlying_yield, (void))
{
    __aw_kernel32_SwitchToThread();
}

AW_EXPORT_FN(msvcrt, "?_Yield@_Context@details@Concurrency@@SAXXZ", "?_Yield@_Context@details@Concurrency@@SAXXZ",
             void, aw_context_yield, (void))
{
    tl_attached = 1;
    __aw_kernel32_SwitchToThread();
}

/* _SpinLock { volatile int32_t &flag }: spins until the flag goes 0 -> 1; released by storing 0 */
typedef struct {
    volatile int32_t *flag;
} spin_lock;

static void AWCDECL spin_yield(void) { __aw_kernel32_SwitchToThread(); }

AW_EXPORT_MEMBER(msvcrt, "??0_SpinLock@details@Concurrency@@QEAA@AECJ@Z", "??0_SpinLock@details@Concurrency@@QAE@ACJ@Z",
                 spin_lock *, aw_spinlock_ctor, (spin_lock * s, volatile int32_t *flag))
{
    s->flag = flag;
    int32_t z = 0;
    if (!__atomic_compare_exchange_n(flag, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        spin_wait w = {0, 0, SW_INITIAL, spin_yield};
        for (;;) {
            z = 0;
            if (__atomic_compare_exchange_n(flag, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                break;
            sw_spin_once(&w, 0);
        }
    }
    return s;
}

AW_EXPORT_MEMBER(msvcrt, "??1_SpinLock@details@Concurrency@@QEAA@XZ", "??1_SpinLock@details@Concurrency@@QAE@XZ", void,
                 aw_spinlock_dtor, (spin_lock * s))
{
    __atomic_store_n(s->flag, 0, __ATOMIC_RELEASE);
}

/* ---- event (manual reset, initially not set; x64 72 bytes, x86 40) ------------------------------------- */
typedef struct {
    volatile int set;
    volatile int waiters;
} cr_event;

AW_EXPORT_MEMBER(msvcrt, "??0event@Concurrency@@QEAA@XZ", "??0event@Concurrency@@QAE@XZ", cr_event *, aw_event_ctor,
                 (cr_event * e))
{
    e->set = 0;
    e->waiters = 0;
    return e;
}

AW_EXPORT_MEMBER(msvcrt, "??1event@Concurrency@@QEAA@XZ", "??1event@Concurrency@@QAE@XZ", void, aw_event_dtor,
                 (cr_event * e))
{
    (void)e;
}

AW_EXPORT_MEMBER(msvcrt, "?set@event@Concurrency@@QEAAXXZ", "?set@event@Concurrency@@QAEXXZ", void, aw_event_set,
                 (cr_event * e))
{
    __atomic_store_n(&e->set, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&e->waiters, __ATOMIC_ACQUIRE))
        fx_wake(&e->set, INT_MAX);
}

AW_EXPORT_MEMBER(msvcrt, "?reset@event@Concurrency@@QEAAXXZ", "?reset@event@Concurrency@@QAEXXZ", void,
                 aw_event_reset, (cr_event * e))
{
    __atomic_store_n(&e->set, 0, __ATOMIC_RELEASE);
}

/* 0 once the event is set, COOPERATIVE_WAIT_TIMEOUT when the timeout (ms) expires first */
AW_EXPORT_MEMBER(msvcrt, "?wait@event@Concurrency@@QEAA_KI@Z", "?wait@event@Concurrency@@QAEII@Z", size_t,
                 aw_event_wait, (cr_event * e, unsigned ms))
{
    tl_attached = 1;
    if (__atomic_load_n(&e->set, __ATOMIC_ACQUIRE))
        return 0;
    if (ms == 0)
        return COOPERATIVE_WAIT_TIMEOUT;
    int64_t deadline = deadline_of(ms);
    size_t r = 0;
    __atomic_add_fetch(&e->waiters, 1, __ATOMIC_ACQ_REL);
    block_begin();
    while (!__atomic_load_n(&e->set, __ATOMIC_ACQUIRE)) {
        if (fx_wait(&e->set, 0, deadline) == ETIMEDOUT && !__atomic_load_n(&e->set, __ATOMIC_ACQUIRE)) {
            r = COOPERATIVE_WAIT_TIMEOUT;
            break;
        }
    }
    block_end();
    __atomic_sub_fetch(&e->waiters, 1, __ATOMIC_ACQ_REL);
    return r;
}

/* ---- _Condition_variable (x64 64 bytes, x86 36) ---------------------------------------------------------- */
typedef struct {
    volatile int seq;
    volatile int waiters;
} cr_cond;

AW_EXPORT_MEMBER(msvcrt, "??0_Condition_variable@details@Concurrency@@QEAA@XZ",
                 "??0_Condition_variable@details@Concurrency@@QAE@XZ", cr_cond *, aw_cond_ctor, (cr_cond * c))
{
    c->seq = 0;
    c->waiters = 0;
    return c;
}

AW_EXPORT_MEMBER(msvcrt, "??1_Condition_variable@details@Concurrency@@QEAA@XZ",
                 "??1_Condition_variable@details@Concurrency@@QAE@XZ", void, aw_cond_dtor, (cr_cond * c))
{
    (void)c;
}

/* releases the lock, sleeps until notified (or the deadline), takes the lock again; 1 = notified */
static int cond_wait(cr_cond *c, critical_section *cs, int64_t deadline)
{
    tl_attached = 1;
    int s = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
    __atomic_add_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    lk_release(&cs->lk);
    int notified = 1;
    block_begin();
    while (__atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) == s) {
        if (fx_wait(&c->seq, s, deadline) == ETIMEDOUT) {
            notified = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) != s;
            break;
        }
    }
    block_end();
    __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    lk_acquire_until(&cs->lk, -1);
    return notified;
}

AW_EXPORT_MEMBER(msvcrt, "?wait@_Condition_variable@details@Concurrency@@QEAAXAEAVcritical_section@3@@Z",
                 "?wait@_Condition_variable@details@Concurrency@@QAEXAAVcritical_section@3@@Z", void, aw_cond_wait,
                 (cr_cond * c, critical_section *cs))
{
    cond_wait(c, cs, -1);
}

AW_EXPORT_MEMBER(msvcrt, "?wait_for@_Condition_variable@details@Concurrency@@QEAA_NAEAVcritical_section@3@I@Z",
                 "?wait_for@_Condition_variable@details@Concurrency@@QAE_NAAVcritical_section@3@I@Z", BYTE,
                 aw_cond_wait_for, (cr_cond * c, critical_section *cs, unsigned ms))
{
    return (BYTE)cond_wait(c, cs, deadline_of(ms));
}

AW_EXPORT_MEMBER(msvcrt, "?notify_one@_Condition_variable@details@Concurrency@@QEAAXXZ",
                 "?notify_one@_Condition_variable@details@Concurrency@@QAEXXZ", void, aw_cond_notify_one, (cr_cond * c))
{
    __atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&c->waiters, __ATOMIC_ACQUIRE))
        fx_wake(&c->seq, 1);
}

AW_EXPORT_MEMBER(msvcrt, "?notify_all@_Condition_variable@details@Concurrency@@QEAAXXZ",
                 "?notify_all@_Condition_variable@details@Concurrency@@QAEXXZ", void, aw_cond_notify_all, (cr_cond * c))
{
    __atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&c->waiters, __ATOMIC_ACQUIRE))
        fx_wake(&c->seq, INT_MAX);
}

/* ---- _RefCounter objects: { vftable; long refcount } with slot 0 the scalar deleting destructor and
 * slot 1 _Destroy, which compiled inline _Release() calls when the count reaches 0 ------------------------ */
typedef struct {
    void *const *vt;
    volatile int32_t refs;
} refcounted;

typedef void(AW_THISCALL *destroy_fn)(void *);

static void ref_add(void *o) { __atomic_add_fetch(&((refcounted *)o)->refs, 1, __ATOMIC_ACQ_REL); }

static void ref_release(void *o)
{
    refcounted *r = o;
    if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0)
        ((destroy_fn)r->vt[1])(r);
}

/* ---- cancellation token states { vftable; refcount; long canceled; ... } ------------------------------- */
typedef struct registration registration;
typedef struct {
    void *const *vt;
    volatile int32_t refs;
#if !AW_X86
    int32_t pad;
#endif
    volatile int32_t canceled; /* _M_stateFlag (x64 0x10, x86 8): read inline by _IsCanceled() */
    cr_lock lock;
    registration *head;     /* callbacks not run yet */
} token_state;
_Static_assert(sizeof(token_state) <= (AW_X86 ? 60 : 0x70), "_CancellationTokenState size");
_Static_assert(__builtin_offsetof(token_state, canceled) == 2 * sizeof(void *), "_M_stateFlag offset");

struct registration {
    void *const *vt;
    volatile int32_t refs;
    volatile int state; /* REG_* */
    DWORD exec_tid;     /* thread running the callback */
    token_state *token;
    registration *next, *prev;
    void(AWCDECL *cb)(void *);
    void *data;
};
enum { REG_LISTED, REG_RUNNING, REG_DONE };

static volatile int reg_seq; /* bumped when a callback finishes */

static void *AW_THISCALL reg_sdd(registration *r, unsigned flags)
{
    if (flags & 1)
        free(r);
    return r;
}
static void AW_THISCALL reg_destroy(registration *r) { reg_sdd(r, 1); }
static void *reg_vt_full[3];

static void reg_run(registration *r)
{
    r->exec_tid = aw_current_tid();
    __atomic_store_n(&r->state, REG_RUNNING, __ATOMIC_RELEASE);
    r->cb(r->data);
    __atomic_store_n(&r->state, REG_DONE, __ATOMIC_RELEASE);
    __atomic_add_fetch(&reg_seq, 1, __ATOMIC_RELEASE);
    fx_wake(&reg_seq, INT_MAX);
    ref_release(r); /* the list's reference */
}

/* the token keeps a reference to every listed registration; a token already canceled runs the
 * callback at once */
static void token_register(token_state *t, registration *r)
{
    r->state = REG_LISTED;
    r->token = t;
    ref_add(r);
    if (!__atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE)) {
        lk_acquire_until(&t->lock, -1);
        if (!t->canceled) {
            r->prev = NULL;
            r->next = t->head;
            if (t->head)
                t->head->prev = r;
            t->head = r;
            lk_release(&t->lock);
            return;
        }
        lk_release(&t->lock);
    }
    reg_run(r);
}

static registration *token_register_cb(token_state *t, void(AWCDECL *cb)(void *), void *data, int refs)
{
    registration *r = calloc(1, sizeof *r);
    if (!r)
        return NULL;
    if (!reg_vt_full[1]) {
        reg_vt_full[1] = (void *)reg_sdd;
        reg_vt_full[2] = (void *)reg_destroy;
    }
    r->vt = (void *const *)&reg_vt_full[1];
    r->refs = refs;
    r->cb = cb;
    r->data = data;
    token_register(t, r);
    return r;
}

/* removes a registration that has not run; one that is running on another thread is waited for */
static void token_deregister(token_state *t, registration *r)
{
    int unlisted = 0;
    lk_acquire_until(&t->lock, -1);
    if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == REG_LISTED) {
        if (r->prev)
            r->prev->next = r->next;
        else
            t->head = r->next;
        if (r->next)
            r->next->prev = r->prev;
        r->next = r->prev = NULL;
        r->state = REG_DONE;
        unlisted = 1;
    }
    lk_release(&t->lock);
    if (unlisted) {
        ref_release(r);
        return;
    }
    if (r->exec_tid == aw_current_tid())
        return; /* deregistered from inside its own callback */
    for (;;) {
        int s = __atomic_load_n(&reg_seq, __ATOMIC_ACQUIRE);
        int st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st == REG_DONE || st == REG_LISTED)
            break;
        fx_wait(&reg_seq, s, -1);
    }
}

static void token_cancel(token_state *t)
{
    int32_t z = 0;
    if (!__atomic_compare_exchange_n(&t->canceled, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    lk_acquire_until(&t->lock, -1);
    registration *list = t->head;
    t->head = NULL;
    for (registration *r = list; r; r = r->next)
        r->state = REG_RUNNING; /* claimed: a concurrent deregister now waits for it */
    lk_release(&t->lock);
    while (list) {
        registration *r = list;
        list = r->next;
        r->next = r->prev = NULL;
        reg_run(r);
    }
}

static void *AW_THISCALL token_sdd(token_state *t, unsigned flags);
static void AW_THISCALL token_destroy_v(token_state *t);
static void *token_vt_full[3];

static token_state *token_init(token_state *t)
{
    if (!token_vt_full[1]) {
        token_vt_full[1] = (void *)token_sdd;
        token_vt_full[2] = (void *)token_destroy_v;
    }
    t->vt = (void *const *)&token_vt_full[1];
    t->refs = 1;
#if !AW_X86
    t->pad = 0;
#endif
    t->canceled = 0;
    t->lock.state = 0;
    t->lock.owner = 0;
    t->head = NULL;
    return t;
}

/* the callbacks still listed lose the token's reference */
static void token_fini(token_state *t)
{
    registration *r = t->head;
    t->head = NULL;
    while (r) {
        registration *n = r->next;
        r->state = REG_DONE;
        ref_release(r);
        r = n;
    }
}

static void *AW_THISCALL token_sdd(token_state *t, unsigned flags)
{
    token_fini(t);
    if (flags & 1)
        free(t);
    return t;
}
static void AW_THISCALL token_destroy_v(token_state *t) { token_sdd(t, 1); }

AW_EXPORT_MEMBER(msvcrt, "??0_CancellationTokenState@details@Concurrency@@AEAA@XZ",
                 "??0_CancellationTokenState@details@Concurrency@@AAE@XZ", token_state *, aw_token_ctor,
                 (token_state * t))
{
    return token_init(t);
}

AW_EXPORT_MEMBER(msvcrt, "??1_CancellationTokenState@details@Concurrency@@UEAA@XZ",
                 "??1_CancellationTokenState@details@Concurrency@@UAE@XZ", void, aw_token_dtor, (token_state * t))
{
    token_fini(t);
}

AW_EXPORT_MEMBER(msvcrt, "?_Destroy@_CancellationTokenState@details@Concurrency@@EEAAXXZ",
                 "?_Destroy@_CancellationTokenState@details@Concurrency@@EAEXXZ", void, aw_token_destroy,
                 (token_state * t))
{
    token_sdd(t, 1);
}

AW_EXPORT_FN(msvcrt, "?_NewTokenState@_CancellationTokenState@details@Concurrency@@SAPEAV123@XZ",
             "?_NewTokenState@_CancellationTokenState@details@Concurrency@@SAPAV123@XZ", token_state *,
             aw_token_new, (void))
{
    token_state *t = malloc(AW_X86 ? 60 : 0x70);
    return t ? token_init(t) : NULL;
}

AW_EXPORT_MEMBER(msvcrt, "?_Cancel@_CancellationTokenState@details@Concurrency@@QEAAXXZ",
                 "?_Cancel@_CancellationTokenState@details@Concurrency@@QAEXXZ", void, aw_token_cancel,
                 (token_state * t))
{
    token_cancel(t);
}

AW_EXPORT_MEMBER(msvcrt,
                 "?_RegisterCallback@_CancellationTokenState@details@Concurrency@@QEAAPEAV_CancellationTokenRegistration@23@P6AXPEAX@Z0H@Z",
                 "?_RegisterCallback@_CancellationTokenState@details@Concurrency@@QAEPAV_CancellationTokenRegistration@23@P6AXPAX@Z0H@Z",
                 registration *, aw_token_register_cb,
                 (token_state * t, void(AWCDECL *cb)(void *), void *data, int initial_refs))
{
    return token_register_cb(t, cb, data, initial_refs);
}

AW_EXPORT_MEMBER(msvcrt,
                 "?_RegisterCallback@_CancellationTokenState@details@Concurrency@@QEAAXPEAV_CancellationTokenRegistration@23@@Z",
                 "?_RegisterCallback@_CancellationTokenState@details@Concurrency@@QAEXPAV_CancellationTokenRegistration@23@@Z",
                 void, aw_token_register, (token_state * t, registration *r))
{
    token_register(t, r);
}

AW_EXPORT_MEMBER(msvcrt,
                 "?_DeregisterCallback@_CancellationTokenState@details@Concurrency@@QEAAXPEAV_CancellationTokenRegistration@23@@Z",
                 "?_DeregisterCallback@_CancellationTokenState@details@Concurrency@@QAEXPAV_CancellationTokenRegistration@23@@Z",
                 void, aw_token_deregister, (token_state * t, registration *r))
{
    token_deregister(t, r);
}

/* ---- task collections ------------------------------------------------------------------------------- */
/* _UnrealizedChore : _Chore, _AllocBase (the PPL builds it inline):
 * { vftable; m_pFunction; _M_pTaskCollection; _M_pChoreFunction; bool owns lifetime; bool detached } */
struct chore {
    void *const *vt;
    void(AWCDECL *fn)(chore *);
    tc *coll;
    void(AWCDECL *invoke)(chore *);
    BYTE runtime_owns;
    BYTE detached;
};

typedef struct async_tc async_tc;
/* the runtime's _TaskCollection (MSVC's is larger: x64 0xd8 bytes) */
struct tc {
    volatile int pending;    /* chores scheduled and not finished */
    volatile int canceled;
    async_tc *owner;         /* the _AsyncTaskCollection this one is part of */
    token_state *token;      /* a valid token the collection follows, or NULL */
    registration *token_reg;
};

/* _AsyncTaskCollection : _RefCounterBase { vftable; refcount; _TaskCollection } */
struct async_tc {
    void *const *vt;
    volatile int32_t refs;
    tc coll;
};
_Static_assert(__builtin_offsetof(async_tc, coll) == 2 * sizeof(void *), "_AsyncTaskCollection layout");

typedef void *(AW_THISCALL *sdd_fn)(void *, unsigned);

static void AWCDECL chore_invoke(chore *c) { c->fn(c); }

static void AWCDECL tc_cancel_via_token(void *p);

static void tc_init(tc *t, token_state *token)
{
    t->pending = 0;
    t->canceled = 0;
    t->owner = NULL;
    t->token = NULL;
    t->token_reg = NULL;
    if (TOKEN_VALID(token)) {
        ref_add(token);
        t->token = token;
        t->token_reg = token_register_cb(token, tc_cancel_via_token, t, 1);
    }
}

static void tc_fini(tc *t)
{
    if (t->token) {
        if (t->token_reg) {
            token_deregister(t->token, t->token_reg);
            ref_release(t->token_reg);
        }
        ref_release(t->token);
        t->token = NULL;
        t->token_reg = NULL;
    }
}

static void tc_cancel(tc *t) { __atomic_store_n(&t->canceled, 1, __ATOMIC_RELEASE); }

static void AWCDECL tc_cancel_via_token(void *p) { tc_cancel(p); }

/* runs one chore of `t` on this thread (skipped when the collection is canceled), then completes it.
 * The chore is deleted (Concurrency::Free through its deleting destructor) when the runtime owns it;
 * each chore of an _AsyncTaskCollection holds one reference to it, dropped here. */
static void run_chore(tc *t, chore *c)
{
    async_tc *owner = t->owner;
    BYTE owns = c->runtime_owns;
    if (!__atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE)) {
        tc *saved = tl_cur_tc;
        tl_cur_tc = t;
        c->fn(c);
        tl_cur_tc = saved;
    }
    if (owns)
        ((sdd_fn)c->vt[0])(c, 1);
    __atomic_sub_fetch(&t->pending, 1, __ATOMIC_ACQ_REL); /* t may be gone after this unless owned */
    done_signal();
    if (owner)
        ref_release(owner);
}

static void run_work(work *w)
{
    if (w->coll) {
        run_chore(w->coll, w->ch);
    } else {
        tc *saved = tl_cur_tc;
        tl_cur_tc = NULL;
        w->fn(w->arg);
        tl_cur_tc = saved;
    }
    free(w);
}

static int tc_attach(tc *t, chore *c)
{
    if (c->coll) {
        msvcp_throw_later(MX_CR_INVALID_MULTIPLE_SCHEDULING, "Chore scheduled multiple times", 0);
        return 0;
    }
    c->coll = t;
    c->invoke = chore_invoke;
    __atomic_add_fetch(&t->pending, 1, __ATOMIC_ACQ_REL);
    return 1;
}

static void tc_schedule(tc *t, chore *c)
{
    if (!tc_attach(t, c))
        return;
    work *w = calloc(1, sizeof *w);
    if (!w) {
        run_chore(t, c); /* no memory for a queue entry: run it now */
        return;
    }
    w->coll = t;
    w->ch = c;
    pool_push(w);
}

/* takes a queued, not started chore of `t` off the queue */
static work *steal_from(tc *t)
{
    work *w;
    pthread_mutex_lock(&pool_mx);
    for (w = wq_head; w; w = w->next)
        if (w->coll == t)
            break;
    if (w) {
        if (w->prev)
            w->prev->next = w->next;
        else
            wq_head = w->next;
        if (w->next)
            w->next->prev = w->prev;
        else
            wq_tail = w->prev;
    }
    pthread_mutex_unlock(&pool_mx);
    return w;
}

static int tc_run_and_wait(tc *t, chore *c)
{
    tl_attached = 1;
    if (c && tc_attach(t, c))
        run_chore(t, c);
    for (;;) {
        work *w;
        while ((w = steal_from(t)))
            run_work(w);
        int s = __atomic_load_n(&done_seq, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) == 0)
            break;
        __atomic_add_fetch(&done_waiters, 1, __ATOMIC_ACQ_REL);
        block_begin();
        if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) != 0)
            fx_wait(&done_seq, s, now_ms() + 50); /* bounded: new chores may need stealing */
        block_end();
        __atomic_sub_fetch(&done_waiters, 1, __ATOMIC_ACQ_REL);
    }
    if (!__atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE))
        return TC_COMPLETED;
    /* a canceled collection is reusable after the wait, unless its token stays canceled */
    if (!t->token || !t->token->canceled)
        __atomic_store_n(&t->canceled, 0, __ATOMIC_RELEASE);
    return TC_CANCELED;
}

AW_EXPORT_MEMBER(msvcrt, "??0_TaskCollection@details@Concurrency@@QEAA@XZ", "??0_TaskCollection@details@Concurrency@@QAE@XZ",
                 tc *, aw_tc_ctor, (tc * t))
{
    tc_init(t, NULL);
    return t;
}

AW_EXPORT_MEMBER(msvcrt, "??0_TaskCollection@details@Concurrency@@QEAA@PEAV_CancellationTokenState@12@@Z",
                 "??0_TaskCollection@details@Concurrency@@QAE@PAV_CancellationTokenState@12@@Z", tc *,
                 aw_tc_ctor_token, (tc * t, token_state *token))
{
    tc_init(t, token);
    return t;
}

/* the destructor waits for the chores still running, like ConcRT's */
AW_EXPORT_MEMBER(msvcrt, "??1_TaskCollection@details@Concurrency@@QEAA@XZ", "??1_TaskCollection@details@Concurrency@@QAE@XZ",
                 void, aw_tc_dtor, (tc * t))
{
    if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE))
        tc_run_and_wait(t, NULL);
    tc_fini(t);
}

AW_EXPORT_MEMBER_THROWING(msvcrt, "?_Schedule@_TaskCollection@details@Concurrency@@QEAAXPEAV_UnrealizedChore@23@@Z",
                          "?_Schedule@_TaskCollection@details@Concurrency@@QAEXPAV_UnrealizedChore@23@@Z", void,
                          aw_tc_schedule, (tc * t, chore *c))
{
    tc_schedule(t, c);
}

/* the location hint is ignored: the pool has no placement */
AW_EXPORT_MEMBER_THROWING(msvcrt,
                          "?_Schedule@_TaskCollection@details@Concurrency@@QEAAXPEAV_UnrealizedChore@23@PEAVlocation@3@@Z",
                          "?_Schedule@_TaskCollection@details@Concurrency@@QAEXPAV_UnrealizedChore@23@PAVlocation@3@@Z",
                          void, aw_tc_schedule_loc, (tc * t, chore *c, void *loc))
{
    (void)loc;
    tc_schedule(t, c);
}

/* runs `c` (if any) inline, then waits for every chore of the collection: _Completed or _Canceled.
 * x86: __stdcall member (`this` on the stack), the one ConcRT export that is not __thiscall. */
#if AW_X86
int WINAPI aw_tc_run_and_wait_impl(tc *t, chore *c);
AW_EXPORT_THROWING_CC(msvcrt, WINAPI,
                      "?_RunAndWait@_TaskCollection@details@Concurrency@@QAG?AW4_TaskCollectionStatus@23@PAV_UnrealizedChore@23@@Z",
                      int, aw_tc_run_and_wait, (tc * t, chore *c))
#else
AW_EXPORT_MEMBER_THROWING(msvcrt,
                          "?_RunAndWait@_TaskCollection@details@Concurrency@@QEAA?AW4_TaskCollectionStatus@23@PEAV_UnrealizedChore@23@@Z",
                          "", int, aw_tc_run_and_wait, (tc * t, chore *c))
#endif
{
    return tc_run_and_wait(t, c);
}

AW_EXPORT_MEMBER(msvcrt, "?_Cancel@_TaskCollection@details@Concurrency@@QEAAXXZ",
                 "?_Cancel@_TaskCollection@details@Concurrency@@QAEXXZ", void, aw_tc_cancel, (tc * t))
{
    tc_cancel(t);
}

AW_EXPORT_MEMBER(msvcrt, "?_IsCanceling@_TaskCollection@details@Concurrency@@QEAA_NXZ",
                 "?_IsCanceling@_TaskCollection@details@Concurrency@@QAE_NXZ", BYTE, aw_tc_is_canceling, (tc * t))
{
    return __atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE) != 0;
}

static void *AW_THISCALL async_sdd(async_tc *a, unsigned flags)
{
    tc_fini(&a->coll);
    if (flags & 1)
        free(a);
    return a;
}
static void AW_THISCALL async_destroy_v(async_tc *a) { async_sdd(a, 1); }
static void *async_vt_full[3];

AW_EXPORT_FN(msvcrt, "?_NewCollection@_AsyncTaskCollection@details@Concurrency@@SAPEAV123@PEAV_CancellationTokenState@23@@Z",
             "?_NewCollection@_AsyncTaskCollection@details@Concurrency@@SAPAV123@PAV_CancellationTokenState@23@@Z",
             async_tc *, aw_async_new, (token_state * token))
{
    async_tc *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    if (!async_vt_full[1]) {
        async_vt_full[1] = (void *)async_sdd;
        async_vt_full[2] = (void *)async_destroy_v;
    }
    a->vt = (void *const *)&async_vt_full[1];
    a->refs = 1;
    tc_init(&a->coll, token);
    a->coll.owner = a;
    return a;
}

AW_EXPORT_MEMBER(msvcrt, "?_Destroy@_AsyncTaskCollection@details@Concurrency@@EEAAXXZ",
                 "?_Destroy@_AsyncTaskCollection@details@Concurrency@@EAEXXZ", void, aw_async_destroy, (async_tc * a))
{
    async_sdd(a, 1);
}

/* ---- scheduler queries and lightweight tasks ------------------------------------------------------------ */
static void schedule_task(void(AWCDECL *fn)(void *), void *arg)
{
    work *w = calloc(1, sizeof *w);
    if (!w) {
        msvcp_throw_later(MX_BAD_ALLOC, "bad allocation", 0);
        return;
    }
    w->fn = fn;
    w->arg = arg;
    pool_push(w);
}

AW_EXPORT_FN_THROWING(msvcrt, "?_ScheduleTask@_CurrentScheduler@details@Concurrency@@SAXP6AXPEAX@Z0@Z",
                      "?_ScheduleTask@_CurrentScheduler@details@Concurrency@@SAXP6AXPAX@Z0@Z", void, aw_cur_schedule_task,
                      (void(AWCDECL *fn)(void *), void *arg))
{
    schedule_task(fn, arg);
}

AW_EXPORT_FN_THROWING(msvcrt, "?ScheduleTask@CurrentScheduler@Concurrency@@SAXP6AXPEAX@Z0@Z",
                      "?ScheduleTask@CurrentScheduler@Concurrency@@SAXP6AXPAX@Z0@Z", void, aw_cur_schedule_task_pub,
                      (void(AWCDECL *fn)(void *), void *arg))
{
    schedule_task(fn, arg);
}

/* the processors of the scheduler this thread uses; -1 when the thread is attached to none */
AW_EXPORT_FN(msvcrt, "?GetNumberOfVirtualProcessors@CurrentScheduler@Concurrency@@SAIXZ",
             "?GetNumberOfVirtualProcessors@CurrentScheduler@Concurrency@@SAIXZ", unsigned, aw_cur_nvp, (void))
{
    return tl_attached ? ncpu() : (unsigned)-1;
}

AW_EXPORT_FN(msvcrt, "?_GetNumberOfVirtualProcessors@_CurrentScheduler@details@Concurrency@@SAIXZ",
             "?_GetNumberOfVirtualProcessors@_CurrentScheduler@details@Concurrency@@SAIXZ", unsigned, aw_cur_nvp2, (void))
{
    tl_attached = 1; /* the internal form attaches the default scheduler */
    return ncpu();
}

AW_EXPORT_FN(msvcrt, "?_GetConcurrency@details@Concurrency@@YAIXZ", "?_GetConcurrency@details@Concurrency@@YAIXZ",
             unsigned, aw_get_concurrency, (void))
{
    return ncpu();
}

AW_EXPORT_FN(msvcrt, "?IsCurrentTaskCollectionCanceling@Context@Concurrency@@SA_NXZ",
             "?IsCurrentTaskCollectionCanceling@Context@Concurrency@@SA_NXZ", BYTE, aw_cur_tc_canceling, (void))
{
    tc *t = tl_cur_tc;
    return t && __atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE);
}

/* begin != 0: the thread is about to block outside ConcRT, so the pool may run one more worker */
AW_EXPORT_FN(msvcrt, "?_Oversubscribe@_Context@details@Concurrency@@SAX_N@Z",
             "?_Oversubscribe@_Context@details@Concurrency@@SAX_N@Z", void, aw_oversubscribe, (BYTE begin))
{
    tl_attached = 1;
    pthread_mutex_lock(&pool_mx);
    if (begin) {
        tl_oversub++;
        n_oversub++;
        pool_grow_locked();
    } else if (tl_oversub > 0) {
        tl_oversub--;
        n_oversub--;
    }
    pthread_mutex_unlock(&pool_mx);
}

/* the inline nesting depth of the current context (read and updated by the PPL inline) */
AW_EXPORT_FN(msvcrt, "?_GetCurrentInlineDepth@_StackGuard@details@Concurrency@@CAAEA_KXZ",
             "?_GetCurrentInlineDepth@_StackGuard@details@Concurrency@@CAAAIXZ", size_t *, aw_inline_depth, (void))
{
    tl_attached = 1;
    return &tl_inline_depth;
}

/* an exception of a PPL task was never observed: ConcRT fails fast */
AW_EXPORT_FN(msvcrt, "?_ReportUnobservedException@details@Concurrency@@YAXXZ",
             "?_ReportUnobservedException@details@Concurrency@@YAXXZ", void, aw_report_unobserved, (void))
{
    aw_log("concrt: unobserved task exception, terminating (fail fast)\n");
    __aw_kernel32_TerminateProcess((HANDLE)(intptr_t)-1, 0xC0000409); /* STATUS_STACK_BUFFER_OVERRUN */
}

/* ETW tracing of the Agents library: there is no ETW session to receive the events */
void AWCDECL aw_trace_agents(int type, int64_t id, ...);
AW_EXPORT_ASM(msvcrt, MN("?_Trace_agents@Concurrency@@YAXW4Agents_EventType@1@_JZZ",
                         "?_Trace_agents@Concurrency@@YAXW4Agents_EventType@1@_JZZ"), aw_trace_agents);
void AWCDECL aw_trace_agents(int type, int64_t id, ...)
{
    (void)type, (void)id;
}

AW_EXPORT_FN(msvcrt, "?Log2@details@Concurrency@@YAK_K@Z", "?Log2@details@Concurrency@@YAKI@Z", uint32_t, aw_log2,
             (size_t v))
{
    return v ? (uint32_t)((sizeof(size_t) * 8 - 1) - (unsigned)__builtin_clzl(v)) : 0;
}

/* Concurrency::Alloc / Free: the runtime heap (bad_alloc when it is exhausted) */
AW_EXPORT_FN_THROWING(msvcrt, "?Alloc@Concurrency@@YAPEAX_K@Z", "?Alloc@Concurrency@@YAPAXI@Z", void *, aw_concrt_alloc,
                      (size_t n))
{
    void *p = malloc(n ? n : 1);
    if (!p)
        msvcp_throw_later(MX_BAD_ALLOC, "bad allocation", 0);
    return p;
}

AW_EXPORT_FN(msvcrt, "?Free@Concurrency@@YAXPEAX@Z", "?Free@Concurrency@@YAXPAX@Z", void, aw_concrt_free, (void *p))
{
    free(p);
}

/* ---- exception classes: std::exception { vftable; what; do_free } with the class's own vftable ------- */
static void *cr_exc_init(void *e, int cls, const char *msg)
{
    aw_std_exception_init(e, msg, msg != NULL);
    *(void *const **)e = msvcp_exc_vtable(cls);
    return e;
}

#define CR_EXC(cls, id)                                                                                    \
    AW_EXPORT_MEMBER(msvcrt, "??0" #cls "@Concurrency@@QEAA@XZ", "??0" #cls "@Concurrency@@QAE@XZ", void *,     \
                     aw_cr_##cls##_ctor, (void *e))                                                         \
    {                                                                                                       \
        return cr_exc_init(e, id, NULL);                                                                    \
    }                                                                                                       \
    AW_EXPORT_MEMBER(msvcrt, "??0" #cls "@Concurrency@@QEAA@PEBD@Z", "??0" #cls "@Concurrency@@QAE@PBD@Z",      \
                     void *, aw_cr_##cls##_ctor_msg, (void *e, const char *msg))                            \
    {                                                                                                       \
        return cr_exc_init(e, id, msg);                                                                     \
    }

CR_EXC(improper_lock, MX_CR_IMPROPER_LOCK)
CR_EXC(invalid_operation, MX_CR_INVALID_OPERATION)
CR_EXC(operation_timed_out, MX_CR_OPERATION_TIMED_OUT)
CR_EXC(invalid_link_target, MX_CR_INVALID_LINK_TARGET)
CR_EXC(message_not_found, MX_CR_MESSAGE_NOT_FOUND)
CR_EXC(bad_target, MX_CR_BAD_TARGET)
CR_EXC(task_canceled, MX_CR_TASK_CANCELED)
CR_EXC(invalid_multiple_scheduling, MX_CR_INVALID_MULTIPLE_SCHEDULING)
