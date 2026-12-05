/* kernel32: handle table, threads and synchronization */
#include "aw.h"
#include "k32.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct aw_object {
    int type;
    int refs;
    int inherit;
    /* file */
    int fd;
    int console;
    char *path;
    int delete_on_close;
    int image; /* mapping: CreateFileMapping(SEC_IMAGE), views are image views (k32_mapimage.c) */
    /* waitable */
    int signaled;
    int manual_reset;
    DWORD owner;
    int recursion;
    LONG count, maxcount;
    /* thread */
    pthread_t thread;
    DWORD tid;
    DWORD exit_code;
    int finished;
    int suspended; /* suspend count (CREATE_SUSPENDED, SuspendThread), under wait_lock */
    int running;   /* past thread_start's wait: suspended by a signal (SuspendThread below) */
    volatile int susp_word, susp_req, susp_ack, susp_parked;
    int susp_live, susp_dirty;
    void *susp_ctx; /* the context the suspended thread stopped at */
    THREADPROC proc;
    void *arg;
    struct aw_stack *wstack; /* the Win32 stack the thread runs on (k32_stack.c) */
    /* thread scheduling hints (SetThreadIdealProcessor, SetThreadPriorityBoost) */
    int ideal_cpu;
    int boost_disabled;
    /* SetThreadPriority: the Windows level, background mode, and the nice last applied */
    int priority;
    int bg;
    int nice, nice_set;
    int prio_listed;                /* on prio_foreign */
    struct aw_object *next_foreign; /* prio_foreign */
    struct aw_object *next_thread;  /* registry of running threads (OpenThread) */
    /* other */
    void *ext;
    char *name;
    /* threads blocked in aw_wait_multiple on this object (under wait_lock) */
    struct wnode *wq;
};

/* Waits: a waiting thread registers one node per object it waits for and sleeps on its own futex
 * word; signaling an object wakes only the threads registered on it (no process-wide broadcast,
 * which woke every waiting thread on every SetEvent/ReleaseSemaphore). signal_all() still wakes
 * everyone, for state changes not tied to one object (aw_wait_unlock users). */
struct waiter {
    volatile int wake;
    struct waiter *next, *prev; /* all_waiters */
};
struct wnode {
    struct waiter *w;
    struct wnode *next, *prev;
};
static struct waiter *all_waiters;

#define MAX_HANDLES 65536
static aw_object *handles[MAX_HANDLES];
static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_cond = PTHREAD_COND_INITIALIZER;

/* A thread is not suspended while it holds one of the runtime's locks. On Windows a thread that
 * SuspendThread stops inside a wait is in the kernel and holds nothing the suspender needs; here
 * waits, events and handles share user-space locks, so a thread parked with one held would stop
 * every thread that waits or signals, the suspender (a garbage collector) and its ResumeThread
 * included. rt_lock counts the locks the thread holds or is acquiring (counted before the acquire,
 * so a signal that lands between the acquire and the count cannot slip through); the suspend
 * handler, finding the count above 0, only records the request, and rt_unlock re-raises it once the
 * last lock is released. SuspendThread waits for the thread to acknowledge, so it returns once the
 * thread is stopped outside the locks. */
static __thread int rt_locks;
static __thread volatile sig_atomic_t rt_suspend_deferred;
static void susp_reraise(void);

static void rt_lock(pthread_mutex_t *m)
{
    rt_locks++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    pthread_mutex_lock(m);
}

static void rt_unlock(pthread_mutex_t *m)
{
    pthread_mutex_unlock(m);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    if (--rt_locks == 0 && rt_suspend_deferred) {
        rt_suspend_deferred = 0;
        susp_reraise();
    }
}

HANDLE aw_handle_alloc(int type, void *obj)
{
    aw_object *o = obj;
    if (!o) {
        o = calloc(1, sizeof *o);
        o->fd = -1;
    }
    o->type = type;
    o->refs = 1;
    rt_lock(&handle_lock);
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = o;
            rt_unlock(&handle_lock);
            return (HANDLE)(uintptr_t)(i * 4);
        }
    rt_unlock(&handle_lock);
    return NULL;
}

aw_object *aw_handle_object(HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    if (v & 3 || v / 4 >= MAX_HANDLES)
        return NULL;
    return handles[v / 4];
}

void *aw_handle_get(HANDLE h, int type)
{
    aw_object *o = aw_handle_object(h);
    if (!o || (type && o->type != type))
        return NULL;
    return o;
}

aw_object *aw_object_new(int type)
{
    aw_object *o = calloc(1, sizeof *o);
    o->type = type;
    o->fd = -1;
    return o;
}

int aw_handle_fd(HANDLE h)
{
    aw_object *o = aw_handle_object(h);
    return o && o->type == H_FILE ? o->fd : -1;
}

/* accessors used by file.c */
static void signal_all(void);
static void wake_obj(aw_object *o);
int aw_obj_fd(aw_object *o) { return o->fd; }
void aw_obj_set_fd(aw_object *o, int fd) { o->fd = fd; }
int aw_obj_type(aw_object *o) { return o->type; }
void **aw_obj_ext(aw_object *o) { return &o->ext; }
char **aw_obj_path(aw_object *o) { return &o->path; }
int *aw_obj_delete_on_close(aw_object *o) { return &o->delete_on_close; }
int *aw_obj_image(aw_object *o) { return &o->image; }
int *aw_obj_console(aw_object *o) { return &o->console; }
int *aw_obj_inherit(aw_object *o) { return &o->inherit; }

void aw_obj_signal(aw_object *o)
{
    rt_lock(&wait_lock);
    o->signaled = 1;
    wake_obj(o);
    rt_unlock(&wait_lock);
}
int aw_obj_is_signaled(aw_object *o)
{
    return o->signaled;
}
void aw_obj_reset(aw_object *o) /* k32_timer.c: back to the non-signaled state */
{
    rt_lock(&wait_lock);
    o->signaled = 0;
    rt_unlock(&wait_lock);
}
void aw_obj_set_manual_reset(aw_object *o, int manual) { o->manual_reset = manual; }

extern void aw_file_close(aw_object *o);
extern void aw_timer_close(aw_object *o); /* k32_timer.c: CloseHandle of a waitable timer */
extern void aw_iocp_close(aw_object *o);  /* k32_iocp.c: CloseHandle of a completion port */

API(kernel32, BOOL, CloseHandle, (HANDLE h))
{
    uintptr_t v = (uintptr_t)h;
    if ((intptr_t)h == -1 || (intptr_t)h == -2)
        return TRUE;
    rt_lock(&handle_lock);
    aw_object *o = (v & 3 || v / 4 >= MAX_HANDLES) ? NULL : handles[v / 4];
    if (!o) {
        rt_unlock(&handle_lock);
        aw_set_last_error(6);
        return FALSE;
    }
    handles[v / 4] = NULL;
    int last = --o->refs == 0;
    rt_unlock(&handle_lock);
    if (last) {
        if (o->type == H_FILE || o->type == H_FIND || o->type == H_MAPPING)
            aw_file_close(o);
        if (o->type == H_PROCESS)
            aw_process_close(o);
        if (o->type == H_TIMER)
            aw_timer_close(o);
        if (o->type == H_IOCP)
            aw_iocp_close(o);
        if (o->type == H_SNAP) { /* toolhelp snapshot */
            extern void aw_snapshot_free(void *s);
            aw_snapshot_free(*aw_obj_ext(o));
            *aw_obj_ext(o) = NULL;
        }
        if (o->type == H_THREAD && o->finished)
            pthread_detach(o->thread);
        else if (o->type != H_THREAD) {
            free(o->name);
            free(o->susp_ctx);
            free(o);
        }
    }
    return TRUE;
}

API(kernel32, BOOL, DuplicateHandle,
    (HANDLE sp, HANDLE src, HANDLE tp, HANDLE *dst, DWORD access, BOOL inherit, DWORD options))
{
    aw_object *o;
    if ((intptr_t)src == -2) {
        extern HANDLE aw_current_thread_handle(void);
        src = aw_current_thread_handle();
    }
    if ((intptr_t)src == -1) {
        if (dst)
            *dst = src;
        return TRUE;
    }
    o = aw_handle_object(src);
    if (!o) {
        aw_set_last_error(6);
        return FALSE;
    }
    rt_lock(&handle_lock);
    o->refs++;
    rt_unlock(&handle_lock);
    HANDLE h = NULL;
    rt_lock(&handle_lock);
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = o;
            h = (HANDLE)(uintptr_t)(i * 4);
            break;
        }
    rt_unlock(&handle_lock);
    if (dst)
        *dst = h;
    if (options & 1) /* DUPLICATE_CLOSE_SOURCE */
        __aw_kernel32_CloseHandle(src);
    return TRUE;
}

/* ---- threads ------------------------------------------------------------- */
static __thread aw_object *self_thread;
static __thread HANDLE self_thread_handle;

extern void aw_thread_detach(void);
extern void aw_fls_thread_exit(void);

static void futex_wake(volatile int *addr, int n);
static void futex_wait(volatile int *addr, int val, const struct timespec *rel);

/* under wait_lock */
static void wake_waiter(struct waiter *w)
{
    if (!w->wake) {
        w->wake = 1;
        futex_wake(&w->wake, 1);
    }
}
static void wake_obj(aw_object *o)
{
    for (struct wnode *n = o->wq; n; n = n->next)
        wake_waiter(n->w);
}
static void signal_all(void)
{
    pthread_cond_broadcast(&wait_cond); /* threads created suspended (thread_start) */
    for (struct waiter *w = all_waiters; w; w = w->next)
        wake_waiter(w);
}

/* Running threads by id, for OpenThread. Thread objects are never freed, so an entry stays valid
 * memory; it is unlinked when the thread exits. Guarded by wait_lock. */
static aw_object *thread_registry;
static aw_object *main_thread_obj;

static void thread_register(aw_object *o)
{
    o->next_thread = thread_registry;
    thread_registry = o;
}

static void thread_unregister(aw_object *o)
{
    for (aw_object **p = &thread_registry; *p; p = &(*p)->next_thread)
        if (*p == o) {
            *p = o->next_thread;
            break;
        }
    o->next_thread = NULL;
}

/* the process's first thread: has a thread object from the start so OpenThread can find it */
__attribute__((constructor)) static void main_thread_init(void)
{
    aw_object *o = aw_object_new(H_THREAD);
    o->thread = pthread_self();
    o->tid = (DWORD)syscall(SYS_gettid);
    o->refs = 1;
    o->running = 1;
    self_thread = o;
    main_thread_obj = o;
    thread_register(o);
}

/* ---- priorities ------------------------------------------------------------------------------
 * Windows schedules by a priority class per process and a priority level per thread; Linux has one
 * nice value per thread. A thread's nice is its class's nice plus an offset for its level:
 *   classes: IDLE 10, BELOW_NORMAL 5, NORMAL 0, ABOVE_NORMAL -5, HIGH -10, REALTIME -20
 *   levels:  IDLE -15 -> +15, LOWEST -2 -> +2, BELOW_NORMAL -1 -> +1, NORMAL 0 -> 0,
 *            ABOVE_NORMAL 1 -> -1, HIGHEST 2 -> -2, TIME_CRITICAL 15 -> -11
 *            (the realtime-class levels -7..6: one step each)
 * Until the program sets a class, the class's nice is the nice the process started with, so a
 * program run with `nice -n 5` keeps it; GetPriorityClass reports the class that nice falls in.
 * Background mode puts a thread (THREAD_MODE_BACKGROUND_BEGIN) at least at the IDLE level and a
 * process (PROCESS_MODE_BACKGROUND_BEGIN) at least in the IDLE class; the kernel derives the I/O
 * priority of a thread from its nice.
 * A Linux thread inherits its creator's nice where a Windows thread starts at NORMAL, so once any
 * priority was set, a new thread gets its own when it starts (thread_start); a child process gets
 * its class's (aw_child_nice).
 * Without CAP_SYS_NICE a process may lower nice only down to 20 - RLIMIT_NICE (the floor); see
 * aw_nice_allowed for what happens to values it cannot reach. Classes and levels are always stored,
 * so GetPriorityClass and GetThreadPriority return what was set. The scheduling policy is never
 * changed. */
#define PRIO_NICE_IDLE_CLASS 10 /* the IDLE class */
#define PRIO_DELTA_IDLE 15      /* the IDLE level */

static const struct {
    DWORD cls;
    int nice;
} prio_classes[] = {
    {AW_IDLE_PRIORITY_CLASS, PRIO_NICE_IDLE_CLASS}, {AW_BELOW_NORMAL_PRIORITY_CLASS, 5},
    {AW_NORMAL_PRIORITY_CLASS, 0}, {AW_ABOVE_NORMAL_PRIORITY_CLASS, -5}, {AW_HIGH_PRIORITY_CLASS, -10},
    {AW_REALTIME_PRIORITY_CLASS, -20}};

static pthread_once_t prio_once = PTHREAD_ONCE_INIT;
static int prio_cap;   /* CAP_SYS_NICE: any nice can be set */
static int prio_home;  /* the main thread's nice when priorities were first used */
static int prio_floor; /* the lowest nice this process may set */
/* under wait_lock (initialized by prio_init) */
static DWORD prio_class;        /* the process's priority class */
static int prio_class_set;      /* SetPriorityClass was called; else prio_class follows prio_home */
static int prio_class_nice;     /* the nice of a NORMAL-level thread in that class */
static int prio_bg;             /* PROCESS_MODE_BACKGROUND_BEGIN is in effect */
static int prio_active;         /* a priority was set: thread_start applies a new thread's */
static aw_object *prio_foreign; /* threads not created by the runtime that had a priority set */

int aw_priority_class_nice(DWORD cls)
{
    for (size_t i = 0; i < sizeof prio_classes / sizeof *prio_classes; i++)
        if (prio_classes[i].cls == cls)
            return prio_classes[i].nice;
    return INT_MIN;
}

/* the class a nice value falls in (the nice of a process or thread nobody set a class for) */
DWORD aw_priority_class_of_nice(int nice)
{
    if (nice <= -15)
        return AW_REALTIME_PRIORITY_CLASS;
    if (nice <= -8)
        return AW_HIGH_PRIORITY_CLASS;
    if (nice < 0)
        return AW_ABOVE_NORMAL_PRIORITY_CLASS;
    if (nice == 0)
        return AW_NORMAL_PRIORITY_CLASS;
    if (nice < 10)
        return AW_BELOW_NORMAL_PRIORITY_CLASS;
    return AW_IDLE_PRIORITY_CLASS;
}

int aw_priority_level_delta(int level)
{
    if (level >= 15)
        return -11; /* TIME_CRITICAL */
    if (level <= -15)
        return PRIO_DELTA_IDLE;
    return level > 11 ? -11 : -level;
}

static int has_cap_sys_nice(void)
{
    struct __user_cap_header_struct hdr = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3];
    memset(data, 0, sizeof data);
    if (syscall(SYS_capget, &hdr, data) != 0)
        return 0;
    return (data[CAP_TO_INDEX(CAP_SYS_NICE)].effective & CAP_TO_MASK(CAP_SYS_NICE)) != 0;
}

/* the lowest nice pid's threads may be given (pid 0: this process), from its RLIMIT_NICE */
static int nice_floor_of(int pid)
{
    if (prio_cap)
        return -20;
    struct rlimit rl;
    if (prlimit((pid_t)pid, RLIMIT_NICE, NULL, &rl) != 0)
        return 20; /* unknown: assume nice can only be raised */
    if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= 40)
        return -20;
    return 20 - (int)rl.rlim_cur;
}

static void prio_init(void)
{
    errno = 0;
    int n = getpriority(PRIO_PROCESS, (id_t)getpid()); /* the main thread's */
    if (n == -1 && errno) {
        errno = 0;
        n = getpriority(PRIO_PROCESS, 0);
        if (n == -1 && errno)
            n = 0;
    }
    prio_cap = has_cap_sys_nice();
    prio_home = n;
    prio_floor = nice_floor_of(0);
    prio_class = aw_priority_class_of_nice(n);
    prio_class_nice = n;
}

int aw_nice_floor(int pid)
{
    pthread_once(&prio_once, prio_init);
    return nice_floor_of(pid);
}

/* The nice a thread gets for a wanted one, given where the threads of its process started (home)
 * and the floor. Within [floor, 19] every value can be reached from every other one, so any change
 * can be undone later: a wanted value below the floor is raised to it. When even home is below the
 * floor, a thread whose nice went up could never come back down: nothing moves. */
int aw_nice_allowed(int want, int home, int floor)
{
    if (floor > home)
        return home;
    if (want < floor)
        want = floor;
    if (want < -20)
        want = -20;
    if (want > 19)
        want = 19;
    return want;
}

/* the nice of a NORMAL-level thread now: the class's, background mode included */
static int prio_class_nice_locked(void)
{
    if (prio_bg && prio_class_nice < PRIO_NICE_IDLE_CLASS)
        return PRIO_NICE_IDLE_CLASS;
    return prio_class_nice;
}

static int prio_thread_nice_locked(const aw_object *o)
{
    int d = aw_priority_level_delta(o->priority);
    if (o->bg && d < PRIO_DELTA_IDLE)
        d = PRIO_DELTA_IDLE;
    return aw_nice_allowed(prio_class_nice_locked() + d, prio_home, prio_floor);
}

/* Whether o's tid still names o's thread. A runtime thread leaves through ExitThread (or
 * TerminateThread), which marks it finished under wait_lock before the tid can be reused; any
 * other thread can end unseen, so it is looked up among this process's threads. */
static int prio_tid_ok_locked(const aw_object *o)
{
    if (!o->tid || o->finished)
        return 0;
    if (o->proc || o == main_thread_obj)
        return 1;
    return syscall(SYS_tgkill, (pid_t)getpid(), (pid_t)o->tid, 0) == 0;
}

/* Gives o's thread the nice of its class and level; a thread without a tid yet gets it in
 * thread_start. */
static void prio_apply_locked(aw_object *o)
{
    if (!prio_tid_ok_locked(o))
        return;
    int t = prio_thread_nice_locked(o);
    if (o->nice_set && o->nice == t)
        return;
    if (setpriority(PRIO_PROCESS, (id_t)o->tid, t) == 0) {
        o->nice = t;
        o->nice_set = 1;
    }
}

/* Remembers a thread the runtime did not create (it has no place in thread_registry), so a class
 * change keeps its level. */
static void prio_track_locked(aw_object *o)
{
    if (o->proc || o == main_thread_obj || o->prio_listed)
        return;
    o->prio_listed = 1;
    o->next_foreign = prio_foreign;
    prio_foreign = o;
}

static int prio_known_tid_locked(DWORD tid)
{
    for (aw_object *o = thread_registry; o; o = o->next_thread)
        if (o->tid == tid)
            return 1;
    for (aw_object *o = prio_foreign; o; o = o->next_foreign)
        if (o->tid == tid)
            return 1;
    return 0;
}

/* After a class change: every thread of the process. Those the runtime knows keep their level;
 * the others (host library threads) run at the class's NORMAL level. */
static void prio_apply_all_locked(void)
{
    for (aw_object *o = thread_registry; o; o = o->next_thread)
        prio_apply_locked(o);
    for (aw_object *o = prio_foreign; o; o = o->next_foreign)
        prio_apply_locked(o);
    DIR *d = opendir("/proc/self/task");
    if (!d)
        return;
    int t = aw_nice_allowed(prio_class_nice_locked(), prio_home, prio_floor);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char *end;
        unsigned long tid = strtoul(e->d_name, &end, 10);
        if (!tid || *end || prio_known_tid_locked((DWORD)tid))
            continue;
        setpriority(PRIO_PROCESS, (id_t)tid, t);
    }
    closedir(d);
}

DWORD aw_priority_class(void)
{
    pthread_once(&prio_once, prio_init);
    rt_lock(&wait_lock);
    DWORD c = prio_class;
    rt_unlock(&wait_lock);
    return c;
}

/* SetPriorityClass for this process: 0 or a Windows error code. Without the right to reach nice
 * -20, REALTIME becomes HIGH, as on Windows without the privilege to raise base priorities. */
DWORD aw_set_priority_class(DWORD cls)
{
    pthread_once(&prio_once, prio_init);
    if (cls == AW_PROCESS_MODE_BACKGROUND_BEGIN || cls == AW_PROCESS_MODE_BACKGROUND_END) {
        int begin = cls == AW_PROCESS_MODE_BACKGROUND_BEGIN;
        rt_lock(&wait_lock);
        if (prio_bg == begin) {
            rt_unlock(&wait_lock);
            return begin ? 402 /* ERROR_PROCESS_MODE_ALREADY_BACKGROUND */
                         : 403 /* ERROR_PROCESS_MODE_NOT_BACKGROUND */;
        }
        prio_bg = begin;
        prio_active = 1;
        prio_apply_all_locked();
        rt_unlock(&wait_lock);
        return 0;
    }
    int nice = aw_priority_class_nice(cls);
    if (nice == INT_MIN)
        return 87; /* ERROR_INVALID_PARAMETER */
    if (cls == AW_REALTIME_PRIORITY_CLASS && prio_floor > -20) {
        cls = AW_HIGH_PRIORITY_CLASS;
        nice = aw_priority_class_nice(cls);
    }
    rt_lock(&wait_lock);
    prio_class = cls;
    prio_class_set = 1;
    prio_class_nice = nice;
    prio_active = 1;
    prio_apply_all_locked();
    rt_unlock(&wait_lock);
    return 0;
}

/* The nice a child process starts with (CreateProcess, after fork); INT_MIN when it can keep the
 * one it inherits. *cls gets the class it was given, 0 when its nice tells its class. A class in
 * the creation flags wins (the lowest, when several are given). Otherwise the child is NORMAL,
 * unless this process is IDLE or BELOW_NORMAL (it then inherits that class) or never set a class
 * (it then starts at the nice this process started with, as any Linux child would). */
int aw_child_nice(DWORD flags, DWORD *cls)
{
    static const DWORD lowest_first[] = {AW_IDLE_PRIORITY_CLASS, AW_BELOW_NORMAL_PRIORITY_CLASS,
                                         AW_NORMAL_PRIORITY_CLASS, AW_ABOVE_NORMAL_PRIORITY_CLASS,
                                         AW_HIGH_PRIORITY_CLASS, AW_REALTIME_PRIORITY_CLASS};
    DWORD c = 0;
    for (size_t i = 0; i < sizeof lowest_first / sizeof *lowest_first && !c; i++)
        if (flags & lowest_first[i])
            c = lowest_first[i];
    *cls = 0;
    int nice;
    if (c) {
        pthread_once(&prio_once, prio_init);
        if (c == AW_REALTIME_PRIORITY_CLASS && prio_floor > -20)
            c = AW_HIGH_PRIORITY_CLASS;
        nice = aw_priority_class_nice(c);
    } else {
        rt_lock(&wait_lock);
        int active = prio_active, set = prio_class_set;
        DWORD pc = prio_class;
        int cn = prio_class_nice;
        rt_unlock(&wait_lock);
        if (!active)
            return INT_MIN; /* no thread moved from where the process started */
        if (set && pc != AW_IDLE_PRIORITY_CLASS && pc != AW_BELOW_NORMAL_PRIORITY_CLASS) {
            c = AW_NORMAL_PRIORITY_CLASS;
            nice = aw_priority_class_nice(c);
        } else {
            c = set ? pc : 0;
            nice = cn;
        }
    }
    *cls = c;
    return aw_nice_allowed(nice, prio_home, prio_floor);
}

struct aw_stack *aw_stack_create(size_t size, DWORD flags); /* k32_stack.c */
void aw_stack_enter(struct aw_stack *s, int owned);
void aw_stack_run(struct aw_stack *s, void (*fn)(void *), void *arg);
void aw_stack_exit_thread(void) __attribute__((noreturn));

/* on the thread's Win32 stack: DllMain(THREAD_ATTACH), the thread procedure, ExitThread */
static void thread_run(void *p)
{
    aw_object *o = p;
    aw_thread_attach();
    DWORD r = o->proc(o->arg);
    extern void WINAPI __aw_kernel32_ExitThread(DWORD);
    __aw_kernel32_ExitThread(r);
}

/* Starts on a small host stack (the pthread's), sets up the TEB, then switches to the Win32 stack
 * that CreateThread allocated. ExitThread comes back to the host stack without unwinding the Win32
 * one (aw_stack_exit_thread) and ends the pthread there; the Win32 stack is freed when the thread
 * ends (k32_stack.c). */
static void *thread_start(void *p)
{
    aw_object *o = p;
    pthread_attr_t attr;
    void *stackaddr = NULL;
    size_t stacksize = 0;
    pthread_getattr_np(pthread_self(), &attr);
    pthread_attr_getstack(&attr, &stackaddr, &stacksize);
    pthread_attr_destroy(&attr);
    aw_teb_create((uint8_t *)stackaddr + stacksize, stacksize);
    aw_stack_enter(o->wstack, 1);
    self_thread = o;
    rt_lock(&wait_lock);
    o->tid = aw_current_tid();
    thread_register(o);
    if (prio_active)
        prio_apply_locked(o); /* a level set before the thread had a tid; else NORMAL, not the creator's */
    while (o->suspended)
        pthread_cond_wait(&wait_cond, &wait_lock);
    o->running = 1;
    rt_unlock(&wait_lock);
    aw_stack_run(o->wstack, thread_run, o);
    return NULL;
}

HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid)
{
    /* the stack is allocated here, as Windows does, so a size that cannot be had fails the call */
    struct aw_stack *ws = aw_stack_create(stack, flags);
    if (!ws) {
        aw_set_last_error(8);
        return NULL;
    }
    aw_object *o = aw_object_new(H_THREAD);
    o->proc = proc;
    o->arg = arg;
    o->wstack = ws;
    o->suspended = (flags & 4) != 0; /* CREATE_SUSPENDED */
    o->refs = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10); /* host stack: TEB setup only (and static TLS) */
    HANDLE h = aw_handle_alloc(H_THREAD, o);
    o->refs = 2; /* handle + running thread */
    if (pthread_create(&o->thread, &attr, thread_start, o)) {
        pthread_attr_destroy(&attr);
        extern void aw_stack_destroy(struct aw_stack *s);
        aw_stack_destroy(ws);
        aw_set_last_error(8);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    /* wait for tid */
    if (tid) {
        for (int i = 0; i < 100000; i++) {
            rt_lock(&wait_lock);
            DWORD t = o->tid;
            rt_unlock(&wait_lock);
            if (t) {
                *tid = t;
                break;
            }
            sched_yield();
        }
    }
    return h;
}

API(kernel32, HANDLE, CreateThread,
    (void *sa, SIZE_T stack, THREADPROC proc, void *arg, DWORD flags, DWORD *tid))
{
    return aw_create_thread(proc, arg, stack, flags, tid);
}

API(kernel32, void, ExitThread, (DWORD code))
{
    aw_fls_thread_exit();
    aw_thread_detach();
    aw_object *o = self_thread;
    if (o) {
        rt_lock(&wait_lock);
        o->exit_code = code;
        o->finished = 1;
        thread_unregister(o);
        wake_obj(o);
        rt_unlock(&wait_lock);
    }
    aw_stack_exit_thread(); /* k32_stack.c: never unwinds the program's frames */
}

static aw_object *thread_of(HANDLE h);

/* ---- SuspendThread / ResumeThread / Get/SetThreadContext ---------------------------------------
 * A running thread is suspended with a signal. Its handler records the context it interrupted
 * (aw_ctx_capture: seh.c, seh_x86.c), acknowledges, and parks until the suspend count is back to 0;
 * a context changed by SetThreadContext meanwhile is where it then resumes. The thread stays
 * stopped while the count is above 0, as on Windows, so a garbage collector that suspends threads
 * can read their registers and scan their stacks. A thread created suspended has not started: it
 * waits in thread_start and has no context to report yet.
 * susp_word changes on every change of the count or of susp_req; the parked handler waits on it,
 * so it sees a resume and also acknowledges a new SuspendThread that finds it still parked. */
#define SUSPEND_SIG (SIGRTMIN + 5)
#define MAXIMUM_SUSPEND_COUNT 127
extern size_t aw_ctx_size(void);
extern int aw_ctx_capture(const void *uc, void *ctx);
extern void aw_ctx_apply(const void *ctx, void *uc);
extern void aw_ctx_get(void *dst, const void *src);
extern void aw_ctx_set(void *dst, const void *src);
extern void aw_ctx_self(void *dst);

static pthread_mutex_t susp_lock = PTHREAD_MUTEX_INITIALIZER; /* one SuspendThread at a time */
static pthread_once_t susp_once = PTHREAD_ONCE_INIT;

static void susp_changed(aw_object *o)
{
    __atomic_add_fetch(&o->susp_word, 1, __ATOMIC_ACQ_REL);
    futex_wake(&o->susp_word, 0x7fffffff);
}

static void suspend_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    int saved_errno = errno;
    aw_object *o = self_thread;
    if (rt_locks > 0) { /* inside a runtime lock: parks when the lock is released (rt_unlock) */
        rt_suspend_deferred = 1;
        errno = saved_errno;
        return;
    }
    if (o && o->susp_ctx && __atomic_load_n(&o->suspended, __ATOMIC_ACQUIRE) > 0) {
        o->susp_live = aw_ctx_capture(uc, o->susp_ctx);
        o->susp_dirty = 0;
        __atomic_store_n(&o->susp_parked, 1, __ATOMIC_RELEASE);
        for (;;) {
            int w = __atomic_load_n(&o->susp_word, __ATOMIC_ACQUIRE);
            int req = __atomic_load_n(&o->susp_req, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&o->susp_ack, __ATOMIC_ACQUIRE) != req) {
                __atomic_store_n(&o->susp_ack, req, __ATOMIC_RELEASE);
                futex_wake(&o->susp_ack, 0x7fffffff);
            }
            if (__atomic_load_n(&o->suspended, __ATOMIC_ACQUIRE) <= 0)
                break;
            futex_wait(&o->susp_word, w, NULL);
        }
        if (o->susp_dirty && o->susp_live)
            aw_ctx_apply(o->susp_ctx, uc);
        __atomic_store_n(&o->susp_parked, 0, __ATOMIC_RELEASE);
    }
    errno = saved_errno;
}

/* a suspend request deferred by rt_lock: delivered to the thread itself now that it holds no lock */
static void susp_reraise(void) { syscall(SYS_tgkill, (pid_t)getpid(), (pid_t)aw_current_tid(), SUSPEND_SIG); }

static void susp_init(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = suspend_handler;
    /* on the signal stack: a Windows-style thread stack is committed as it grows (a guard page the
     * fault handler moves), and the kernel cannot push a signal frame into the reserved pages below
     * it; a suspend request that lands near the committed end would be a forced SIGSEGV instead */
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SUSPEND_SIG, &sa, NULL);
}

API(kernel32, DWORD, ResumeThread, (HANDLE h))
{
    aw_object *o = thread_of(h);
    if (!o) {
        aw_set_last_error(6); /* ERROR_INVALID_HANDLE */
        return (DWORD)-1;
    }
    rt_lock(&wait_lock);
    int prev = o->suspended;
    if (prev > 0) {
        __atomic_store_n(&o->suspended, prev - 1, __ATOMIC_RELEASE);
        susp_changed(o);
        if (prev == 1)
            signal_all(); /* a thread created suspended starts */
    }
    rt_unlock(&wait_lock);
    return (DWORD)prev;
}

API(kernel32, DWORD, SuspendThread, (HANDLE h))
{
    aw_object *o = thread_of(h);
    if (!o) {
        aw_set_last_error(6);
        return (DWORD)-1;
    }
    pthread_once(&susp_once, susp_init);
    int self = o->tid == aw_current_tid();
    pthread_mutex_lock(&susp_lock);
    if (!o->susp_ctx)
        o->susp_ctx = calloc(1, aw_ctx_size());
    rt_lock(&wait_lock);
    int prev = o->suspended;
    if (prev >= MAXIMUM_SUSPEND_COUNT || !o->susp_ctx) {
        rt_unlock(&wait_lock);
        pthread_mutex_unlock(&susp_lock);
        aw_set_last_error(prev >= MAXIMUM_SUSPEND_COUNT ? 156 /* ERROR_SIGNAL_REFUSED */ : 8);
        return (DWORD)-1;
    }
    int park = prev == 0 && o->running && !o->finished && o->tid;
    int req = park ? __atomic_add_fetch(&o->susp_req, 1, __ATOMIC_ACQ_REL) : 0;
    __atomic_store_n(&o->suspended, prev + 1, __ATOMIC_RELEASE);
    susp_changed(o);
    rt_unlock(&wait_lock);
    if (park && self) {
        pthread_mutex_unlock(&susp_lock); /* parks in the handler until another thread resumes it */
        syscall(SYS_tgkill, (pid_t)getpid(), (pid_t)o->tid, SUSPEND_SIG);
        return (DWORD)prev;
    }
    if (park) {
        if (syscall(SYS_tgkill, (pid_t)getpid(), (pid_t)o->tid, SUSPEND_SIG) != 0) {
            rt_lock(&wait_lock); /* the thread is gone */
            __atomic_store_n(&o->suspended, o->suspended - 1, __ATOMIC_RELEASE);
            susp_changed(o);
            rt_unlock(&wait_lock);
            pthread_mutex_unlock(&susp_lock);
            aw_set_last_error(5); /* ERROR_ACCESS_DENIED: terminated thread */
            return (DWORD)-1;
        }
        /* stopped when the handler acknowledges; a thread that blocks the signal is only reported */
        struct timespec slice = {0, 100 * 1000 * 1000};
        for (int i = 0; i < 50; i++) {
            int a = __atomic_load_n(&o->susp_ack, __ATOMIC_ACQUIRE);
            if (a == req || o->finished)
                break;
            futex_wait(&o->susp_ack, a, &slice);
        }
        if (__atomic_load_n(&o->susp_ack, __ATOMIC_ACQUIRE) != req && aw_debug)
            aw_log("SuspendThread: thread %u did not stop", (unsigned)o->tid);
    }
    pthread_mutex_unlock(&susp_lock);
    return (DWORD)prev;
}

/* The context of a suspended thread, or the caller's own. A running thread has no stable context. */
API(kernel32, BOOL, GetThreadContext, (HANDLE h, void *ctx))
{
    aw_object *o = thread_of(h);
    if (!o || !ctx) {
        aw_set_last_error(o ? 998 /* ERROR_NOACCESS */ : 6);
        return FALSE;
    }
    if (o->tid == aw_current_tid()) {
        aw_ctx_self(ctx);
        return TRUE;
    }
    rt_lock(&wait_lock);
    int ok = o->suspended > 0 && __atomic_load_n(&o->susp_parked, __ATOMIC_ACQUIRE) && o->susp_ctx;
    if (ok)
        aw_ctx_get(ctx, o->susp_ctx);
    rt_unlock(&wait_lock);
    if (!ok)
        aw_set_last_error(31); /* ERROR_GEN_FAILURE */
    return ok;
}

/* A suspended thread resumes at the changed context. The calling thread cannot change its own. */
API(kernel32, BOOL, SetThreadContext, (HANDLE h, const void *ctx))
{
    aw_object *o = thread_of(h);
    if (!o || !ctx) {
        aw_set_last_error(o ? 998 : 6);
        return FALSE;
    }
    rt_lock(&wait_lock);
    int ok = o->tid != aw_current_tid() && o->suspended > 0 &&
             __atomic_load_n(&o->susp_parked, __ATOMIC_ACQUIRE) && o->susp_ctx && o->susp_live;
    if (ok) {
        aw_ctx_set(o->susp_ctx, ctx);
        o->susp_dirty = 1;
    }
    rt_unlock(&wait_lock);
    if (!ok)
        aw_set_last_error(31);
    return ok;
}

API(kernel32, BOOL, GetExitCodeThread, (HANDLE h, DWORD *code))
{
    aw_object *o = aw_handle_get(h, H_THREAD);
    if (!o) {
        if (code)
            *code = 259;
        return h == (HANDLE)-2;
    }
    rt_lock(&wait_lock);
    *code = o->finished ? o->exit_code : 259; /* STILL_ACTIVE */
    rt_unlock(&wait_lock);
    return TRUE;
}

API(kernel32, BOOL, TerminateThread, (HANDLE h, DWORD code))
{
    aw_object *o = aw_handle_get(h, H_THREAD);
    if (!o)
        return FALSE;
    pthread_cancel(o->thread);
    rt_lock(&wait_lock);
    o->exit_code = code;
    o->finished = 1;
    wake_obj(o);
    rt_unlock(&wait_lock);
    return TRUE;
}

HANDLE aw_current_thread_handle(void)
{
    if (!self_thread_handle) {
        if (!self_thread) {
            self_thread = aw_object_new(H_THREAD);
            self_thread->thread = pthread_self();
            self_thread->tid = aw_current_tid();
            self_thread->refs = 1;
            self_thread->running = 1;
        }
        self_thread->refs++;
        self_thread_handle = aw_handle_alloc(H_THREAD, self_thread);
        self_thread->refs = 2;
    }
    return self_thread_handle;
}

API(kernel32, HANDLE, GetCurrentThread, (void)) { return (HANDLE)(intptr_t)-2; }
API(kernel32, DWORD, GetCurrentThreadId, (void)) { return aw_current_tid(); }
API(kernel32, DWORD, GetThreadId, (HANDLE h))
{
    if (h == (HANDLE)-2)
        return aw_current_tid();
    aw_object *o = aw_handle_get(h, H_THREAD);
    return o ? o->tid : 0;
}
/* thread object of a handle or the current-thread pseudo handle */
static aw_object *thread_of(HANDLE h)
{
    if (h == (HANDLE)-2)
        h = aw_current_thread_handle();
    return aw_handle_get(h, H_THREAD);
}

/* The level becomes a nice value as described at "priorities" above. A thread with no tid yet (just
 * created) gets it when it starts. A process handle stands for the process's main thread: the
 * primary-thread handle CreateProcess returns is one (k32_proc.c). Background mode can only be
 * entered and left by the thread itself. */
API(kernel32, BOOL, SetThreadPriority, (HANDLE h, int p))
{
    aw_object *o = thread_of(h);
    int pid = !o && h != (HANDLE)-1 ? aw_process_pid(h) : 0;
    if (pid == (int)getpid())
        o = main_thread_obj;
    if (!o && !pid) {
        aw_set_last_error(6); /* ERROR_INVALID_HANDLE */
        return FALSE;
    }
    if (p == AW_THREAD_MODE_BACKGROUND_BEGIN || p == AW_THREAD_MODE_BACKGROUND_END) {
        int begin = p == AW_THREAD_MODE_BACKGROUND_BEGIN;
        if (!o || o->tid != aw_current_tid()) {
            aw_set_last_error(87); /* ERROR_INVALID_PARAMETER */
            return FALSE;
        }
        pthread_once(&prio_once, prio_init);
        rt_lock(&wait_lock);
        if (o->bg == begin) {
            rt_unlock(&wait_lock);
            aw_set_last_error(begin ? 400 /* ERROR_THREAD_MODE_ALREADY_BACKGROUND */
                                    : 401 /* ERROR_THREAD_MODE_NOT_BACKGROUND */);
            return FALSE;
        }
        o->bg = begin;
        prio_active = 1;
        prio_track_locked(o);
        prio_apply_locked(o);
        rt_unlock(&wait_lock);
        return TRUE;
    }
    if (p < -15 || p > 15) {
        aw_set_last_error(87);
        return FALSE;
    }
    if (!o)
        return aw_process_set_thread_priority(h, p);
    pthread_once(&prio_once, prio_init);
    rt_lock(&wait_lock);
    __atomic_store_n(&o->priority, p, __ATOMIC_RELAXED);
    prio_active = 1;
    prio_track_locked(o);
    prio_apply_locked(o);
    rt_unlock(&wait_lock);
    return TRUE;
}

API(kernel32, int, GetThreadPriority, (HANDLE h))
{
    aw_object *o = thread_of(h);
    int pid = !o && h != (HANDLE)-1 ? aw_process_pid(h) : 0;
    if (pid == (int)getpid())
        o = main_thread_obj;
    if (o)
        return __atomic_load_n(&o->priority, __ATOMIC_RELAXED);
    if (pid)
        return aw_process_get_thread_priority(h);
    aw_set_last_error(6);
    return 0x7fffffff; /* THREAD_PRIORITY_ERROR_RETURN */
}

/* The boost flag has no scheduler behind it on Linux; it is kept so Get returns what Set stored. */
API(kernel32, BOOL, SetThreadPriorityBoost, (HANDLE h, BOOL disable))
{
    aw_object *o = thread_of(h);
    if (!o) {
        aw_set_last_error(6);
        return FALSE;
    }
    o->boost_disabled = disable != 0;
    return TRUE;
}

API(kernel32, BOOL, GetThreadPriorityBoost, (HANDLE h, BOOL *disabled))
{
    aw_object *o = thread_of(h);
    if (!o) {
        aw_set_last_error(6);
        return FALSE;
    }
    if (!disabled) {
        aw_set_last_error(87);
        return FALSE;
    }
    *disabled = o->boost_disabled;
    return TRUE;
}

/* Whether the thread has I/O requests outstanding. Every request here either completes before its
 * call returns or is serviced by the runtime independently of the thread that issued it (its
 * completion goes to an event, a port or the thread's APC queue), so a thread never holds I/O that
 * its exit would cancel: FALSE. .NET's thread pool asks before a worker thread retires. */
API(kernel32, BOOL, GetThreadIOPendingFlag, (HANDLE h, BOOL *pending))
{
    if (!thread_of(h)) {
        aw_set_last_error(6);
        return FALSE;
    }
    if (!pending) {
        aw_set_last_error(998); /* ERROR_NOACCESS */
        return FALSE;
    }
    *pending = FALSE;
    return TRUE;
}

/* The ideal processor is a scheduling hint that Windows may ignore, so it is remembered and not
 * enforced with an affinity mask (that would pin the thread, which Windows does not do).
 * MAXIMUM_PROCESSOR (0xFF) queries without changing. Returns the previous value or -1. */
API(kernel32, DWORD, SetThreadIdealProcessor, (HANDLE h, DWORD ideal))
{
    aw_object *o = thread_of(h);
    if (!o) {
        aw_set_last_error(6);
        return (DWORD)-1;
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ideal != 0xff && (ncpu < 1 || ideal >= (DWORD)ncpu || ideal >= 64)) {
        aw_set_last_error(87);
        return (DWORD)-1;
    }
    DWORD prev = (DWORD)o->ideal_cpu;
    if (ideal != 0xff)
        o->ideal_cpu = (int)ideal;
    return prev;
}

/* OpenThread: a new handle to a running thread of this process, found by thread id. Threads
 * created by the runtime and the main thread are known; an id that is not a live thread of this
 * process fails with ERROR_INVALID_PARAMETER like Windows. */
API(kernel32, HANDLE, OpenThread, (DWORD access, BOOL inherit, DWORD tid))
{
    (void)access;
    aw_object *found = NULL;
    rt_lock(&wait_lock);
    for (aw_object *o = thread_registry; o; o = o->next_thread)
        if (o->tid == tid && !o->finished) {
            found = o;
            break;
        }
    rt_unlock(&wait_lock);
    if (!found || !tid) {
        aw_set_last_error(87);
        return NULL;
    }
    HANDLE h = NULL;
    rt_lock(&handle_lock);
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = found;
            found->refs++;
            h = (HANDLE)(uintptr_t)(i * 4);
            break;
        }
    rt_unlock(&handle_lock);
    if (!h) {
        aw_set_last_error(8);
        return NULL;
    }
    if (inherit)
        found->inherit = 1;
    return h;
}

/* FreeLibraryAndExitThread: FreeLibrary, then ExitThread. The caller's code may live in the
 * module being unloaded, so nothing from the module runs after FreeLibrary returns. */
API(kernel32, void, FreeLibraryAndExitThread, (HMODULE mod, DWORD code))
{
    extern BOOL WINAPI __aw_kernel32_FreeLibrary(HMODULE);
    if (mod)
        __aw_kernel32_FreeLibrary(mod);
    __aw_kernel32_ExitThread(code);
    __builtin_unreachable();
}
API(kernel32, DWORD_PTR, SetThreadAffinityMask, (HANDLE h, DWORD_PTR m)) { return 1; }
API(kernel32, HRESULT, SetThreadDescription, (HANDLE h, const WCHAR *d)) { return 0; }
API(kernel32, BOOL, SwitchToThread, (void)) { sched_yield(); return TRUE; }
API(kernel32, DWORD, GetCurrentProcessorNumber, (void)) { return (DWORD)sched_getcpu(); }

static double it_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
API(kernel32, void, Sleep, (DWORD ms))
{
    double t0 = aw_itrace_on ? it_ms() : 0;
    if (ms == 0) {
        sched_yield();
    } else {
        struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
            ;
    }
    ITRACE("sync: Sleep(%u) took %.2f ms, from %p", ms, it_ms() - t0, __builtin_return_address(0));
}
static DWORD wait_alertable(DWORD n, const HANDLE *hs, BOOL all, DWORD ms);
API(kernel32, DWORD, SleepEx, (DWORD ms, BOOL alertable))
{
    if (!alertable) {
        __aw_kernel32_Sleep(ms);
        return 0;
    }
    return wait_alertable(0, NULL, FALSE, ms) == 192 ? 192 : 0; /* WAIT_IO_COMPLETION */
}

/* ---- waitable objects ------------------------------------------------------ */
static HANDLE find_named(int type, const char *name)
{
    if (!name)
        return NULL;
    rt_lock(&handle_lock);
    for (int i = 1; i < MAX_HANDLES; i++)
        if (handles[i] && handles[i]->type == type && handles[i]->name && !strcmp(handles[i]->name, name)) {
            handles[i]->refs++;
            aw_object *o = handles[i];
            rt_unlock(&handle_lock);
            HANDLE h = NULL;
            rt_lock(&handle_lock);
            for (int j = 1; j < MAX_HANDLES; j++)
                if (!handles[j]) {
                    handles[j] = o;
                    h = (HANDLE)(uintptr_t)(j * 4);
                    break;
                }
            rt_unlock(&handle_lock);
            return h;
        }
    rt_unlock(&handle_lock);
    return NULL;
}

static HANDLE create_event(BOOL manual, BOOL initial, const char *name)
{
    HANDLE h = find_named(H_EVENT, name);
    if (h) {
        aw_set_last_error(183);
        return h;
    }
    aw_object *o = aw_object_new(H_EVENT);
    o->manual_reset = manual;
    o->signaled = initial;
    o->name = name ? strdup(name) : NULL;
    aw_set_last_error(0);
    return aw_handle_alloc(H_EVENT, o);
}

API(kernel32, HANDLE, CreateEventA, (void *sa, BOOL manual, BOOL initial, const char *name))
{
    return create_event(manual, initial, name);
}
API(kernel32, HANDLE, CreateEventW, (void *sa, BOOL manual, BOOL initial, const WCHAR *name))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = create_event(manual, initial, n);
    free(n);
    return h;
}
API(kernel32, HANDLE, CreateEventExA, (void *sa, const char *name, DWORD flags, DWORD access))
{
    return create_event(flags & 1, (flags & 2) != 0, name);
}
API(kernel32, HANDLE, CreateEventExW, (void *sa, const WCHAR *name, DWORD flags, DWORD access))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = create_event(flags & 1, (flags & 2) != 0, n);
    free(n);
    return h;
}
/* OpenEvent: the named event of this process (CreateEvent with a name); a NULL name is invalid */
static HANDLE open_event(const char *name)
{
    if (!name) {
        aw_set_last_error(87); /* ERROR_INVALID_PARAMETER */
        return NULL;
    }
    HANDLE h = find_named(H_EVENT, name);
    aw_set_last_error(h ? 0 : 2); /* ERROR_FILE_NOT_FOUND */
    return h;
}
API(kernel32, HANDLE, OpenEventA, (DWORD access, BOOL inherit, const char *name))
{
    return open_event(name);
}
API(kernel32, HANDLE, OpenEventW, (DWORD access, BOOL inherit, const WCHAR *name))
{
    if (!name) {
        aw_set_last_error(87);
        return NULL;
    }
    char *n = aw_w2u(name, -1);
    HANDLE h = open_event(n);
    free(n);
    return h;
}

API(kernel32, BOOL, SetEvent, (HANDLE h))
{
    aw_object *o = aw_handle_get(h, H_EVENT);
    if (!o)
        return FALSE;
    rt_lock(&wait_lock);
    o->signaled = 1;
    wake_obj(o);
    rt_unlock(&wait_lock);
    return TRUE;
}
API(kernel32, BOOL, ResetEvent, (HANDLE h))
{
    aw_object *o = aw_handle_get(h, H_EVENT);
    if (!o)
        return FALSE;
    rt_lock(&wait_lock);
    o->signaled = 0;
    rt_unlock(&wait_lock);
    return TRUE;
}
API(kernel32, BOOL, PulseEvent, (HANDLE h))
{
    __aw_kernel32_SetEvent(h);
    sched_yield();
    return __aw_kernel32_ResetEvent(h);
}

static HANDLE create_mutex(BOOL owned, const char *name)
{
    HANDLE h = find_named(H_MUTEX, name);
    if (h) {
        aw_set_last_error(183);
        return h;
    }
    aw_object *o = aw_object_new(H_MUTEX);
    if (owned) {
        o->owner = aw_current_tid();
        o->recursion = 1;
    }
    o->name = name ? strdup(name) : NULL;
    aw_set_last_error(0);
    return aw_handle_alloc(H_MUTEX, o);
}
API(kernel32, HANDLE, CreateMutexA, (void *sa, BOOL owned, const char *name)) { return create_mutex(owned, name); }
API(kernel32, HANDLE, CreateMutexW, (void *sa, BOOL owned, const WCHAR *name))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = create_mutex(owned, n);
    free(n);
    return h;
}
API(kernel32, HANDLE, CreateMutexExW, (void *sa, const WCHAR *name, DWORD flags, DWORD access))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = create_mutex(flags & 1, n);
    free(n);
    return h;
}
static HANDLE open_mutex(const char *name)
{
    HANDLE h = find_named(H_MUTEX, name);
    if (!h)
        aw_set_last_error(2); /* ERROR_FILE_NOT_FOUND, as Windows reports for a missing named mutex */
    return h;
}
API(kernel32, HANDLE, OpenMutexA, (DWORD access, BOOL inherit, const char *name)) { return open_mutex(name); }
API(kernel32, HANDLE, OpenMutexW, (DWORD access, BOOL inherit, const WCHAR *name))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = open_mutex(n);
    free(n);
    return h;
}
API(kernel32, BOOL, ReleaseMutex, (HANDLE h))
{
    aw_object *o = aw_handle_get(h, H_MUTEX);
    if (!o)
        return FALSE;
    rt_lock(&wait_lock);
    if (o->owner != aw_current_tid()) {
        rt_unlock(&wait_lock);
        aw_set_last_error(288);
        return FALSE;
    }
    if (--o->recursion == 0) {
        o->owner = 0;
        wake_obj(o);
    }
    rt_unlock(&wait_lock);
    return TRUE;
}

static HANDLE create_sem(LONG initial, LONG max, const char *name)
{
    HANDLE h = find_named(H_SEM, name);
    if (h) {
        aw_set_last_error(183);
        return h;
    }
    aw_object *o = aw_object_new(H_SEM);
    o->count = initial;
    o->maxcount = max;
    o->name = name ? strdup(name) : NULL;
    aw_set_last_error(0);
    return aw_handle_alloc(H_SEM, o);
}
API(kernel32, HANDLE, CreateSemaphoreA, (void *sa, LONG initial, LONG max, const char *name))
{
    return create_sem(initial, max, name);
}
API(kernel32, HANDLE, CreateSemaphoreW, (void *sa, LONG initial, LONG max, const WCHAR *name))
{
    char *n = aw_w2u(name, -1);
    HANDLE h = create_sem(initial, max, n);
    free(n);
    return h;
}
API(kernel32, HANDLE, CreateSemaphoreExW,
    (void *sa, LONG initial, LONG max, const WCHAR *name, DWORD flags, DWORD access))
{
    return __aw_kernel32_CreateSemaphoreW(sa, initial, max, name);
}
static HANDLE open_sem(const char *name)
{
    if (!name) {
        aw_set_last_error(87);
        return NULL;
    }
    HANDLE h = find_named(H_SEM, name);
    aw_set_last_error(h ? 0 : 2); /* ERROR_FILE_NOT_FOUND for a missing named semaphore */
    return h;
}
API(kernel32, HANDLE, OpenSemaphoreA, (DWORD access, BOOL inherit, const char *name)) { return open_sem(name); }
API(kernel32, HANDLE, OpenSemaphoreW, (DWORD access, BOOL inherit, const WCHAR *name))
{
    char *n = name ? aw_w2u(name, -1) : NULL;
    HANDLE h = open_sem(n);
    free(n);
    return h;
}
API(kernel32, BOOL, ReleaseSemaphore, (HANDLE h, LONG n, LONG *prev))
{
    aw_object *o = aw_handle_get(h, H_SEM);
    if (!o)
        return FALSE;
    rt_lock(&wait_lock);
    if (prev)
        *prev = o->count;
    if (o->count + n > o->maxcount) {
        rt_unlock(&wait_lock);
        aw_set_last_error(298);
        return FALSE;
    }
    o->count += n;
    wake_obj(o);
    rt_unlock(&wait_lock);
    return TRUE;
}

/* returns 1 if object is signaled (and consumes it when acquire) */
static int check_obj(aw_object *o, int acquire)
{
    DWORD me = aw_current_tid();
    switch (o->type) {
    case H_EVENT:
    case H_TIMER:
        if (!o->signaled)
            return 0;
        if (acquire && !o->manual_reset)
            o->signaled = 0;
        return 1;
    case H_MUTEX:
        if (o->owner && o->owner != me)
            return 0;
        if (acquire) {
            o->owner = me;
            o->recursion++;
        }
        return 1;
    case H_SEM:
        if (o->count <= 0)
            return 0;
        if (acquire)
            o->count--;
        return 1;
    case H_THREAD:
        return o->finished;
    case H_PROCESS:
        return o->finished;
    default:
        return 1; /* files, console: always signaled */
    }
}

extern int aw_process_poll(aw_object *o); /* for child processes */

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* ---- APCs (QueueUserAPC) ---------------------------------------------------
 * One FIFO per target thread id, under wait_lock: an alertable wait checks it in its loop, and
 * QueueUserAPC wakes every waiter so that the target sees its APC. */
typedef void(WINAPI *APCPROC)(ULONG_PTR);
struct apc {
    DWORD tid;
    APCPROC fn;
    ULONG_PTR arg;
    struct apc *next;
};
static struct apc *apc_head, **apc_tail = &apc_head;

static int apc_pending_locked(DWORD tid)
{
    for (struct apc *a = apc_head; a; a = a->next)
        if (a->tid == tid)
            return 1;
    return 0;
}

/* queues an APC for thread `tid` from any thread (QueueUserAPC and the runtime's own completion
 * routines, e.g. ReadFileEx); 0 when out of memory */
int aw_apc_queue(DWORD tid, void(WINAPI *fn)(ULONG_PTR), ULONG_PTR arg)
{
    struct apc *a = calloc(1, sizeof *a);
    if (!a)
        return 0;
    a->tid = tid;
    a->fn = fn;
    a->arg = arg;
    rt_lock(&wait_lock);
    *apc_tail = a;
    apc_tail = &a->next;
    signal_all(); /* an alertable waiter re-checks its queue */
    rt_unlock(&wait_lock);
    return 1;
}

/* non-zero when an APC is queued for thread `tid` */
int aw_apc_pending(DWORD tid)
{
    rt_lock(&wait_lock);
    int r = apc_pending_locked(tid);
    rt_unlock(&wait_lock);
    return r;
}

/* runs the APCs queued for thread `tid` (the calling thread), in order; returns how many ran */
int aw_apc_run(DWORD tid)
{
    struct apc *mine = NULL, **mt = &mine;
    rt_lock(&wait_lock);
    for (struct apc **pp = &apc_head; *pp;) {
        struct apc *a = *pp;
        if (a->tid == tid) {
            *pp = a->next;
            a->next = NULL;
            *mt = a;
            mt = &a->next;
        } else
            pp = &a->next;
    }
    apc_tail = &apc_head;
    while (*apc_tail)
        apc_tail = &(*apc_tail)->next;
    rt_unlock(&wait_lock);
    int n = 0;
    while (mine) {
        struct apc *a = mine;
        mine = a->next;
        a->fn(a->arg);
        free(a);
        n++;
    }
    return n;
}

static DWORD wait_core(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, int alertable);

DWORD aw_wait_multiple(DWORD n, const HANDLE *hs, BOOL all, DWORD ms)
{
    if (!aw_itrace_on)
        return wait_core(n, hs, all, ms, 0);
    double t0 = it_ms();
    DWORD r = wait_core(n, hs, all, ms, 0);
    double dt = it_ms() - t0;
    if (dt > 2)
        aw_itrace("sync: wait(%u handles, first %p, %d ms) -> %u after %.2f ms", n, n ? hs[0] : NULL, (int)ms, r, dt);
    return r;
}

/* alertable waits: WAIT_IO_COMPLETION (192) after running the APCs that ended the wait. With n == 0
 * it is an alertable sleep (SleepEx). */
static DWORD wait_alertable(DWORD n, const HANDLE *hs, BOOL all, DWORD ms)
{
    DWORD r = wait_core(n, hs, all, ms, 1);
    if (r == 192)
        aw_apc_run(aw_current_tid());
    return r;
}

static DWORD wait_core(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, int alertable)
{
    aw_object *objs[64];
    DWORD self = alertable ? aw_current_tid() : 0;
    if ((n == 0 && !alertable) || n > 64) {
        aw_set_last_error(87);
        return (DWORD)-1;
    }
    int has_proc = 0;
    for (DWORD i = 0; i < n; i++) {
        HANDLE h = hs[i];
        if (h == (HANDLE)-2)
            h = aw_current_thread_handle();
        objs[i] = aw_handle_object(h);
        if (!objs[i]) {
            aw_set_last_error(6);
            return (DWORD)-1;
        }
        has_proc |= objs[i]->type == H_PROCESS;
    }
    int64_t deadline = ms == 0xffffffff ? -1 : mono_ns() + (int64_t)ms * 1000000;
    struct waiter me = {0};
    struct wnode nodes[64];
    int registered = 0;
    DWORD ret = 258; /* WAIT_TIMEOUT */
    rt_lock(&wait_lock);
    for (;;) {
        if (alertable && apc_pending_locked(self)) {
            ret = 192; /* WAIT_IO_COMPLETION */
            break;
        }
        if (has_proc)
            for (DWORD i = 0; i < n; i++)
                if (objs[i]->type == H_PROCESS && !objs[i]->finished)
                    aw_process_poll(objs[i]);
        if (n && all) {
            DWORD ok = 0;
            for (DWORD i = 0; i < n; i++)
                ok += check_obj(objs[i], 0);
            if (ok == n) {
                for (DWORD i = 0; i < n; i++)
                    check_obj(objs[i], 1);
                ret = 0;
                break;
            }
        } else {
            DWORD i = 0;
            while (i < n && !check_obj(objs[i], 1))
                i++;
            if (i < n) {
                ret = i;
                break;
            }
        }
        if (ms == 0)
            break;
        int64_t rel = -1;
        if (deadline >= 0) {
            rel = deadline - mono_ns();
            if (rel <= 0)
                break;
        }
        if (has_proc && (rel < 0 || rel > 10000000))
            rel = 10000000; /* child processes are polled every 10 ms */
        if (!registered) {
            for (DWORD i = 0; i < n; i++) { /* none for an alertable sleep: all_waiters wakes it */
                nodes[i].w = &me;
                nodes[i].prev = NULL;
                nodes[i].next = objs[i]->wq;
                if (objs[i]->wq)
                    objs[i]->wq->prev = &nodes[i];
                objs[i]->wq = &nodes[i];
            }
            me.prev = NULL;
            me.next = all_waiters;
            if (all_waiters)
                all_waiters->prev = &me;
            all_waiters = &me;
            registered = 1;
        }
        me.wake = 0;
        rt_unlock(&wait_lock);
        struct timespec ts = {(time_t)(rel / 1000000000), (long)(rel % 1000000000)};
        futex_wait(&me.wake, 0, rel >= 0 ? &ts : NULL);
        rt_lock(&wait_lock);
    }
    if (registered) {
        for (DWORD i = 0; i < n; i++) {
            struct wnode *x = &nodes[i];
            if (x->prev)
                x->prev->next = x->next;
            else
                objs[i]->wq = x->next;
            if (x->next)
                x->next->prev = x->prev;
        }
        if (me.prev)
            me.prev->next = me.next;
        else
            all_waiters = me.next;
        if (me.next)
            me.next->prev = me.prev;
    }
    rt_unlock(&wait_lock);
    return ret;
}

void aw_wait_signal(void)
{
    rt_lock(&wait_lock);
    signal_all();
    rt_unlock(&wait_lock);
}
void aw_wait_lock(void) { rt_lock(&wait_lock); }
void aw_wait_unlock(void) { signal_all(); rt_unlock(&wait_lock); }
void aw_obj_set_finished(aw_object *o, DWORD code)
{
    o->finished = 1;
    o->exit_code = code;
}
DWORD aw_obj_exit_code(aw_object *o) { return o->exit_code; }
int aw_obj_finished(aw_object *o) { return o->finished; }

API(kernel32, DWORD, WaitForSingleObject, (HANDLE h, DWORD ms)) { return aw_wait_multiple(1, &h, FALSE, ms); }
API(kernel32, DWORD, WaitForSingleObjectEx, (HANDLE h, DWORD ms, BOOL alertable))
{
    return alertable ? wait_alertable(1, &h, FALSE, ms) : aw_wait_multiple(1, &h, FALSE, ms);
}
API(kernel32, DWORD, WaitForMultipleObjects, (DWORD n, const HANDLE *h, BOOL all, DWORD ms))
{
    return aw_wait_multiple(n, h, all, ms);
}
API(kernel32, DWORD, WaitForMultipleObjectsEx, (DWORD n, const HANDLE *h, BOOL all, DWORD ms, BOOL alertable))
{
    if (alertable && n == 0) /* an alertable sleep is SleepEx's job; with no handles this is invalid */
        return aw_set_last_error(87), (DWORD)-1;
    return alertable ? wait_alertable(n, h, all, ms) : aw_wait_multiple(n, h, all, ms);
}

API(kernel32, DWORD, QueueUserAPC, (APCPROC fn, HANDLE thread, ULONG_PTR arg))
{
    DWORD tid;
    if (thread == (HANDLE)-2)
        tid = aw_current_tid();
    else {
        aw_object *o = aw_handle_get(thread, H_THREAD);
        if (!o)
            return aw_set_last_error(6), 0;
        if (o->finished)
            return aw_set_last_error(31 /* ERROR_GEN_FAILURE */), 0;
        tid = o->tid;
    }
    if (!fn)
        return aw_set_last_error(87), 0;
    if (!aw_apc_queue(tid, fn, arg))
        return aw_set_last_error(8), 0;
    return 1;
}
API(kernel32, DWORD, SignalObjectAndWait, (HANDLE sig, HANDLE wait, DWORD ms, BOOL alertable))
{
    aw_object *o = aw_handle_object(sig);
    if (o && o->type == H_EVENT)
        __aw_kernel32_SetEvent(sig);
    else if (o && o->type == H_MUTEX)
        __aw_kernel32_ReleaseMutex(sig);
    else if (o && o->type == H_SEM)
        __aw_kernel32_ReleaseSemaphore(sig, 1, NULL);
    DWORD r = alertable ? wait_alertable(1, &wait, FALSE, ms) : aw_wait_multiple(1, &wait, FALSE, ms);
    return r;
}

/* ---- futex based primitives ------------------------------------------------ */
static void futex_wait(volatile int *addr, int val, const struct timespec *rel)
{
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, rel, NULL, 0);
}
static void futex_wake(volatile int *addr, int n) { syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0); }

/* CRITICAL_SECTION layout (x64, 40 bytes):
 *  0 DebugInfo, 8 LockCount, 12 RecursionCount, 16 OwningThread, 24 LockSemaphore, 32 SpinCount
 * We use LockSemaphore's low 32 bits as futex word. */
typedef struct {
    void *DebugInfo;
    LONG LockCount;
    LONG RecursionCount;
    HANDLE OwningThread;
    HANDLE LockSemaphore;
    ULONG_PTR SpinCount;
} CRITICAL_SECTION;

static volatile int *cs_word(CRITICAL_SECTION *cs) { return (volatile int *)&cs->LockSemaphore; }

API(kernel32, void, InitializeCriticalSection, (CRITICAL_SECTION * cs))
{
    memset(cs, 0, sizeof *cs);
    cs->LockCount = -1;
}
API(kernel32, BOOL, InitializeCriticalSectionAndSpinCount, (CRITICAL_SECTION * cs, DWORD spin))
{
    __aw_kernel32_InitializeCriticalSection(cs);
    cs->SpinCount = spin;
    return TRUE;
}
API(kernel32, BOOL, InitializeCriticalSectionEx, (CRITICAL_SECTION * cs, DWORD spin, DWORD flags))
{
    return __aw_kernel32_InitializeCriticalSectionAndSpinCount(cs, spin);
}
API(kernel32, DWORD, SetCriticalSectionSpinCount, (CRITICAL_SECTION * cs, DWORD spin))
{
    DWORD old = (DWORD)cs->SpinCount;
    cs->SpinCount = spin;
    return old;
}
API(kernel32, void, DeleteCriticalSection, (CRITICAL_SECTION * cs)) {}

API(kernel32, void, EnterCriticalSection, (CRITICAL_SECTION * cs))
{
    DWORD me = aw_current_tid();
    if ((DWORD)(uintptr_t)cs->OwningThread == me) {
        cs->RecursionCount++;
        return;
    }
    volatile int *w = cs_word(cs);
    int c = __sync_val_compare_and_swap(w, 0, 1);
    if (c != 0) {
        if (c != 2)
            c = __sync_lock_test_and_set(w, 2);
        double t0 = aw_itrace_on ? it_ms() : 0;
        while (c != 0) {
            futex_wait(w, 2, NULL);
            c = __sync_lock_test_and_set(w, 2);
        }
        if (aw_itrace_on && it_ms() - t0 > 2)
            aw_itrace("sync: EnterCriticalSection %p blocked %.2f ms (owner %lu), from %p", (void *)cs, it_ms() - t0,
                      (unsigned long)(uintptr_t)cs->OwningThread, __builtin_return_address(0));
    }
    cs->OwningThread = (HANDLE)(uintptr_t)me;
    cs->RecursionCount = 1;
    cs->LockCount = 0;
}
API(kernel32, BOOL, TryEnterCriticalSection, (CRITICAL_SECTION * cs))
{
    DWORD me = aw_current_tid();
    if ((DWORD)(uintptr_t)cs->OwningThread == me) {
        cs->RecursionCount++;
        return TRUE;
    }
    if (__sync_val_compare_and_swap(cs_word(cs), 0, 1) != 0)
        return FALSE;
    cs->OwningThread = (HANDLE)(uintptr_t)me;
    cs->RecursionCount = 1;
    cs->LockCount = 0;
    return TRUE;
}
API(kernel32, void, LeaveCriticalSection, (CRITICAL_SECTION * cs))
{
    if (--cs->RecursionCount > 0)
        return;
    cs->OwningThread = 0;
    cs->LockCount = -1;
    volatile int *w = cs_word(cs);
    if (__sync_fetch_and_sub(w, 1) != 1) {
        *w = 0;
        futex_wake(w, 1);
    }
}

/* SRW locks: one pointer-sized word.  x86-64 (8 bytes) = {word, seq}.
 * word: bit 0 exclusive owner, bits 1..30 reader count * 2, bit 31 "a thread may be sleeping".
 * Sleepers wait on seq; a release only bumps seq and makes the futex call when bit 31 is set,
 * so uncontended acquire/release stays in user space.
 * x86 (4 bytes, and the next word of a structure is another object): the word alone, sleepers wait
 * on it expecting the value they saw with bit 31 set; every release clears bit 31 and wakes them. */
#if AW_X86
typedef struct { volatile int word; } SRW;
#else
typedef struct { volatile int word; volatile int seq; } SRW;
#endif
#define SRW_WAITERS ((int)0x80000000u)

#if AW_X86
#define SRW_SEQ(s) 0
static void srw_sleep(SRW *s, int w, int seq)
{
    (void)seq;
    /* publish that we sleep; if the word moved meanwhile, retry instead */
    if (!(w & SRW_WAITERS) && !__sync_bool_compare_and_swap(&s->word, w, w | SRW_WAITERS))
        return;
    futex_wait(&s->word, w | SRW_WAITERS, NULL);
}
static void srw_wake(SRW *s) { futex_wake(&s->word, 0x7fffffff); }
#else
#define SRW_SEQ(s) __atomic_load_n(&(s)->seq, __ATOMIC_SEQ_CST)
static void srw_sleep(SRW *s, int w, int seq)
{
    /* publish that we sleep; if the word moved meanwhile, retry instead */
    if (!(w & SRW_WAITERS) && !__sync_bool_compare_and_swap(&s->word, w, w | SRW_WAITERS))
        return;
    futex_wait(&s->seq, seq, NULL);
}
static void srw_wake(SRW *s)
{
    __sync_fetch_and_add(&s->seq, 1);
    futex_wake(&s->seq, 0x7fffffff);
}
#endif

API(kernel32, void, InitializeSRWLock, (void **l)) { *l = NULL; }
API(kernel32, void, AcquireSRWLockExclusive, (void **l))
{
    SRW *s = (SRW *)l;
    if (__sync_bool_compare_and_swap(&s->word, 0, 1))
        return;
    double t0 = aw_itrace_on ? it_ms() : 0;
    for (;;) {
        int seq = SRW_SEQ(s); /* before the word (see srw_sleep) */
        int w = __atomic_load_n(&s->word, __ATOMIC_SEQ_CST);
        if (!(w & ~SRW_WAITERS)) {
            if (__sync_bool_compare_and_swap(&s->word, w, w | 1)) {
                if (aw_itrace_on && it_ms() - t0 > 2)
                    aw_itrace("sync: SRW lock %p blocked %.2f ms, from %p", (void *)l, it_ms() - t0, __builtin_return_address(0));
                return;
            }
            continue;
        }
        srw_sleep(s, w, seq);
    }
}
API(kernel32, BYTE, TryAcquireSRWLockExclusive, (void **l))
{
    SRW *s = (SRW *)l;
    int w = s->word;
    return !(w & ~SRW_WAITERS) && __sync_bool_compare_and_swap(&s->word, w, w | 1);
}
API(kernel32, void, ReleaseSRWLockExclusive, (void **l))
{
    SRW *s = (SRW *)l;
    if (__atomic_exchange_n(&s->word, 0, __ATOMIC_SEQ_CST) & SRW_WAITERS)
        srw_wake(s);
}
API(kernel32, void, AcquireSRWLockShared, (void **l))
{
    SRW *s = (SRW *)l;
    for (;;) {
        int seq = SRW_SEQ(s);
        int w = __atomic_load_n(&s->word, __ATOMIC_SEQ_CST);
        if (!(w & 1)) {
            if (__sync_bool_compare_and_swap(&s->word, w, w + 2))
                return;
            continue;
        }
        srw_sleep(s, w, seq);
    }
}
API(kernel32, BYTE, TryAcquireSRWLockShared, (void **l))
{
    SRW *s = (SRW *)l;
    int w = s->word;
    return !(w & 1) && __sync_bool_compare_and_swap(&s->word, w, w + 2);
}
API(kernel32, void, ReleaseSRWLockShared, (void **l))
{
    SRW *s = (SRW *)l;
    int w = __sync_sub_and_fetch(&s->word, 2);
    if (w == SRW_WAITERS && __sync_bool_compare_and_swap(&s->word, SRW_WAITERS, 0))
        srw_wake(s);
}

/* condition variables: pointer-sized word; a wake makes the futex call only when a thread sleeps
 * (sleepers is raised before seq is read, both sequentially consistent).
 * x86-64 (8 bytes) = {seq, sleepers}.  x86 (4 bytes): one word, sleepers in the low 16 bits, seq in the
 * high 16; a sleeper waits expecting the word it saw (a thread joining the sleepers in between only
 * makes the call return early: a spurious wake-up, which condition variables allow). */
#if AW_X86
typedef struct { volatile unsigned w; } CV;
#define CV_SEQ(c) (&(c)->w)
#define CV_SEQ_ADD(c) __atomic_add_fetch(&(c)->w, 0x10000u, __ATOMIC_SEQ_CST)
#define CV_SLEEPERS(c) (__atomic_load_n(&(c)->w, __ATOMIC_SEQ_CST) & 0xffffu)
#define CV_SLEEP_ADD(c, d) __atomic_add_fetch(&(c)->w, (unsigned)(d), __ATOMIC_SEQ_CST)
#define CV_SNAPSHOT(c) ((int)__atomic_load_n(&(c)->w, __ATOMIC_SEQ_CST))
#else
typedef struct { volatile int seq; volatile int sleepers; } CV;
#define CV_SEQ(c) (&(c)->seq)
#define CV_SEQ_ADD(c) __atomic_add_fetch(&(c)->seq, 1, __ATOMIC_SEQ_CST)
#define CV_SLEEPERS(c) __atomic_load_n(&(c)->sleepers, __ATOMIC_SEQ_CST)
#define CV_SLEEP_ADD(c, d) __atomic_add_fetch(&(c)->sleepers, (d), __ATOMIC_SEQ_CST)
#define CV_SNAPSHOT(c) __atomic_load_n(&(c)->seq, __ATOMIC_SEQ_CST)
#endif
API(kernel32, void, InitializeConditionVariable, (void **cv)) { *cv = NULL; }
API(kernel32, void, WakeConditionVariable, (void **cv))
{
    CV *c = (CV *)cv;
    CV_SEQ_ADD(c);
    if (CV_SLEEPERS(c))
        futex_wake((volatile int *)CV_SEQ(c), 1);
}
API(kernel32, void, WakeAllConditionVariable, (void **cv))
{
    CV *c = (CV *)cv;
    CV_SEQ_ADD(c);
    if (CV_SLEEPERS(c))
        futex_wake((volatile int *)CV_SEQ(c), 0x7fffffff);
}
static BOOL cv_wait(void **cv, DWORD ms, void (*unlock)(void *), void (*lock)(void *), void *arg, void *caller)
{
    double t0 = aw_itrace_on ? it_ms() : 0;
    CV *c = (CV *)cv;
    CV_SLEEP_ADD(c, 1);
    int seq = CV_SNAPSHOT(c);
    unlock(arg);
    struct timespec ts, *pts = NULL;
    if (ms != 0xffffffff) {
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (long)(ms % 1000) * 1000000;
        pts = &ts;
    }
    long r = syscall(SYS_futex, CV_SEQ(c), FUTEX_WAIT_PRIVATE, seq, pts, NULL, 0);
    int timedout = r == -1 && errno == ETIMEDOUT;
    CV_SLEEP_ADD(c, -1);
    lock(arg);
    if (aw_itrace_on && it_ms() - t0 > 2)
        aw_itrace("sync: condition variable %p wait (%d ms) %.2f ms%s, from %p", (void *)cv, (int)ms, it_ms() - t0,
                  timedout ? " timed out" : "", caller);
    if (timedout) {
        aw_set_last_error(1460); /* ERROR_TIMEOUT */
        return FALSE;
    }
    return TRUE;
}
static void cs_unlock(void *a) { __aw_kernel32_LeaveCriticalSection(a); }
static void cs_lock(void *a) { __aw_kernel32_EnterCriticalSection(a); }
static void srw_unlock_x(void *a) { __aw_kernel32_ReleaseSRWLockExclusive(a); }
static void srw_lock_x(void *a) { __aw_kernel32_AcquireSRWLockExclusive(a); }
static void srw_unlock_s(void *a) { __aw_kernel32_ReleaseSRWLockShared(a); }
static void srw_lock_s(void *a) { __aw_kernel32_AcquireSRWLockShared(a); }

API(kernel32, BOOL, SleepConditionVariableCS, (void **cv, CRITICAL_SECTION *cs, DWORD ms))
{
    int rec = cs->RecursionCount;
    cs->RecursionCount = 1;
    BOOL r = cv_wait(cv, ms, cs_unlock, cs_lock, cs, __builtin_return_address(0));
    cs->RecursionCount = rec;
    return r;
}
API(kernel32, BOOL, SleepConditionVariableSRW, (void **cv, void **srw, DWORD ms, ULONG flags))
{
    if (flags & 1) /* CONDITION_VARIABLE_LOCKMODE_SHARED */
        return cv_wait(cv, ms, srw_unlock_s, srw_lock_s, srw, __builtin_return_address(0));
    return cv_wait(cv, ms, srw_unlock_x, srw_lock_x, srw, __builtin_return_address(0));
}

/* WaitOnAddress family */
static BOOL wait_on_address(volatile void *addr, void *cmp, SIZE_T size, DWORD ms);
API(kernel32, BOOL, WaitOnAddress, (volatile void *addr, void *cmp, SIZE_T size, DWORD ms))
{
    if (!aw_itrace_on)
        return wait_on_address(addr, cmp, size, ms);
    double t0 = it_ms();
    BOOL r = wait_on_address(addr, cmp, size, ms);
    if (it_ms() - t0 > 2)
        aw_itrace("sync: WaitOnAddress %p (%d ms) %.2f ms, from %p", (void *)addr, (int)ms, it_ms() - t0, __builtin_return_address(0));
    return r;
}
static BOOL wait_on_address(volatile void *addr, void *cmp, SIZE_T size, DWORD ms)
{
    for (;;) {
        if (memcmp((const void *)addr, cmp, size))
            return TRUE;
        /* futex on the containing aligned int */
        volatile int *w = (volatile int *)((uintptr_t)addr & ~3ul);
        int cur = *w;
        if (memcmp((const void *)addr, cmp, size))
            return TRUE;
        struct timespec ts = {0, 1000000}, *pts = NULL;
        if (ms != 0xffffffff) {
            ts.tv_sec = ms / 1000;
            ts.tv_nsec = (long)(ms % 1000) * 1000000;
            pts = &ts;
        }
        long r = syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, cur, pts, NULL, 0);
        if (r == -1 && errno == ETIMEDOUT) {
            aw_set_last_error(1460);
            return FALSE;
        }
        if (ms != 0xffffffff)
            return TRUE;
    }
}
API(kernel32, void, WakeByAddressSingle, (void *addr)) { futex_wake((volatile int *)((uintptr_t)addr & ~3ul), 0x7fffffff); }
API(kernel32, void, WakeByAddressAll, (void *addr)) { futex_wake((volatile int *)((uintptr_t)addr & ~3ul), 0x7fffffff); }

/* InitOnce */
API(kernel32, BOOL, InitOnceBeginInitialize, (void **once, DWORD flags, BOOL *pending, void **ctx))
{
    volatile int *w = (volatile int *)once;
    for (;;) {
        int v = *w;
        if (v == 2) {
            *pending = FALSE;
            return TRUE;
        }
        if (v == 0 && __sync_bool_compare_and_swap(w, 0, 1)) {
            *pending = TRUE;
            return TRUE;
        }
        if (flags & 2) { /* INIT_ONCE_CHECK_ONLY */
            aw_set_last_error(996);
            return FALSE;
        }
        futex_wait(w, 1, NULL);
    }
}
API(kernel32, BOOL, InitOnceComplete, (void **once, DWORD flags, void *ctx))
{
    volatile int *w = (volatile int *)once;
    *w = (flags & 4) ? 0 : 2; /* INIT_ONCE_INIT_FAILED */
    futex_wake(w, 0x7fffffff);
    return TRUE;
}
typedef BOOL(AWCALL *INITONCEFN)(void **, void *, void **);
API(kernel32, BOOL, InitOnceExecuteOnce, (void **once, INITONCEFN fn, void *param, void **ctx))
{
    BOOL pending;
    if (!__aw_kernel32_InitOnceBeginInitialize(once, 0, &pending, ctx))
        return FALSE;
    if (!pending)
        return TRUE;
    BOOL ok = fn(once, param, ctx);
    __aw_kernel32_InitOnceComplete(once, ok ? 0 : 4, NULL);
    return ok;
}
API(kernel32, void, InitOnceInitialize, (void **once)) { *once = NULL; }

/* ---- TLS / FLS -------------------------------------------------------------- */
extern void **aw_teb_tls_slots(void);
extern void **aw_teb_tls_expansion(void);
static uint8_t tls_used[1088];
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;

API(kernel32, DWORD, TlsAlloc, (void))
{
    pthread_mutex_lock(&tls_lock);
    for (int i = 0; i < 1088; i++)
        if (!tls_used[i]) {
            tls_used[i] = 1;
            pthread_mutex_unlock(&tls_lock);
            return i;
        }
    pthread_mutex_unlock(&tls_lock);
    return 0xffffffff;
}
API(kernel32, BOOL, TlsFree, (DWORD i))
{
    if (i >= 1088)
        return FALSE;
    tls_used[i] = 0;
    return TRUE;
}
static void **tls_slot(DWORD i)
{
    if (i < 64)
        return &aw_teb_tls_slots()[i];
    void **exp = aw_teb_tls_expansion();
    if (!*exp)
        *exp = calloc(1024, sizeof(void *));
    return &((void **)*exp)[i - 64];
}
API(kernel32, void *, TlsGetValue, (DWORD i))
{
    if (__builtin_expect(i < 64, 1)) { /* TEB TlsSlots at 0x1480; success clears the last error */
        void *v;
#if AW_X86
        __asm__ volatile("movl %%fs:0xe10(,%1,4), %0\n\tmovl $0, %%fs:0x34" : "=r"(v) : "r"(i) : "memory");
#else
        __asm__ volatile("movq %%gs:0x1480(,%1,8), %0\n\tmovl $0, %%gs:0x68"
                         : "=r"(v) : "r"((uint64_t)i) : "memory");
#endif
        return v;
    }
    if (i >= 1088) {
        aw_set_last_error(87);
        return NULL;
    }
    aw_set_last_error(0);
    return *tls_slot(i);
}
API(kernel32, BOOL, TlsSetValue, (DWORD i, void *v))
{
    if (i >= 1088) {
        aw_set_last_error(87);
        return FALSE;
    }
    *tls_slot(i) = v;
    return TRUE;
}

typedef void(AWCALL *FLSCB)(void *);
static FLSCB fls_cb[1088];
static uint8_t fls_used[1088];
static __thread void *fls_vals[1088];
API(kernel32, DWORD, FlsAlloc, (FLSCB cb))
{
    pthread_mutex_lock(&tls_lock);
    for (int i = 1; i < 1088; i++)
        if (!fls_used[i]) {
            fls_used[i] = 1;
            fls_cb[i] = cb;
            pthread_mutex_unlock(&tls_lock);
            return i;
        }
    pthread_mutex_unlock(&tls_lock);
    return 0xffffffff;
}
API(kernel32, BOOL, FlsFree, (DWORD i))
{
    if (i >= 1088 || !fls_used[i])
        return FALSE;
    if (fls_cb[i] && fls_vals[i])
        fls_cb[i](fls_vals[i]);
    fls_used[i] = 0;
    fls_cb[i] = NULL;
    fls_vals[i] = NULL;
    return TRUE;
}
API(kernel32, void *, FlsGetValue, (DWORD i))
{
    if (i >= 1088)
        return NULL;
    aw_set_last_error(0);
    return fls_vals[i];
}
/* FlsGetValue2 is the same lookup; the loader exports both names for different CRT versions. */
API(kernel32, void *, FlsGetValue2, (DWORD i))
{
    return __aw_kernel32_FlsGetValue(i);
}
API(kernel32, BOOL, FlsSetValue, (DWORD i, void *v))
{
    if (i >= 1088)
        return FALSE;
    fls_vals[i] = v;
    return TRUE;
}
void aw_fls_thread_exit(void)
{
    for (int i = 1; i < 1088; i++)
        if (fls_used[i] && fls_cb[i] && fls_vals[i]) {
            void *v = fls_vals[i];
            fls_vals[i] = NULL;
            fls_cb[i](v);
        }
}

/* ---- Interlocked SList ------------------------------------------------------ */
typedef struct SLIST_ENTRY { struct SLIST_ENTRY *Next; } SLIST_ENTRY;
#if AW_X86 /* 8 bytes: Next, Depth, Sequence */
typedef struct { SLIST_ENTRY *head; uint16_t depth, seq; } __attribute__((aligned(8))) SLIST_HEADER;
#else
typedef struct { SLIST_ENTRY *head; uint64_t depth; } __attribute__((aligned(16))) SLIST_HEADER;
#endif
static pthread_mutex_t slist_lock = PTHREAD_MUTEX_INITIALIZER;
API(kernel32, void, InitializeSListHead, (SLIST_HEADER * h)) { memset(h, 0, sizeof *h); }
API(kernel32, SLIST_ENTRY *, InterlockedPushEntrySList, (SLIST_HEADER * h, SLIST_ENTRY *e))
{
    pthread_mutex_lock(&slist_lock);
    SLIST_ENTRY *old = h->head;
    e->Next = old;
    h->head = e;
    h->depth++;
    pthread_mutex_unlock(&slist_lock);
    return old;
}
API(kernel32, SLIST_ENTRY *, InterlockedPopEntrySList, (SLIST_HEADER * h))
{
    pthread_mutex_lock(&slist_lock);
    SLIST_ENTRY *e = h->head;
    if (e) {
        h->head = e->Next;
        h->depth--;
    }
    pthread_mutex_unlock(&slist_lock);
    return e;
}
API(kernel32, SLIST_ENTRY *, InterlockedFlushSList, (SLIST_HEADER * h))
{
    pthread_mutex_lock(&slist_lock);
    SLIST_ENTRY *e = h->head;
    h->head = NULL;
    h->depth = 0;
    pthread_mutex_unlock(&slist_lock);
    return e;
}
API(kernel32, USHORT, QueryDepthSList, (SLIST_HEADER * h)) { return (USHORT)h->depth; }
