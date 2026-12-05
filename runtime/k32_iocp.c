/* kernel32: I/O completion ports, the thread-pool work item entry point and the small I/O controls
 * around them.
 *
 * A completion port is a queue of packets (key, bytes, OVERLAPPED) guarded by a mutex and a
 * condition variable; GetQueuedCompletionStatus blocks on it, with an optional timeout. The queue
 * receives packets from PostQueuedCompletionStatus, from overlapped socket I/O (ws2_io.c) and from
 * any other runtime call that uses aw_iocp_complete. CreateIoCompletionPort on a handle records the
 * port and completion key for that handle, so later completions find their queue. There is no
 * concurrency limit and no thread accounting (NumberOfConcurrentThreads is accepted and ignored):
 * the callers that matter (libuv) run their own pool.
 *
 * QueueUserWorkItem runs the callback on a fresh Win32 thread, so it sees a TEB, TLS and the Win32
 * thread APIs like a Windows pool thread would. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_NOT_FOUND 1168
#define WAIT_TIMEOUT 258
#define STATUS_PENDING 0x103u
#define INFINITE 0xFFFFFFFFu

BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
HANDLE WINAPI __aw_kernel32_CreateThread(void *sa, SIZE_T stack, THREADPROC proc, void *arg, DWORD flags, DWORD *tid);

struct packet {
    struct packet *next;
    uint64_t key, bytes;
    void *ov;
};

struct iocp {
    pthread_mutex_t m;
    pthread_cond_t cv;
    struct packet *head, *tail;
};

static pthread_mutex_t assoc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct assoc {
    struct assoc *next;
    HANDLE file;
    HANDLE iocp;
    uint64_t key;
    int skip_success; /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS */
} *assocs;

static struct iocp *iocp_get(HANDLE h)
{
    aw_object *o = aw_handle_get(h, H_IOCP);
    return o ? *aw_obj_ext(o) : NULL;
}

/* Handles that can be associated with a port: kernel objects and sockets (whose SOCKET value is a
 * Linux descriptor, not an aw_object). */
static int io_handle_valid(HANDLE h)
{
    if (aw_handle_object(h))
        return 1;
    int fd = (int)(intptr_t)h;
    return fd >= 0 && fd < 1 << 20 && fcntl(fd, F_GETFD) >= 0;
}

static void post_packet(struct iocp *q, uint64_t key, uint64_t bytes, void *ov)
{
    struct packet *p = calloc(1, sizeof *p);
    if (!p)
        return;
    p->key = key;
    p->bytes = bytes;
    p->ov = ov;
    pthread_mutex_lock(&q->m);
    if (q->tail)
        q->tail->next = p;
    else
        q->head = p;
    q->tail = p;
    pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->m);
}

/* Fills the Windows OVERLAPPED result fields and signals its event when it has one. */
static void set_overlapped(void *ov, uint32_t status, uint64_t bytes)
{
    if (!ov)
        return;
    __atomic_store_n(&AW_OV_STATUS(ov), (ULONG_PTR)status, __ATOMIC_RELEASE);
    __atomic_store_n(&AW_OV_BYTES(ov), (ULONG_PTR)bytes, __ATOMIC_RELEASE);
    HANDLE ev = AW_OV_EVENT(ov);
    if (ev)
        __aw_kernel32_SetEvent((HANDLE)((uintptr_t)ev & ~(uintptr_t)1));
}

void aw_iocp_complete(HANDLE file, void *ov, uint32_t status, uint64_t bytes)
{
    set_overlapped(ov, status, bytes);
    HANDLE port = NULL;
    uint64_t key = 0;
    struct iocp *q = NULL;
    pthread_mutex_lock(&assoc_lock);
    for (struct assoc *a = assocs; a; a = a->next)
        if (a->file == file) {
            port = a->iocp;
            key = a->key;
            break;
        }
    if (port)
        q = iocp_get(port);
    pthread_mutex_unlock(&assoc_lock);
    if (q)
        post_packet(q, key, bytes, ov);
}

void aw_iocp_associate(HANDLE file, HANDLE iocp, uint64_t key)
{
    pthread_mutex_lock(&assoc_lock);
    struct assoc *a;
    for (a = assocs; a; a = a->next)
        if (a->file == file) {
            a->iocp = iocp;
            a->key = key;
            break;
        }
    if (!a) {
        a = calloc(1, sizeof *a);
        if (a) {
            a->file = file;
            a->iocp = iocp;
            a->key = key;
            a->next = assocs;
            assocs = a;
        }
    }
    pthread_mutex_unlock(&assoc_lock);
}

void aw_iocp_dissociate(HANDLE file)
{
    pthread_mutex_lock(&assoc_lock);
    for (struct assoc **p = &assocs; *p; p = &(*p)->next)
        if ((*p)->file == file) {
            struct assoc *a = *p;
            *p = a->next;
            free(a);
            break;
        }
    pthread_mutex_unlock(&assoc_lock);
}

void aw_iocp_close(aw_object *o)
{
    struct iocp *q = *aw_obj_ext(o);
    if (!q)
        return;
    struct packet *p = q->head;
    while (p) {
        struct packet *n = p->next;
        free(p);
        p = n;
    }
    pthread_mutex_destroy(&q->m);
    pthread_cond_destroy(&q->cv);
    free(q);
    *aw_obj_ext(o) = NULL;
}

API(kernel32, HANDLE, CreateIoCompletionPort, (HANDLE file, HANDLE existing, ULONG_PTR key, DWORD threads))
{
    (void)threads;
    if (file == INVALID_HANDLE_VALUE && existing)
        return (aw_set_last_error(ERR_INVALID_PARAMETER), NULL);
    if (file != INVALID_HANDLE_VALUE && !io_handle_valid(file))
        return (aw_set_last_error(ERR_INVALID_HANDLE), NULL);
    if (!existing) { /* a new port; with a file, the file is associated with it too */
        struct iocp *q = calloc(1, sizeof *q);
        if (!q)
            return (aw_set_last_error(ERR_NOT_ENOUGH_MEMORY), NULL);
        pthread_mutex_init(&q->m, NULL);
        pthread_condattr_t ca;
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC); /* the waits below use a MONOTONIC deadline */
        pthread_cond_init(&q->cv, &ca);
        pthread_condattr_destroy(&ca);
        aw_object *o = aw_object_new(H_IOCP);
        *aw_obj_ext(o) = q;
        HANDLE h = aw_handle_alloc(H_IOCP, o);
        if (!h) {
            free(q);
            free(o);
            return (aw_set_last_error(ERR_NOT_ENOUGH_MEMORY), NULL);
        }
        if (file != INVALID_HANDLE_VALUE)
            aw_iocp_associate(file, h, (uint64_t)key);
        return h;
    }
    if (!iocp_get(existing))
        return (aw_set_last_error(ERR_INVALID_HANDLE), NULL);
    aw_iocp_associate(file, existing, (uint64_t)key);
    return existing;
}

API(kernel32, BOOL, GetQueuedCompletionStatus,
    (HANDLE port, DWORD *bytes, ULONG_PTR *key, void **ov, DWORD timeout))
{
    struct iocp *q = iocp_get(port);
    if (!q)
        return (aw_set_last_error(ERR_INVALID_HANDLE), FALSE);
    if (bytes)
        *bytes = 0;
    if (key)
        *key = 0;
    if (ov)
        *ov = NULL;
    struct timespec deadline;
    if (timeout != INFINITE) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout / 1000;
        deadline.tv_nsec += (long)(timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&q->m);
    int rc = 0;
    while (!q->head && rc == 0) {
        if (timeout == INFINITE)
            rc = pthread_cond_wait(&q->cv, &q->m);
        else
            rc = pthread_cond_timedwait(&q->cv, &q->m, &deadline);
    }
    struct packet *p = q->head;
    if (!p) {
        pthread_mutex_unlock(&q->m);
        aw_set_last_error(rc == ETIMEDOUT ? WAIT_TIMEOUT : ERR_NOT_FOUND);
        return FALSE;
    }
    q->head = p->next;
    if (!q->head)
        q->tail = NULL;
    pthread_mutex_unlock(&q->m);
    if (bytes)
        *bytes = (DWORD)p->bytes;
    if (key)
        *key = (ULONG_PTR)p->key;
    if (ov)
        *ov = p->ov;
    free(p);
    aw_set_last_error(0);
    return TRUE;
}

/* OVERLAPPED_ENTRY: the completion key, the OVERLAPPED, the I/O status (the OVERLAPPED's Internal)
 * and the transferred byte count. */
typedef struct {
    ULONG_PTR key;
    void *ov;
    ULONG_PTR internal;
    DWORD bytes;
    AW_PAD64(pad)
} OVERLAPPED_ENTRY_L;
_Static_assert(sizeof(OVERLAPPED_ENTRY_L) == (AW_X86 ? 16 : 32), "OVERLAPPED_ENTRY layout");

/* The batch form of GetQueuedCompletionStatus: it removes up to count packets and returns as soon
 * as one is available. There is no APC queue for I/O completion, so alertable waits like a plain
 * wait (the runtime has no queued APCs to run for this call). */
API(kernel32, BOOL, GetQueuedCompletionStatusEx,
    (HANDLE port, OVERLAPPED_ENTRY_L *entries, ULONG count, ULONG *removed, DWORD timeout, BOOL alertable))
{
    (void)alertable;
    if (removed)
        *removed = 0;
    struct iocp *q = iocp_get(port);
    if (!q)
        return (aw_set_last_error(ERR_INVALID_HANDLE), FALSE);
    if (!entries || !count || !removed)
        return (aw_set_last_error(ERR_INVALID_PARAMETER), FALSE);
    struct timespec deadline;
    if (timeout != INFINITE) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout / 1000;
        deadline.tv_nsec += (long)(timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&q->m);
    int rc = 0;
    while (!q->head && rc == 0) {
        if (timeout == INFINITE)
            rc = pthread_cond_wait(&q->cv, &q->m);
        else
            rc = pthread_cond_timedwait(&q->cv, &q->m, &deadline);
    }
    if (!q->head) {
        pthread_mutex_unlock(&q->m);
        aw_set_last_error(rc == ETIMEDOUT ? WAIT_TIMEOUT : ERR_NOT_FOUND);
        return FALSE;
    }
    ULONG n = 0;
    while (n < count && q->head) {
        struct packet *p = q->head;
        q->head = p->next;
        if (!q->head)
            q->tail = NULL;
        OVERLAPPED_ENTRY_L *e = &entries[n++];
        e->key = (ULONG_PTR)p->key;
        e->ov = p->ov;
        e->internal = p->ov ? AW_OV_STATUS(p->ov) : 0;
        e->bytes = (DWORD)p->bytes;
        free(p);
    }
    pthread_mutex_unlock(&q->m);
    *removed = n;
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, PostQueuedCompletionStatus, (HANDLE port, DWORD bytes, ULONG_PTR key, void *ov))
{
    struct iocp *q = iocp_get(port);
    if (!q)
        return (aw_set_last_error(ERR_INVALID_HANDLE), FALSE);
    post_packet(q, (uint64_t)key, bytes, ov);
    aw_set_last_error(0);
    return TRUE;
}

/* A work item runs on its own thread: the callback is a normal Win32 thread procedure, so it can
 * use TLS, thread handles and waits. The flags are validated and otherwise ignored. */
API(kernel32, BOOL, QueueUserWorkItem, (THREADPROC proc, void *arg, DWORD flags))
{
    if (!proc || (flags & ~0x1FFu))
        return (aw_set_last_error(ERR_INVALID_PARAMETER), FALSE);
    HANDLE h = __aw_kernel32_CreateThread(NULL, 0, proc, arg, 0, NULL);
    if (!h)
        return FALSE;
    __aw_kernel32_CloseHandle(h);
    return TRUE;
}

/* Nothing in this runtime can be pending in a synchronous call, so there is no I/O to cancel. */
API(kernel32, BOOL, CancelSynchronousIo, (HANDLE thread))
{
    if ((intptr_t)thread == -2) {
        extern HANDLE aw_current_thread_handle(void);
        thread = aw_current_thread_handle();
    }
    if (!aw_handle_get(thread, H_THREAD))
        return (aw_set_last_error(ERR_INVALID_HANDLE), FALSE);
    return (aw_set_last_error(ERR_NOT_FOUND), FALSE);
}

/* Accepted: the runtime always completes synchronous I/O in the call and never sets events on the
 * handle itself, so the modes have nothing to change. */
API(kernel32, BOOL, SetFileCompletionNotificationModes, (HANDLE file, BYTE flags))
{
    if (!io_handle_valid(file) || (flags & ~7u))
        return (aw_set_last_error(ERR_INVALID_PARAMETER), FALSE);
    pthread_mutex_lock(&assoc_lock);
    struct assoc *a;
    for (a = assocs; a; a = a->next)
        if (a->file == file)
            break;
    if (!a) { /* the mode may be set before the handle is associated with its port */
        a = calloc(1, sizeof *a);
        if (a) {
            a->file = file;
            a->next = assocs;
            assocs = a;
        }
    }
    if (a)
        a->skip_success = (flags & 1) != 0;
    pthread_mutex_unlock(&assoc_lock);
    return TRUE;
}

int aw_iocp_skip_success(HANDLE file)
{
    int skip = 0;
    pthread_mutex_lock(&assoc_lock);
    for (struct assoc *a = assocs; a; a = a->next)
        if (a->file == file) {
            skip = a->skip_success;
            break;
        }
    pthread_mutex_unlock(&assoc_lock);
    return skip;
}
