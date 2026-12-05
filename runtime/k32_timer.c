/* kernel32: timers and the thread pool.
 *
 * One timer service thread keeps every armed timer (waitable timers, thread-pool timers and the
 * winmm timeSetEvent timers) and sleeps until the earliest is due. Waitable timers are H_TIMER
 * objects that behave like events (signaled by the service). Thread-pool work, timer and wait
 * callbacks run on pool worker threads (created on demand, at most 64); thread-pool waits are
 * multiplexed over wait-service threads that each watch up to 63 handles with aw_wait_multiple.
 * All callbacks are ms_abi. winmm timers call back on the timer service thread, as on Windows.
 *
 * Lock order: timer_lock -> pool_lock, wait_lock_tp -> pool_lock. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define ERR_INVALID_PARAMETER 87
#define ERR_INVALID_HANDLE 6
#define ERR_NOT_SUPPORTED 50
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_ALREADY_EXISTS 183

extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
extern DWORD aw_wait_multiple(DWORD n, const HANDLE *hs, BOOL all, DWORD ms);
HANDLE WINAPI __aw_kernel32_CreateEventW(void *sa, BOOL manual, BOOL initial, const WCHAR *name);
BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
BOOL WINAPI __aw_kernel32_PulseEvent(HANDLE h);
BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
BOOL WINAPI __aw_kernel32_DuplicateHandle(HANDLE sp, HANDLE src, HANDLE tp, HANDLE *dst, DWORD access, BOOL inherit,
                                         DWORD options);
BOOL WINAPI __aw_kernel32_FreeLibrary(HMODULE m);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static void *failp(DWORD e)
{
    aw_set_last_error(e);
    return NULL;
}

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* FILETIME / LARGE_INTEGER due time to nanoseconds from now: negative is relative, positive
 * is an absolute 100 ns time since 1601 */
static int64_t due_to_rel_ns(int64_t due)
{
    if (due < 0)
        return -due > INT64_MAX / 100 ? INT64_MAX / 2 : -due * 100;
    int64_t d = due - (int64_t)aw_now_filetime();
    return d <= 0 ? 0 : d * 100;
}

/* ===================================================================== */
/* timer service                                                          */
/* ===================================================================== */
enum { K_WAITABLE, K_TPTIMER, K_MM };

struct tmr {
    struct tmr *next; /* armed list */
    int kind;
    int armed;
    int64_t due, period; /* monotonic ns, ns */
    void *obj;           /* K_WAITABLE: aw_object; K_TPTIMER: struct tp_timer; K_MM: struct mm */
};

struct mm {
    struct tmr t;
    struct mm *next;
    UINT id;
    void *cb;
    DWORD_PTR user;
    UINT flags;
    int running, killed, waiters, dead;
};

static pthread_mutex_t timer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t timer_cv;     /* wakes the service thread */
static pthread_cond_t timer_done_cv; /* a winmm callback finished */
static struct tmr *armed_list;
static struct mm *mm_list;
static int service_started;
static DWORD service_tid;
static UINT next_mm_id = 1;

static void tp_enqueue_timer(void *tpt); /* thread pool, below */
static void mm_dispatch(struct mm *m);

static void timer_unlink(struct tmr *t)
{
    for (struct tmr **p = &armed_list; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    t->armed = 0;
}

/* under timer_lock */
static void timer_arm(struct tmr *t, int64_t rel_ns, int64_t period_ns)
{
    if (t->armed)
        timer_unlink(t);
    t->due = mono_ns() + rel_ns;
    t->period = period_ns;
    t->armed = 1;
    t->next = armed_list;
    armed_list = t;
    pthread_cond_signal(&timer_cv);
}

static DWORD AWCALL timer_service(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&timer_lock);
    service_tid = aw_current_tid();
    for (;;) {
        int64_t now = mono_ns();
        struct tmr *due = NULL, *next = NULL;
        for (struct tmr *t = armed_list; t; t = t->next) {
            if (!due || t->due < due->due)
                due = t;
        }
        if (!due) {
            pthread_cond_wait(&timer_cv, &timer_lock);
            continue;
        }
        if (due->due > now) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t rel = due->due - now;
            ts.tv_sec += rel / 1000000000;
            ts.tv_nsec += rel % 1000000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&timer_cv, &timer_lock, &ts);
            continue;
        }
        (void)next;
        struct tmr *t = due;
        if (t->period > 0) {
            t->due += t->period;
            if (t->due < now)
                t->due = now + t->period;
        } else {
            timer_unlink(t);
        }
        switch (t->kind) {
        case K_WAITABLE:
            aw_obj_signal(t->obj);
            break;
        case K_TPTIMER:
            tp_enqueue_timer(t->obj);
            break;
        case K_MM:
            mm_dispatch(t->obj);
            break;
        }
    }
    return 0;
}

/* under timer_lock */
static int ensure_service(void)
{
    if (service_started)
        return 1;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&timer_cv, &ca);
    pthread_cond_init(&timer_done_cv, NULL);
    pthread_condattr_destroy(&ca);
    if (!aw_create_thread(timer_service, NULL, 0, 0, NULL)) /* the handle stays open: the thread never ends */
        return 0;
    service_started = 1;
    return 1;
}

/* ===================================================================== */
/* waitable timers                                                        */
/* ===================================================================== */
void aw_timer_close(aw_object *o)
{
    struct tmr *t = *aw_obj_ext(o);
    *aw_obj_ext(o) = NULL;
    if (!t)
        return;
    pthread_mutex_lock(&timer_lock);
    if (t->armed)
        timer_unlink(t);
    pthread_mutex_unlock(&timer_lock);
    free(t);
}

API(kernel32, HANDLE, CreateWaitableTimerExW, (void *sa, const WCHAR *name, DWORD flags, DWORD access))
{
    (void)sa;
    (void)name; /* timers are not shared by name */
    (void)access;
    aw_object *o = aw_object_new(H_TIMER);
    struct tmr *t = calloc(1, sizeof *t);
    if (!o || !t) {
        free(o);
        free(t);
        return failp(ERR_NOT_ENOUGH_MEMORY);
    }
    t->kind = K_WAITABLE;
    t->obj = o;
    *aw_obj_ext(o) = t;
    aw_obj_set_manual_reset(o, (flags & 1) != 0); /* CREATE_WAITABLE_TIMER_MANUAL_RESET */
    HANDLE h = aw_handle_alloc(H_TIMER, o);
    if (!h) {
        free(t);
        free(o);
        return failp(ERR_NOT_ENOUGH_MEMORY);
    }
    aw_set_last_error(0);
    return h;
}

API(kernel32, HANDLE, CreateWaitableTimerW, (void *sa, BOOL manual, const WCHAR *name))
{
    return __aw_kernel32_CreateWaitableTimerExW(sa, name, manual ? 1 : 0, 0x1f0003);
}

API(kernel32, HANDLE, CreateWaitableTimerA, (void *sa, BOOL manual, const char *name))
{
    WCHAR *w = name ? aw_u2w(name, -1) : NULL;
    HANDLE h = __aw_kernel32_CreateWaitableTimerExW(sa, w, manual ? 1 : 0, 0x1f0003);
    free(w);
    return h;
}

API(kernel32, BOOL, SetWaitableTimerEx,
    (HANDLE h, const int64_t *due, LONG period, void *completion, void *arg, void *reason, ULONG tolerable))
{
    (void)arg;
    (void)reason;
    (void)tolerable;
    aw_object *o = aw_handle_get(h, H_TIMER);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!due || period < 0)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (completion) /* a completion routine runs as an APC on the calling thread: no APC queue here */
        return fail(ERR_NOT_SUPPORTED), FALSE;
    struct tmr *t = *aw_obj_ext(o);
    pthread_mutex_lock(&timer_lock);
    if (!ensure_service()) {
        pthread_mutex_unlock(&timer_lock);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    aw_obj_reset(o);
    timer_arm(t, due_to_rel_ns(*due), (int64_t)period * 1000000);
    pthread_mutex_unlock(&timer_lock);
    return TRUE;
}

API(kernel32, BOOL, SetWaitableTimer,
    (HANDLE h, const int64_t *due, LONG period, void *completion, void *arg, BOOL resume))
{
    (void)resume;
    return __aw_kernel32_SetWaitableTimerEx(h, due, period, completion, arg, NULL, 0);
}

API(kernel32, BOOL, CancelWaitableTimer, (HANDLE h))
{
    aw_object *o = aw_handle_get(h, H_TIMER);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    struct tmr *t = *aw_obj_ext(o);
    pthread_mutex_lock(&timer_lock);
    if (t->armed)
        timer_unlink(t);
    pthread_mutex_unlock(&timer_lock);
    return TRUE;
}

/* ===================================================================== */
/* winmm timeSetEvent / timeKillEvent (exported from winmm)               */
/* ===================================================================== */
/* under timer_lock; the callback runs unlocked */
static void mm_dispatch(struct mm *m)
{
    m->running = 1;
    int oneshot = m->t.period == 0;
    pthread_mutex_unlock(&timer_lock);
    if (m->flags & 0x30) { /* TIME_CALLBACK_EVENT_SET / PULSE */
        if (m->flags & 0x20)
            __aw_kernel32_PulseEvent((HANDLE)m->cb);
        else
            __aw_kernel32_SetEvent((HANDLE)m->cb);
    } else if (m->cb) {
        ((void(AWCALL *)(UINT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR))m->cb)(m->id, 0, m->user, 0, 0);
    }
    pthread_mutex_lock(&timer_lock);
    m->running = 0;
    if (m->killed || oneshot) {
        for (struct mm **p = &mm_list; *p; p = &(*p)->next)
            if (*p == m) {
                *p = m->next;
                break;
            }
        if (m->t.armed)
            timer_unlink(&m->t);
        if (m->waiters)
            m->dead = 1;
        else
            free(m);
    }
    pthread_cond_broadcast(&timer_done_cv);
}

API(winmm, UINT, timeSetEvent, (UINT delay, UINT res, void *cb, DWORD_PTR user, UINT flags))
{
    (void)res;
    if (!cb || (flags & 0x30) == 0x30)
        return 0;
    struct mm *m = calloc(1, sizeof *m);
    if (!m)
        return 0;
    m->t.kind = K_MM;
    m->t.obj = m;
    m->cb = cb;
    m->user = user;
    m->flags = flags;
    pthread_mutex_lock(&timer_lock);
    if (!ensure_service()) {
        pthread_mutex_unlock(&timer_lock);
        free(m);
        return 0;
    }
    m->id = next_mm_id++;
    if (!next_mm_id)
        next_mm_id = 1;
    m->next = mm_list;
    mm_list = m;
    int64_t ns = (int64_t)delay * 1000000;
    timer_arm(&m->t, ns, (flags & 1) ? (ns ? ns : 1000000) : 0); /* TIME_PERIODIC */
    UINT id = m->id;
    pthread_mutex_unlock(&timer_lock);
    return id;
}

API(winmm, UINT, timeKillEvent, (UINT id))
{
    UINT rc = 11; /* MMSYSERR_INVALPARAM */
    pthread_mutex_lock(&timer_lock);
    for (struct mm *m = mm_list; m; m = m->next)
        if (m->id == id) {
            rc = 0;
            if (m->t.armed)
                timer_unlink(&m->t);
            m->t.period = 0;
            if (!m->running) {
                for (struct mm **p = &mm_list; *p; p = &(*p)->next)
                    if (*p == m) {
                        *p = m->next;
                        break;
                    }
                free(m);
            } else if (service_tid == aw_current_tid()) {
                m->killed = 1; /* from inside its own callback: the service frees it afterwards */
            } else {
                m->killed = 1;
                m->waiters++; /* another thread's callback is running: wait for it to finish */
                while (m->running)
                    pthread_cond_wait(&timer_done_cv, &timer_lock);
                if (--m->waiters == 0 && m->dead)
                    free(m);
            }
            break;
        }
    pthread_mutex_unlock(&timer_lock);
    return rc;
}

/* ===================================================================== */
/* thread pool                                                            */
/* ===================================================================== */
enum { T_WORK = 1, T_TIMER, T_WAIT, T_QTIMER, T_RWAIT, T_SIMPLE };

struct qtimer;
struct tq {
    struct qtimer *timers; /* timer_lock */
    int active;            /* queued + running callbacks of its timers (pool_lock) */
    int deleting, blocking;
    HANDLE done_ev;
};

struct tp_obj {
    int kind;
    void *cb, *ctx;
    int pending; /* queued + running callbacks (pool_lock) */
    int closing;
    struct tq *q;     /* timer queue the callbacks are accounted to (T_QTIMER), else NULL */
    HANDLE done_ev;   /* signaled when a closing object's last callback has returned */
};

struct tp_timer {
    struct tp_obj o;
    struct tmr t;
};

struct tp_wait {
    struct tp_obj o;
    void *grp; /* wait group it is armed in, NULL when not armed */
    int slot;
};

struct tp_item {
    struct tp_item *next;
    struct tp_obj *o;
    DWORD result;
};

struct tp_inst {
    HMODULE free_lib;
};

struct rwait;
static void rwait_rearm(struct rwait *r);
static void tq_callback_done(struct tq *q);

static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t pool_done = PTHREAD_COND_INITIALIZER;
static struct tp_item *q_head, *q_tail;
static int q_len, idle_workers, starting_workers, nworkers;
#define MAX_WORKERS 64

static DWORD AWCALL pool_worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&pool_lock);
    starting_workers--;
    for (;;) {
        while (!q_head) {
            idle_workers++;
            pthread_cond_wait(&pool_cv, &pool_lock);
            idle_workers--;
        }
        struct tp_item *it = q_head;
        q_head = it->next;
        if (!q_head)
            q_tail = NULL;
        q_len--;
        struct tp_obj *o = it->o;
        DWORD result = it->result;
        free(it);
        pthread_mutex_unlock(&pool_lock);

        struct tp_inst inst = {0};
        switch (o->kind) {
        case T_WAIT:
            ((void(AWCALL *)(void *, void *, void *, DWORD))o->cb)(&inst, o->ctx, o, result);
            break;
        case T_QTIMER: /* WAITORTIMERCALLBACK(ctx, TimerOrWaitFired = TRUE) */
            ((void(AWCALL *)(void *, int))o->cb)(o->ctx, 1);
            break;
        case T_RWAIT: /* WAITORTIMERCALLBACK(ctx, TimerOrWaitFired = timed out) */
            ((void(AWCALL *)(void *, int))o->cb)(o->ctx, result == 258);
            rwait_rearm((struct rwait *)o);
            break;
        case T_SIMPLE: /* PTP_SIMPLE_CALLBACK(instance, ctx) */
            ((void(AWCALL *)(void *, void *))o->cb)(&inst, o->ctx);
            break;
        default:
            ((void(AWCALL *)(void *, void *, void *))o->cb)(&inst, o->ctx, o);
        }
        if (inst.free_lib)
            __aw_kernel32_FreeLibrary(inst.free_lib);

        pthread_mutex_lock(&pool_lock);
        if (o->q)
            tq_callback_done(o->q);
        if (--o->pending == 0) {
            pthread_cond_broadcast(&pool_done);
            if (o->closing) {
                HANDLE ev = o->done_ev;
                free(o);
                if (ev)
                    __aw_kernel32_SetEvent(ev);
            }
        }
    }
    return 0;
}

static int pool_enqueue(struct tp_obj *o, DWORD result)
{
    struct tp_item *it = calloc(1, sizeof *it);
    if (!it)
        return 0;
    it->o = o;
    it->result = result;
    pthread_mutex_lock(&pool_lock);
    o->pending++;
    if (o->q)
        o->q->active++;
    if (q_tail)
        q_tail->next = it;
    else
        q_head = it;
    q_tail = it;
    q_len++;
    if (idle_workers > 0) {
        pthread_cond_signal(&pool_cv);
    } else if (starting_workers < q_len && nworkers < MAX_WORKERS) {
        starting_workers++;
        nworkers++;
        if (!aw_create_thread(pool_worker, NULL, 0, 0, NULL)) {
            starting_workers--;
            nworkers--;
        }
    }
    pthread_mutex_unlock(&pool_lock);
    return 1;
}

/* drop queued, not yet started callbacks of o; pool_lock held */
static void pool_cancel_queued(struct tp_obj *o)
{
    struct tp_item **p = &q_head, *prev = NULL;
    while (*p) {
        struct tp_item *it = *p;
        if (it->o == o) {
            *p = it->next;
            if (q_tail == it)
                q_tail = prev;
            q_len--;
            o->pending--;
            if (o->q)
                tq_callback_done(o->q);
            free(it);
        } else {
            prev = it;
            p = &it->next;
        }
    }
    if (o->pending == 0)
        pthread_cond_broadcast(&pool_done);
}

static void pool_wait_obj(struct tp_obj *o, BOOL cancel)
{
    pthread_mutex_lock(&pool_lock);
    if (cancel)
        pool_cancel_queued(o);
    while (o->pending)
        pthread_cond_wait(&pool_done, &pool_lock);
    pthread_mutex_unlock(&pool_lock);
}

/* close: free now if idle, else when the last running callback returns */
static void pool_close_obj(struct tp_obj *o)
{
    pthread_mutex_lock(&pool_lock);
    o->closing = 1;
    if (o->pending == 0)
        free(o);
    pthread_mutex_unlock(&pool_lock);
}

static struct tp_obj *new_obj(int kind, size_t size, void *cb, void *ctx)
{
    struct tp_obj *o = calloc(1, size);
    if (!o) {
        aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    o->kind = kind;
    o->cb = cb;
    o->ctx = ctx;
    return o;
}

/* ---- work ---- */
API(kernel32, void *, CreateThreadpoolWork, (void *cb, void *ctx, void *env))
{
    (void)env;
    if (!cb)
        return failp(ERR_INVALID_PARAMETER);
    return new_obj(T_WORK, sizeof(struct tp_obj), cb, ctx);
}
API(kernel32, void, SubmitThreadpoolWork, (void *work)) { pool_enqueue(work, 0); }
API(kernel32, void, WaitForThreadpoolWorkCallbacks, (void *work, BOOL cancel)) { pool_wait_obj(work, cancel); }
API(kernel32, void, CloseThreadpoolWork, (void *work)) { pool_close_obj(work); }

/* TrySubmitThreadpoolCallback: a one-shot object for a PTP_SIMPLE_CALLBACK (two arguments, not the
 * work callback's three), created closing so the worker frees it when the callback returns */
API(kernel32, BOOL, TrySubmitThreadpoolCallback, (void *cb, void *ctx, void *env))
{
    (void)env;
    if (!cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct tp_obj *o = new_obj(T_SIMPLE, sizeof(struct tp_obj), cb, ctx);
    if (!o)
        return FALSE;
    o->closing = 1;
    if (!pool_enqueue(o, 0)) {
        free(o);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    return TRUE;
}

/* ---- timers ---- */
static void tp_enqueue_timer(void *tpt)
{
    pool_enqueue(tpt, 0);
}

API(kernel32, void *, CreateThreadpoolTimer, (void *cb, void *ctx, void *env))
{
    (void)env;
    if (!cb)
        return failp(ERR_INVALID_PARAMETER);
    struct tp_timer *t = (struct tp_timer *)new_obj(T_TIMER, sizeof *t, cb, ctx);
    if (t) {
        t->t.kind = K_TPTIMER;
        t->t.obj = t;
    }
    return t;
}

API(kernel32, void, SetThreadpoolTimer, (void *timer, const int64_t *due, DWORD period, DWORD window))
{
    (void)window;
    struct tp_timer *t = timer;
    pthread_mutex_lock(&timer_lock);
    if (!due) {
        if (t->t.armed)
            timer_unlink(&t->t);
    } else if (ensure_service()) {
        timer_arm(&t->t, due_to_rel_ns(*due), (int64_t)period * 1000000);
    }
    pthread_mutex_unlock(&timer_lock);
}

API(kernel32, BOOL, IsThreadpoolTimerSet, (void *timer))
{
    struct tp_timer *t = timer;
    pthread_mutex_lock(&timer_lock);
    BOOL r = t->t.armed;
    pthread_mutex_unlock(&timer_lock);
    return r;
}

API(kernel32, void, WaitForThreadpoolTimerCallbacks, (void *timer, BOOL cancel))
{
    struct tp_timer *t = timer;
    if (cancel) {
        pthread_mutex_lock(&timer_lock);
        if (t->t.armed)
            timer_unlink(&t->t);
        pthread_mutex_unlock(&timer_lock);
    }
    pool_wait_obj(&t->o, cancel);
}

API(kernel32, void, CloseThreadpoolTimer, (void *timer))
{
    struct tp_timer *t = timer;
    pthread_mutex_lock(&timer_lock);
    if (t->t.armed)
        timer_unlink(&t->t);
    pthread_mutex_unlock(&timer_lock);
    pool_close_obj(&t->o);
}

/* ---- waits ---- */
#define WG_SLOTS 63

struct wgroup {
    struct wgroup *next;
    HANDLE wake; /* auto-reset event: the slot set changed */
    struct {
        struct tp_wait *w; /* NULL: free */
        HANDLE h;          /* duplicate owned by the group */
        int64_t deadline;  /* monotonic ns, -1 for none */
    } slot[WG_SLOTS];
    HANDLE trash[WG_SLOTS * 2]; /* duplicates of disarmed waits: closed by the group thread */
    int ntrash;
};

static pthread_mutex_t wg_lock = PTHREAD_MUTEX_INITIALIZER;
static struct wgroup *wgroups;

static void wg_disarm(struct tp_wait *w) /* wg_lock held */
{
    struct wgroup *g = w->grp;
    if (!g)
        return;
    if (g->ntrash < (int)(sizeof g->trash / sizeof *g->trash))
        g->trash[g->ntrash++] = g->slot[w->slot].h;
    g->slot[w->slot].w = NULL;
    g->slot[w->slot].h = NULL;
    w->grp = NULL;
    __aw_kernel32_SetEvent(g->wake);
}

static DWORD AWCALL wait_service(void *arg)
{
    struct wgroup *g = arg;
    for (;;) {
        HANDLE hs[WG_SLOTS + 1];
        int idx[WG_SLOTS + 1];
        DWORD n = 1;
        int64_t earliest = -1;
        hs[0] = g->wake;
        pthread_mutex_lock(&wg_lock);
        for (int i = 0; i < g->ntrash; i++)
            __aw_kernel32_CloseHandle(g->trash[i]);
        g->ntrash = 0;
        for (int i = 0; i < WG_SLOTS; i++)
            if (g->slot[i].w) {
                hs[n] = g->slot[i].h;
                idx[n++] = i;
                if (g->slot[i].deadline >= 0 && (earliest < 0 || g->slot[i].deadline < earliest))
                    earliest = g->slot[i].deadline;
            }
        pthread_mutex_unlock(&wg_lock);
        DWORD ms = 0xffffffff;
        if (earliest >= 0) {
            int64_t rel = earliest - mono_ns();
            ms = rel <= 0 ? 0 : (DWORD)((rel + 999999) / 1000000);
        }
        DWORD r = aw_wait_multiple(n, hs, FALSE, ms);
        pthread_mutex_lock(&wg_lock);
        if (r > 0 && r < n) {
            int s = idx[r];
            struct tp_wait *w = g->slot[s].w;
            if (w && g->slot[s].h == hs[r]) { /* still armed with the same handle */
                pool_enqueue(&w->o, 0);
                wg_disarm(w);
            }
        } else if (r == 258) {
            int64_t now = mono_ns();
            for (int i = 0; i < WG_SLOTS; i++)
                if (g->slot[i].w && g->slot[i].deadline >= 0 && g->slot[i].deadline <= now) {
                    struct tp_wait *w = g->slot[i].w;
                    pool_enqueue(&w->o, 258);
                    wg_disarm(w);
                }
        }
        pthread_mutex_unlock(&wg_lock);
    }
    return 0;
}

API(kernel32, void *, CreateThreadpoolWait, (void *cb, void *ctx, void *env))
{
    (void)env;
    if (!cb)
        return failp(ERR_INVALID_PARAMETER);
    return new_obj(T_WAIT, sizeof(struct tp_wait), cb, ctx);
}

/* Arm w on a wait group with dup (a handle the group now owns) and an absolute deadline in
 * monotonic ns or -1. wg_lock held. Returns 0 when no group could take it; dup stays the caller's. */
static int wait_arm_locked(struct tp_wait *w, HANDLE dup, int64_t deadline)
{
    int slot = -1;
    struct wgroup *g = NULL;
    for (struct wgroup *x = wgroups; x && slot < 0; x = x->next)
        for (int i = 0; i < WG_SLOTS; i++)
            if (!x->slot[i].w) {
                g = x;
                slot = i;
                break;
            }
    if (slot < 0) {
        g = calloc(1, sizeof *g);
        if (g) {
            g->wake = __aw_kernel32_CreateEventW(NULL, FALSE, FALSE, NULL);
            g->next = wgroups;
            if (!g->wake || !aw_create_thread(wait_service, g, 0, 0, NULL)) {
                free(g);
                g = NULL;
            } else {
                wgroups = g;
                slot = 0;
            }
        }
    }
    if (!g || slot < 0)
        return 0;
    g->slot[slot].w = w;
    g->slot[slot].h = dup;
    g->slot[slot].deadline = deadline;
    w->grp = g;
    w->slot = slot;
    __aw_kernel32_SetEvent(g->wake);
    return 1;
}

API(kernel32, void, SetThreadpoolWait, (void *wait, HANDLE h, const int64_t *timeout))
{
    struct tp_wait *w = wait;
    HANDLE dup = NULL;
    if (h && !__aw_kernel32_DuplicateHandle((HANDLE)-1, h, (HANDLE)-1, &dup, 0, FALSE, 2 /* SAME_ACCESS */))
        return;
    int64_t deadline = -1;
    if (timeout)
        deadline = mono_ns() + due_to_rel_ns(*timeout);
    pthread_mutex_lock(&wg_lock);
    wg_disarm(w);
    if (dup && !wait_arm_locked(w, dup, deadline))
        __aw_kernel32_CloseHandle(dup);
    pthread_mutex_unlock(&wg_lock);
}

API(kernel32, void, WaitForThreadpoolWaitCallbacks, (void *wait, BOOL cancel))
{
    struct tp_wait *w = wait;
    if (cancel) {
        pthread_mutex_lock(&wg_lock);
        wg_disarm(w);
        pthread_mutex_unlock(&wg_lock);
    }
    pool_wait_obj(&w->o, cancel);
}

API(kernel32, void, CloseThreadpoolWait, (void *wait))
{
    struct tp_wait *w = wait;
    pthread_mutex_lock(&wg_lock);
    wg_disarm(w);
    pthread_mutex_unlock(&wg_lock);
    pool_close_obj(&w->o);
}

/* ---- callback instance ---- */
API(kernel32, void, FreeLibraryWhenCallbackReturns, (void *inst, HMODULE mod))
{
    struct tp_inst *i = inst;
    if (i)
        i->free_lib = mod;
}

/* ===================================================================== */
/* timer queues and registered waits                                      */
/* ===================================================================== */
/* Both ride on the machinery above: a timer queue timer is an armed entry of the timer service
 * whose expiry queues a callback on the shared pool; a registered wait is a slot in a wait group
 * (one thread watches 63 handles) whose signal or timeout queues a callback on the pool. No
 * thread is created per timer or per wait. Callbacks are WAITORTIMERCALLBACK(ctx, fired).
 *
 * A timer queue only groups timers for DeleteTimerQueueEx and counts their running callbacks.
 * Deleting a timer or wait follows the Win32 completion protocol (tp_retire): INVALID_HANDLE_VALUE
 * blocks until callbacks have returned; NULL or an event handle returns at once, FALSE with
 * ERROR_IO_PENDING while a callback is still running (the event is signaled when it returns).
 * Lock order is as above: timer_lock -> pool_lock, wg_lock -> pool_lock. */
#define ERR_IO_PENDING 997
#define WT_EXECUTEONLYONCE 0x8u

struct qtimer {
    struct tp_obj o;
    struct tmr t;
    struct qtimer *next;
    int once;
};

static struct tq default_tq;

/* a callback of q was dequeued or returned; pool_lock held */
static void tq_callback_done(struct tq *q)
{
    if (--q->active != 0)
        return;
    pthread_cond_broadcast(&pool_done);
    if (q->deleting && !q->blocking) {
        HANDLE ev = q->done_ev;
        free(q);
        if (ev)
            __aw_kernel32_SetEvent(ev);
    }
}

/* Cancel o's queued callbacks and release it per the completion protocol above. o must not be
 * armed anywhere any more. */
static BOOL tp_retire(struct tp_obj *o, HANDLE ev)
{
    pthread_mutex_lock(&pool_lock);
    pool_cancel_queued(o);
    if (ev == INVALID_HANDLE_VALUE) {
        while (o->pending)
            pthread_cond_wait(&pool_done, &pool_lock);
        pthread_mutex_unlock(&pool_lock);
        free(o);
        return TRUE;
    }
    if (o->pending == 0) {
        pthread_mutex_unlock(&pool_lock);
        free(o);
        if (ev)
            __aw_kernel32_SetEvent(ev);
        return TRUE;
    }
    o->closing = 1;
    o->done_ev = ev;
    pthread_mutex_unlock(&pool_lock);
    aw_set_last_error(ERR_IO_PENDING);
    return FALSE;
}

static void qtimer_unlink_locked(struct qtimer *t) /* timer_lock held */
{
    if (t->t.armed)
        timer_unlink(&t->t);
    struct tq *q = t->o.q;
    for (struct qtimer **p = &q->timers; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
}

static int64_t ms_to_ns(DWORD ms) { return (int64_t)ms * 1000000; }

API(kernel32, HANDLE, CreateTimerQueue, (void))
{
    struct tq *q = calloc(1, sizeof *q);
    if (!q)
        return failp(ERR_NOT_ENOUGH_MEMORY);
    return q;
}

API(kernel32, BOOL, CreateTimerQueueTimer,
    (HANDLE *out, HANDLE queue, void *cb, void *ctx, DWORD due, DWORD period, ULONG flags))
{
    if (!out || !cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct tq *q = queue ? queue : &default_tq;
    struct qtimer *t = (struct qtimer *)new_obj(T_QTIMER, sizeof *t, cb, ctx);
    if (!t)
        return FALSE;
    t->o.q = q;
    t->t.kind = K_TPTIMER;
    t->t.obj = t;
    t->once = (flags & WT_EXECUTEONLYONCE) != 0;
    pthread_mutex_lock(&timer_lock);
    if (!ensure_service()) {
        pthread_mutex_unlock(&timer_lock);
        free(t);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    t->next = q->timers;
    q->timers = t;
    if (due != 0xffffffffu) /* INFINITE: created but never fires until changed */
        timer_arm(&t->t, ms_to_ns(due), t->once ? 0 : ms_to_ns(period));
    pthread_mutex_unlock(&timer_lock);
    *out = t;
    return TRUE;
}

API(kernel32, BOOL, ChangeTimerQueueTimer, (HANDLE queue, HANDLE timer, DWORD due, DWORD period))
{
    (void)queue;
    struct qtimer *t = timer;
    if (!t)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    pthread_mutex_lock(&timer_lock);
    if (due == 0xffffffffu) {
        if (t->t.armed)
            timer_unlink(&t->t);
    } else {
        timer_arm(&t->t, ms_to_ns(due), t->once ? 0 : ms_to_ns(period));
    }
    pthread_mutex_unlock(&timer_lock);
    return TRUE;
}

API(kernel32, BOOL, DeleteTimerQueueTimer, (HANDLE queue, HANDLE timer, HANDLE ev))
{
    (void)queue;
    struct qtimer *t = timer;
    if (!t)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    pthread_mutex_lock(&timer_lock);
    qtimer_unlink_locked(t); /* no expiry can queue another callback after this */
    pthread_mutex_unlock(&timer_lock);
    return tp_retire(&t->o, ev);
}

API(kernel32, BOOL, DeleteTimerQueueEx, (HANDLE queue, HANDLE ev))
{
    struct tq *q = queue;
    if (!q || q == &default_tq)
        return fail(ERR_INVALID_HANDLE), FALSE;
    pthread_mutex_lock(&timer_lock);
    struct qtimer *list = q->timers;
    q->timers = NULL;
    for (struct qtimer *t = list; t; t = t->next)
        if (t->t.armed)
            timer_unlink(&t->t);
    pthread_mutex_unlock(&timer_lock);

    pthread_mutex_lock(&pool_lock);
    for (struct qtimer *t = list, *n; t; t = n) {
        n = t->next;
        pool_cancel_queued(&t->o);
        if (t->o.pending == 0)
            free(t);
        else
            t->o.closing = 1; /* freed by the worker when its running callback returns */
    }
    q->deleting = 1;
    if (ev == INVALID_HANDLE_VALUE) {
        q->blocking = 1;
        while (q->active)
            pthread_cond_wait(&pool_done, &pool_lock);
        pthread_mutex_unlock(&pool_lock);
        free(q);
        return TRUE;
    }
    q->done_ev = ev;
    if (q->active == 0) {
        pthread_mutex_unlock(&pool_lock);
        free(q);
        if (ev)
            __aw_kernel32_SetEvent(ev);
        return TRUE;
    }
    pthread_mutex_unlock(&pool_lock); /* the last running callback frees q and signals ev */
    return TRUE;
}

API(kernel32, BOOL, DeleteTimerQueue, (HANDLE queue)) { return __aw_kernel32_DeleteTimerQueueEx(queue, NULL); }

/* ---- registered waits ---- */
struct rwait {
    struct tp_wait w;
    HANDLE h; /* the registration's own duplicate of the handle */
    DWORD ms;
    int once, dereg; /* dereg: wg_lock */
};

static int64_t rwait_deadline(const struct rwait *r)
{
    return r->ms == 0xffffffffu ? -1 : mono_ns() + ms_to_ns(r->ms);
}

/* After a callback: unless WT_EXECUTEONLYONCE or unregistered, wait again with a fresh timeout. */
static void rwait_rearm(struct rwait *r)
{
    if (r->once)
        return;
    pthread_mutex_lock(&wg_lock);
    if (!r->dereg) {
        HANDLE dup = NULL;
        if (__aw_kernel32_DuplicateHandle((HANDLE)-1, r->h, (HANDLE)-1, &dup, 0, FALSE, 2) &&
            !wait_arm_locked(&r->w, dup, rwait_deadline(r)))
            __aw_kernel32_CloseHandle(dup);
    }
    pthread_mutex_unlock(&wg_lock);
}

API(kernel32, BOOL, RegisterWaitForSingleObject,
    (HANDLE *out, HANDLE h, void *cb, void *ctx, DWORD ms, ULONG flags))
{
    if (!out || !cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct rwait *r = (struct rwait *)new_obj(T_RWAIT, sizeof *r, cb, ctx);
    if (!r)
        return FALSE;
    r->ms = ms;
    r->once = (flags & WT_EXECUTEONLYONCE) != 0;
    HANDLE own = NULL, dup = NULL;
    if (!__aw_kernel32_DuplicateHandle((HANDLE)-1, h, (HANDLE)-1, &own, 0, FALSE, 2) ||
        !__aw_kernel32_DuplicateHandle((HANDLE)-1, own, (HANDLE)-1, &dup, 0, FALSE, 2)) {
        if (own)
            __aw_kernel32_CloseHandle(own);
        free(r);
        return fail(ERR_INVALID_HANDLE), FALSE;
    }
    r->h = own;
    pthread_mutex_lock(&wg_lock);
    int ok = wait_arm_locked(&r->w, dup, rwait_deadline(r));
    pthread_mutex_unlock(&wg_lock);
    if (!ok) {
        __aw_kernel32_CloseHandle(dup);
        __aw_kernel32_CloseHandle(own);
        free(r);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    *out = r;
    return TRUE;
}

API(kernel32, BOOL, UnregisterWaitEx, (HANDLE wait, HANDLE ev))
{
    struct rwait *r = wait;
    if (!r)
        return fail(ERR_INVALID_HANDLE), FALSE;
    pthread_mutex_lock(&wg_lock);
    r->dereg = 1; /* no further re-arm */
    wg_disarm(&r->w);
    pthread_mutex_unlock(&wg_lock);
    __aw_kernel32_CloseHandle(r->h);
    r->h = NULL;
    return tp_retire(&r->w.o, ev);
}

API(kernel32, BOOL, UnregisterWait, (HANDLE wait)) { return __aw_kernel32_UnregisterWaitEx(wait, NULL); }
