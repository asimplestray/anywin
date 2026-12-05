/* anywin runtime - msvcp140: the C threading layer under <mutex>, <condition_variable> and <thread>
 * (_Mtx_*, _Cnd_*, _Thrd_*).
 *
 * std::mutex / std::condition_variable keep their state inline in the program's objects and hand the
 * library a pointer to that storage (the *_in_situ functions), so the sizes are ABI: 80 bytes for a
 * mutex and 72 bytes for a condition variable on x64, 48 and 40 on x86 (xthreads.h of Visual Studio
 * 2015-2022). Inside that storage the layout of the current STL is used on x64, which also makes
 * all-zero storage a valid unlocked plain mutex / idle condition variable (the constexpr
 * constructors of newer headers rely on that):
 *
 *   _Mtx_internal_imp_t   0: int _Type   8: critical section storage (64 bytes; the SRW lock word
 *                          sits at +16)   72: long _Thread_id (-1 = none)   76: int _Count
 *   _Cnd_internal_imp_t   0: unused   8: condition variable word   (72 bytes in all)
 *
 * x86: only the fields this file uses, packed at the start of the storage, which is far smaller
 * than the 48 / 40 bytes the program reserves (nothing outside this file reads them):
 *   _Mtx_internal_imp_t   0: int _Type   4: SRW lock word   8: _Thread_id   12: _Count
 *   _Cnd_internal_imp_t   0: condition variable word
 *
 * The C functions are __cdecl on x86 (the module is cdecl, see AW_MODCC). The routine _Thrd_start
 * takes is a thread procedure, __stdcall as CreateThread's; _Thrd_create takes the C11 style
 * `int (__cdecl *)(void *)` and runs it from a procedure of its own (the library does the same).
 *
 * They are built on the runtime's SRW locks and condition variables (sync.c). The thread functions
 * run on the runtime's threads (CreateThread). Results are _Thrd_result: 0 success, 1 nomem,
 * 2 timedout, 3 busy, 4 error. */
#include "msvcp.h"
#include <time.h>
#include <sched.h>
#include <unistd.h>

enum { THRD_SUCCESS = 0, THRD_NOMEM = 1, THRD_TIMEDOUT = 2, THRD_BUSY = 3, THRD_ERROR = 4 };
enum { MTX_PLAIN = 1, MTX_TRY = 2, MTX_TIMED = 4, MTX_RECURSIVE = 0x100 };

#if AW_X86
typedef struct {
    int type;
    void *srw;
    int32_t thread_id;
    int32_t count;
} mtx_t;
typedef struct {
    void *cv;
} cnd_t;
_Static_assert(sizeof(mtx_t) <= 48, "_Mtx_internal_imp_t");
_Static_assert(sizeof(cnd_t) <= 40, "_Cnd_internal_imp_t");
#else
typedef struct {
    int type;
    int pad;
    void *unused;
    void *srw;
    uint8_t rest[48];
    int32_t thread_id;
    int32_t count;
} mtx_t;
typedef struct {
    void *unused;
    void *cv;
    uint8_t rest[56];
} cnd_t;
_Static_assert(sizeof(mtx_t) == 80, "_Mtx_internal_imp_t");
_Static_assert(offsetof(mtx_t, srw) == 16 && offsetof(mtx_t, thread_id) == 72, "_Mtx_internal_imp_t");
_Static_assert(sizeof(cnd_t) == 72, "_Cnd_internal_imp_t");
#endif

typedef struct {
    int64_t sec;
    int32_t nsec;
} xtime_t; /* struct xtime / _timespec64: sec at 0, nsec at 8 on both (16 bytes, 8-aligned) */
typedef struct {
    void *hnd;
    uint32_t id;
} thrd_t_;

extern void WINAPI __aw_kernel32_AcquireSRWLockExclusive(void **l);
extern BYTE WINAPI __aw_kernel32_TryAcquireSRWLockExclusive(void **l);
extern void WINAPI __aw_kernel32_ReleaseSRWLockExclusive(void **l);
extern void WINAPI __aw_kernel32_WakeConditionVariable(void **cv);
extern void WINAPI __aw_kernel32_WakeAllConditionVariable(void **cv);
extern BOOL WINAPI __aw_kernel32_SleepConditionVariableSRW(void **cv, void **srw, DWORD ms, ULONG flags);
extern HANDLE WINAPI __aw_kernel32_CreateThread(void *sa, SIZE_T stack, THREADPROC proc, void *arg, DWORD flags,
                                                DWORD *tid);
extern DWORD WINAPI __aw_kernel32_WaitForSingleObject(HANDLE h, DWORD ms);
extern BOOL WINAPI __aw_kernel32_GetExitCodeThread(HANDLE h, DWORD *code);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

static void msleep(uint64_t ms)
{
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

static int32_t self_id(void) { return (int32_t)aw_current_tid(); }

/* milliseconds from now to the absolute UTC time t (0 when it has passed), rounded up */
static uint64_t ms_until(const xtime_t *t)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t ns = (t->sec - now.tv_sec) * 1000000000ll + (t->nsec - now.tv_nsec);
    return ns <= 0 ? 0 : (uint64_t)((ns + 999999) / 1000000);
}

/* ---- mutexes -------------------------------------------------------------------------------------- */
API(msvcp140, void, _Mtx_init_in_situ, (mtx_t * m, int type))
{
    memset(m, 0, sizeof *m);
    m->type = type;
    m->thread_id = -1;
    m->count = 0;
}

API(msvcp140, int, _Mtx_init, (mtx_t * *out, int type))
{
    *out = NULL;
    mtx_t *m = calloc(1, sizeof *m);
    if (!m)
        return THRD_NOMEM;
    __aw_msvcp140__Mtx_init_in_situ(m, type);
    *out = m;
    return THRD_SUCCESS;
}

API(msvcp140, void, _Mtx_destroy_in_situ, (mtx_t * m)) { (void)m; }

API(msvcp140, void, _Mtx_destroy, (mtx_t * m)) { free(m); }

/* target: NULL blocks, an xtime in the past tries once, a later one waits until then */
static int mtx_do_lock(mtx_t *m, const xtime_t *target, int try_only)
{
    int32_t id = self_id();
    if ((m->type & ~MTX_RECURSIVE) == MTX_PLAIN) {
        if (m->thread_id != id) {
            __aw_kernel32_AcquireSRWLockExclusive(&m->srw);
            m->thread_id = id;
        }
        m->count++;
        return THRD_SUCCESS;
    }
    int res = THRD_SUCCESS;
    if (!target && !try_only) {
        if (m->thread_id != id)
            __aw_kernel32_AcquireSRWLockExclusive(&m->srw);
    } else if (try_only || ms_until(target) == 0) {
        if (m->thread_id != id && !__aw_kernel32_TryAcquireSRWLockExclusive(&m->srw))
            return target ? THRD_TIMEDOUT : THRD_BUSY;
    } else {
        for (;;) {
            if (m->thread_id == id || __aw_kernel32_TryAcquireSRWLockExclusive(&m->srw))
                break;
            if (ms_until(target) == 0)
                return THRD_TIMEDOUT;
            msleep(1);
        }
    }
    m->count++;
    if (m->count > 1 && !(m->type & MTX_RECURSIVE)) { /* a non-recursive mutex that is already owned */
        m->count--;
        res = THRD_TIMEDOUT;
    } else if (m->count == 1) {
        m->thread_id = id;
    }
    return res;
}

API(msvcp140, int, _Mtx_lock, (mtx_t * m)) { return mtx_do_lock(m, NULL, 0); }
API(msvcp140, int, _Mtx_trylock, (mtx_t * m)) { return mtx_do_lock(m, NULL, 1); }
API(msvcp140, int, _Mtx_timedlock, (mtx_t * m, const xtime_t *t)) { return mtx_do_lock(m, t, 0); }

API(msvcp140, int, _Mtx_unlock, (mtx_t * m))
{
    if (m->count > 0 && --m->count == 0) {
        m->thread_id = -1;
        __aw_kernel32_ReleaseSRWLockExclusive(&m->srw);
    }
    return THRD_SUCCESS;
}

API(msvcp140, int, _Mtx_current_owns, (mtx_t * m)) { return m->count != 0 && m->thread_id == self_id(); }

/* ---- condition variables ----------------------------------------------------------------------------- */
API(msvcp140, void, _Cnd_init_in_situ, (cnd_t * c)) { memset(c, 0, sizeof *c); }

API(msvcp140, int, _Cnd_init, (cnd_t * *out))
{
    *out = calloc(1, sizeof(cnd_t));
    return *out ? THRD_SUCCESS : THRD_NOMEM;
}

API(msvcp140, void, _Cnd_destroy_in_situ, (cnd_t * c)) { (void)c; }

API(msvcp140, void, _Cnd_destroy, (cnd_t * c)) { free(c); }

/* the waiter gives up ownership of the mutex while it sleeps and takes it back afterwards */
static int cnd_wait(cnd_t *c, mtx_t *m, DWORD ms)
{
    m->thread_id = -1;
    m->count--;
    BOOL ok = __aw_kernel32_SleepConditionVariableSRW(&c->cv, &m->srw, ms, 0);
    m->thread_id = self_id();
    m->count++;
    return ok ? THRD_SUCCESS : THRD_TIMEDOUT;
}

API(msvcp140, int, _Cnd_wait, (cnd_t * c, mtx_t *m)) { return cnd_wait(c, m, 0xffffffffu); }

API(msvcp140, int, _Cnd_timedwait, (cnd_t * c, mtx_t *m, const xtime_t *t))
{
    uint64_t ms = ms_until(t);
    return cnd_wait(c, m, ms >= 0xfffffffeull ? 0xfffffffeu : (DWORD)ms);
}

/* __stdcall in the headers: the same convention on x64. On x86 a stdcall function is exported under
 * its decorated name, `__Cnd_timedwait_for_unchecked@12`; the plain name is exported as well, for a
 * program that was built against a cdecl declaration. Each one has the convention its name implies. */
API(msvcp140, int, _Cnd_timedwait_for_unchecked, (cnd_t * c, mtx_t *m, uint32_t ms))
{
    return cnd_wait(c, m, ms == 0xffffffffu ? 0xfffffffeu : ms);
}
#if AW_X86
static int WINAPI cnd_timedwait_for_unchecked_stdcall(cnd_t *c, mtx_t *m, uint32_t ms)
{
    return cnd_wait(c, m, ms == 0xffffffffu ? 0xfffffffeu : ms);
}
AW_EXPORT_ASM(msvcp140, "__Cnd_timedwait_for_unchecked@12", cnd_timedwait_for_unchecked_stdcall);
#endif

API(msvcp140, int, _Cnd_signal, (cnd_t * c))
{
    __aw_kernel32_WakeConditionVariable(&c->cv);
    return THRD_SUCCESS;
}

API(msvcp140, int, _Cnd_broadcast, (cnd_t * c))
{
    __aw_kernel32_WakeAllConditionVariable(&c->cv);
    return THRD_SUCCESS;
}

/* notify_all_at_thread_exit: the registering thread keeps the mutex locked until it exits */
typedef struct {
    cnd_t *cnd;
    mtx_t *mtx;
    int *flag;
} exit_note;
static __thread exit_note *notes;
static __thread int nnotes, cnotes;

API(msvcp140, void, _Cnd_register_at_thread_exit, (cnd_t * c, mtx_t *m, int *flag))
{
    if (nnotes == cnotes) {
        int nc = cnotes ? cnotes * 2 : 4;
        exit_note *nn = realloc(notes, (size_t)nc * sizeof *nn);
        if (!nn)
            return;
        notes = nn;
        cnotes = nc;
    }
    notes[nnotes++] = (exit_note){c, m, flag};
}

API(msvcp140, void, _Cnd_unregister_at_thread_exit, (mtx_t * m))
{
    int k = 0;
    for (int i = 0; i < nnotes; i++)
        if (notes[i].mtx != m)
            notes[k++] = notes[i];
    nnotes = k;
}

API(msvcp140, void, _Cnd_do_broadcast_at_thread_exit, (void))
{
    exit_note *list = notes; /* the list is released here: nothing registers after the thread's end */
    int n_list = nnotes;
    notes = NULL;
    nnotes = cnotes = 0;
    for (int i = 0; i < n_list; i++) {
        exit_note n = list[i];
        if (n.flag)
            *n.flag = 1;
        if (n.mtx)
            __aw_msvcp140__Mtx_unlock(n.mtx);
        __aw_msvcp140__Cnd_broadcast(n.cnd);
    }
    free(list);
}

/* ---- threads ------------------------------------------------------------------------------------------ */
API(msvcp140, int, _Thrd_start, (thrd_t_ * thr, THREADPROC func, void *arg))
{
    DWORD tid = 0;
    thr->hnd = __aw_kernel32_CreateThread(NULL, 0, func, arg, 0, &tid);
    thr->id = tid;
    return thr->hnd ? THRD_SUCCESS : THRD_ERROR;
}

typedef struct {
    int(AWCDECL *func)(void *); /* _Thrd_start_t: C11's int (*)(void *), __cdecl */
    void *arg;
} thrd_boot;

static DWORD WINAPI thrd_main(void *p)
{
    thrd_boot b = *(thrd_boot *)p;
    free(p);
    int r = b.func(b.arg);
    __aw_msvcp140__Cnd_do_broadcast_at_thread_exit();
    return (DWORD)r;
}

API(msvcp140, int, _Thrd_create, (thrd_t_ * thr, int(AWCDECL *func)(void *), void *arg))
{
    thrd_boot *b = malloc(sizeof *b);
    if (!b)
        return THRD_NOMEM;
    b->func = func;
    b->arg = arg;
    int r = __aw_msvcp140__Thrd_start(thr, thrd_main, b);
    if (r != THRD_SUCCESS)
        free(b);
    return r;
}

API(msvcp140, int, _Thrd_join, (thrd_t_ t, int *code))
{
    if (__aw_kernel32_WaitForSingleObject(t.hnd, 0xffffffffu) != 0)
        return THRD_ERROR;
    if (code) {
        DWORD c = 0;
        __aw_kernel32_GetExitCodeThread(t.hnd, &c);
        *code = (int)c;
    }
    return __aw_kernel32_CloseHandle(t.hnd) ? THRD_SUCCESS : THRD_ERROR;
}

API(msvcp140, int, _Thrd_detach, (thrd_t_ t)) { return __aw_kernel32_CloseHandle(t.hnd) ? THRD_SUCCESS : THRD_ERROR; }

API(msvcp140, uint32_t, _Thrd_id, (void)) { return aw_current_tid(); }

API(msvcp140, thrd_t_, _Thrd_current, (void))
{
    thrd_t_ t = {NULL, aw_current_tid()};
    return t;
}

API(msvcp140, void, _Thrd_yield, (void)) { sched_yield(); }

API(msvcp140, uint32_t, _Thrd_hardware_concurrency, (void))
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1;
}

/* _Thrd_sleep(const xtime*): absolute UTC deadline */
API(msvcp140, void, _Thrd_sleep, (const xtime_t *t))
{
    uint64_t ms;
    while ((ms = ms_until(t)) != 0)
        msleep(ms);
}

API(msvcp140, void, _Thrd_sleep_for, (uint32_t ms)) { msleep(ms); }

/* ---- time and random_device -------------------------------------------------------------------- */
/* _Xtime_get_ticks: 100-nanosecond intervals since 1970-01-01 (GetSystemTimeAsFileTime minus the
 * FILETIME epoch), the clock <chrono>'s system_clock uses. */
API(msvcp140, int64_t, _Xtime_get_ticks, (void))
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
}

/* the same counter Windows' QueryPerformanceCounter pair provides (kernel32_ext.c) */
extern BOOL WINAPI __aw_kernel32_QueryPerformanceCounter(int64_t *count);
extern BOOL WINAPI __aw_kernel32_QueryPerformanceFrequency(int64_t *freq);
extern int AWCDECL __aw_msvcrt_rand_s(unsigned *out);

API(msvcp140, int64_t, _Query_perf_counter, (void))
{
    int64_t c = 0;
    __aw_kernel32_QueryPerformanceCounter(&c);
    return c;
}

API(msvcp140, int64_t, _Query_perf_frequency, (void))
{
    int64_t f = 0;
    __aw_kernel32_QueryPerformanceFrequency(&f);
    return f;
}

/* std::_Random_device: rand_s, as in msvcp140's xrngdev.cpp (a failure there would throw
 * out_of_range; the CRT's rand_s does not fail here) */
MSVCP_FN("?_Random_device@std@@YAIXZ", "?_Random_device@std@@YAIXZ", unsigned, _Random_device, (void))
{
    unsigned v = 0;
    __aw_msvcrt_rand_s(&v);
    return v;
}
