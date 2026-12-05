/* kernel32: anonymous pipes and named pipes.
 *
 * Anonymous pipes are pipe2() descriptors wrapped in H_FILE handles, so ReadFile, WriteFile and
 * CloseHandle work on them unchanged. A named pipe "\\.\pipe\NAME" is a UNIX-domain stream socket
 * at $TMPDIR-independent path /tmp/anywin-pipes-UID/name (case folded, separators mapped to '_').
 * One listening socket exists per name in the process; each CreateNamedPipe instance is an H_FILE
 * that ConnectNamedPipe fills with the next accepted client. Clients open the name with CreateFile,
 * which connects to the same socket. Other processes see the same names through the directory.
 *
 * ConnectNamedPipe on an instance created with FILE_FLAG_OVERLAPPED and given an OVERLAPPED does not
 * block: a client already waiting is taken at once (ERROR_PIPE_CONNECTED, as Windows reports a client
 * that connected before the call); otherwise the call fails with ERROR_IO_PENDING and a helper thread
 * completes the request when a client connects: OVERLAPPED.Internal goes from STATUS_PENDING to 0,
 * hEvent is signaled and a completion port associated with the handle gets a packet.
 * DisconnectNamedPipe, CancelIo(Ex) and CloseHandle end a pending request with STATUS_CANCELLED. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define ERR_FILE_NOT_FOUND 2
#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_FUNCTION 1
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_INVALID_NAME 123
#define ERR_SEM_TIMEOUT 121
#define ERR_PIPE_CONNECTED 535
#define ERR_IO_PENDING 997
#define ERR_NOT_ENOUGH_MEMORY 8
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define STATUS_PENDING 0x103u
#define STATUS_CANCELLED 0xC0000120u
#define PIPE_UNLIMITED_INSTANCES 255
#define NMPWAIT_USE_DEFAULT_WAIT 0
#define NMPWAIT_FOREVER 0xFFFFFFFFu
#define PREFIX "\\\\.\\pipe\\"
#define PREFIX_LEN 9

BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static DWORD fail_errno(void)
{
    return fail(aw_errno_to_win(errno));
}

int aw_pipe_name(const char *win)
{
    return win && !strncasecmp(win, PREFIX, PREFIX_LEN) && win[PREFIX_LEN];
}

/* UNIX socket path for a pipe name; NULL when the name cannot be a socket path */
static char *pipe_path(const char *win)
{
    char dir[128];
    snprintf(dir, sizeof dir, "/tmp/anywin-pipes-%u", (unsigned)getuid());
    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return NULL;
    char path[512];
    size_t n = 0;
    n = (size_t)snprintf(path, sizeof path, "%s/", dir);
    for (const char *p = win + PREFIX_LEN; *p && n + 1 < sizeof path; p++) {
        char c = *p;
        if (c == '\\' || c == '/')
            c = '_';
        path[n++] = (char)tolower((unsigned char)c);
        path[n] = 0;
    }
    if (strlen(path) >= 108) /* sun_path size */
        return NULL;
    return strdup(path);
}

static HANDLE new_file_handle(int fd, int inherit)
{
    aw_object *o = aw_object_new(H_FILE);
    aw_obj_set_fd(o, fd);
    *aw_obj_inherit(o) = inherit;
    HANDLE h = aw_handle_alloc(H_FILE, o);
    if (!h) {
        close(fd);
        free(o);
        fail(ERR_INVALID_HANDLE);
    }
    return h;
}

/* ---- anonymous pipes ----------------------------------------------------------- */
/* SECURITY_ATTRIBUTES: nLength, lpSecurityDescriptor, bInheritHandle (+16 on x64, +8 on x86) */
API(kernel32, BOOL, CreatePipe, (HANDLE * rd, HANDLE * wr, void *sa, DWORD size))
{
    (void)size;
    if (!rd || !wr)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int inherit = sa ? *(const int *)((const char *)sa + 2 * sizeof(void *)) != 0 : 0;
    int fds[2];
    if (pipe2(fds, inherit ? 0 : O_CLOEXEC) != 0)
        return fail_errno(), FALSE;
    /* new_file_handle closes its fd when it fails, so only the untouched end is closed here */
    HANDLE r = new_file_handle(fds[0], inherit);
    if (!r) {
        close(fds[1]);
        return FALSE;
    }
    HANDLE w = new_file_handle(fds[1], inherit);
    if (!w) {
        __aw_kernel32_CloseHandle(r);
        return FALSE;
    }
    *rd = r;
    *wr = w;
    return TRUE;
}

/* ---- named pipes ------------------------------------------------------------------- */
struct listener {
    char *path;
    int fd;
    struct listener *next;
};

static struct listener *listeners;
static pthread_mutex_t pipe_lock = PTHREAD_MUTEX_INITIALIZER;

/* the shared listening socket for a path, created on first use; NULL on failure */
static struct listener *listener_locked(const char *path)
{
    for (struct listener *l = listeners; l; l = l->next)
        if (!strcmp(l->path, path))
            return l;
    /* non-blocking: several instances (and their pending overlapped connects) wait on it with
     * poll and race for each client; the loser sees EAGAIN and waits again */
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return NULL;
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    unlink(path); /* a socket left behind by an earlier run */
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 16) != 0) {
        close(fd);
        return NULL;
    }
    struct listener *l = calloc(1, sizeof *l);
    if (!l) {
        close(fd);
        return NULL;
    }
    l->path = strdup(path);
    l->fd = fd;
    l->next = listeners;
    listeners = l;
    return l;
}

/* A server instance: its H_FILE has fd -1 until ConnectNamedPipe; the object's ext points here. */
struct instance {
    struct instance *next;
    aw_object *obj;
    struct listener *l;
    int overlapped; /* created with FILE_FLAG_OVERLAPPED */
    /* the outstanding overlapped ConnectNamedPipe, if any */
    int active;
    HANDLE h;
    void *ov;
    int efd; /* eventfd: written to cancel it */
};

static struct instance *instances; /* under pipe_lock */
static pthread_cond_t pipe_idle = PTHREAD_COND_INITIALIZER;

/* An instance is an H_FILE with fd -1 until ConnectNamedPipe; its ext keeps the instance. */
API(kernel32, HANDLE, CreateNamedPipeA, (const char *name, DWORD open_mode, DWORD pipe_mode, DWORD max_inst,
                                         DWORD out_size, DWORD in_size, DWORD timeout, void *sa))
{
    (void)pipe_mode;
    (void)out_size;
    (void)in_size;
    (void)timeout;
    (void)sa;
    (void)max_inst;
    if (!aw_pipe_name(name)) {
        fail(ERR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    char *path = pipe_path(name);
    if (!path) {
        fail(ERR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    pthread_mutex_lock(&pipe_lock);
    struct listener *l = listener_locked(path);
    pthread_mutex_unlock(&pipe_lock);
    if (!l) {
        int e = errno;
        free(path);
        fail(aw_errno_to_win(e));
        return INVALID_HANDLE_VALUE;
    }
    free(path);
    struct instance *in = calloc(1, sizeof *in);
    if (!in) {
        fail(ERR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    in->l = l;
    in->overlapped = (open_mode & FILE_FLAG_OVERLAPPED) != 0;
    in->efd = -1;
    aw_object *o = aw_object_new(H_FILE);
    in->obj = o;
    *aw_obj_ext(o) = in;
    HANDLE h = aw_handle_alloc(H_FILE, o);
    if (!h) {
        free(o);
        free(in);
        fail(ERR_INVALID_HANDLE);
        return INVALID_HANDLE_VALUE;
    }
    pthread_mutex_lock(&pipe_lock);
    in->next = instances;
    instances = in;
    pthread_mutex_unlock(&pipe_lock);
    return h;
}

/* the instance of a server handle object, or NULL; call with pipe_lock held */
static struct instance *instance_locked(aw_object *o)
{
    if (!o || aw_obj_type(o) != H_FILE)
        return NULL;
    for (struct instance *in = instances; in; in = in->next)
        if (in->obj == o)
            return in;
    return NULL;
}

/* one client from the listening socket: its descriptor, or -1 with errno (EAGAIN: none waiting) */
static int take_client(struct listener *l)
{
    int cfd;
    do
        cfd = accept4(l->fd, NULL, NULL, SOCK_CLOEXEC);
    while (cfd < 0 && errno == EINTR);
    if (cfd >= 0) { /* the instance's descriptor blocks, whatever the listener does */
        int fl = fcntl(cfd, F_GETFL);
        if (fl >= 0 && (fl & O_NONBLOCK))
            fcntl(cfd, F_SETFL, fl & ~O_NONBLOCK);
    }
    return cfd;
}

/* Waits for a client: its descriptor, -2 when efd (>= 0) was written to (cancelled), or -1. */
static int wait_client(struct listener *l, int efd)
{
    for (;;) {
        int cfd = take_client(l);
        if (cfd >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            return cfd;
        struct pollfd p[2] = {{.fd = l->fd, .events = POLLIN}, {.fd = efd, .events = POLLIN}};
        int r = poll(p, efd >= 0 ? 2 : 1, -1);
        if (r < 0 && errno != EINTR)
            return -1;
        if (efd >= 0 && (p[1].revents & POLLIN))
            return -2;
    }
}

static void *connect_thread(void *arg)
{
    struct instance *in = arg;
    int cfd = wait_client(in->l, in->efd);
    /* complete under the lock, then clear `active`: CloseHandle waits for it to drop, after which
     * the program may free the OVERLAPPED and close its event */
    pthread_mutex_lock(&pipe_lock);
    if (cfd >= 0)
        aw_obj_set_fd(in->obj, cfd);
    uint32_t status = cfd >= 0 ? 0 : cfd == -2 ? STATUS_CANCELLED : 0xC0000185u; /* STATUS_IO_DEVICE_ERROR */
    aw_iocp_complete(in->h, in->ov, status, 0);
    close(in->efd);
    in->efd = -1;
    in->active = 0;
    in->ov = NULL;
    pthread_cond_broadcast(&pipe_idle);
    pthread_mutex_unlock(&pipe_lock);
    return NULL;
}

/* cancels the pending connect of `in` (when ov is NULL or is its OVERLAPPED); with pipe_lock held */
static int cancel_locked(struct instance *in, void *ov)
{
    if (!in->active || (ov && ov != in->ov))
        return 0;
    uint64_t one = 1;
    ssize_t r = write(in->efd, &one, sizeof one);
    (void)r;
    return 1;
}

static void cancel_wait_locked(struct instance *in)
{
    cancel_locked(in, NULL);
    while (in->active)
        pthread_cond_wait(&pipe_idle, &pipe_lock);
}

/* CancelIo / CancelIoEx (k32.h): 1 when a pending ConnectNamedPipe of `o` was cancelled */
int aw_pipe_cancel(aw_object *o, void *ov)
{
    pthread_mutex_lock(&pipe_lock);
    struct instance *in = instance_locked(o);
    int r = in ? cancel_locked(in, ov) : 0;
    pthread_mutex_unlock(&pipe_lock);
    return r;
}

/* CloseHandle of an H_FILE (k32.h): ends a pending connect and forgets the server instance */
void aw_pipe_release(aw_object *o)
{
    pthread_mutex_lock(&pipe_lock);
    struct instance **pp = &instances;
    while (*pp && (*pp)->obj != o)
        pp = &(*pp)->next;
    struct instance *in = *pp;
    if (in) {
        cancel_wait_locked(in);
        *pp = in->next;
        *aw_obj_ext(o) = NULL;
    }
    pthread_mutex_unlock(&pipe_lock);
    free(in);
}

API(kernel32, BOOL, ConnectNamedPipe, (HANDLE h, void *ov))
{
    aw_object *o = aw_handle_object(h);
    pthread_mutex_lock(&pipe_lock);
    struct instance *in = instance_locked(o);
    if (!in) {
        pthread_mutex_unlock(&pipe_lock);
        return fail(o ? ERR_INVALID_FUNCTION : ERR_INVALID_HANDLE), FALSE;
    }
    if (aw_obj_fd(o) >= 0) {
        pthread_mutex_unlock(&pipe_lock);
        return fail(ERR_PIPE_CONNECTED), FALSE;
    }
    if (in->active) { /* one outstanding connect per instance */
        pthread_mutex_unlock(&pipe_lock);
        return fail(ERR_INVALID_PARAMETER), FALSE;
    }
    if (!in->overlapped || !ov) {
        /* synchronous: block until a client connects (a non-overlapped handle ignores ov) */
        struct listener *l = in->l;
        pthread_mutex_unlock(&pipe_lock);
        int cfd = wait_client(l, -1);
        if (cfd < 0)
            return fail_errno(), FALSE;
        aw_obj_set_fd(o, cfd);
        if (ov)
            AW_OV_STATUS(ov) = 0, AW_OV_BYTES(ov) = 0;
        return TRUE;
    }
    /* overlapped: a client already waiting connected before the call */
    int cfd = take_client(in->l);
    if (cfd >= 0) {
        aw_obj_set_fd(o, cfd);
        AW_OV_STATUS(ov) = 0;
        AW_OV_BYTES(ov) = 0;
        pthread_mutex_unlock(&pipe_lock);
        return fail(ERR_PIPE_CONNECTED), FALSE;
    }
    in->efd = eventfd(0, EFD_CLOEXEC);
    if (in->efd < 0) {
        pthread_mutex_unlock(&pipe_lock);
        return fail_errno(), FALSE;
    }
    HANDLE ev = (HANDLE)((uintptr_t)AW_OV_EVENT(ov) & ~(uintptr_t)1);
    aw_object *evo = ev ? aw_handle_get(ev, H_EVENT) : NULL;
    if (evo)
        aw_obj_reset(evo);
    AW_OV_BYTES(ov) = 0;
    AW_OV_STATUS(ov) = STATUS_PENDING;
    in->active = 1;
    in->h = h;
    in->ov = ov;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int pe = pthread_create(&t, &at, connect_thread, in);
    pthread_attr_destroy(&at);
    if (pe) {
        in->active = 0;
        in->ov = NULL;
        close(in->efd);
        in->efd = -1;
        AW_OV_STATUS(ov) = 0;
        pthread_mutex_unlock(&pipe_lock);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    pthread_mutex_unlock(&pipe_lock);
    return fail(ERR_IO_PENDING), FALSE;
}

API(kernel32, BOOL, DisconnectNamedPipe, (HANDLE h))
{
    aw_object *o = aw_handle_object(h);
    pthread_mutex_lock(&pipe_lock);
    struct instance *in = instance_locked(o);
    if (in)
        cancel_wait_locked(in);
    pthread_mutex_unlock(&pipe_lock);
    if (!in)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (aw_obj_fd(o) >= 0) {
        close(aw_obj_fd(o));
        aw_obj_set_fd(o, -1);
    }
    return TRUE;
}

API(kernel32, BOOL, WaitNamedPipeA, (const char *name, DWORD timeout))
{
    if (!aw_pipe_name(name))
        return fail(ERR_INVALID_NAME), FALSE;
    char *path = pipe_path(name);
    if (!path)
        return fail(ERR_INVALID_NAME), FALSE;
    DWORD ms = timeout == NMPWAIT_USE_DEFAULT_WAIT ? 50 : timeout;
    DWORD waited = 0;
    for (;;) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
            free(path);
            return TRUE;
        }
        if (timeout != NMPWAIT_FOREVER && waited >= ms) {
            free(path);
            return fail(ERR_SEM_TIMEOUT), FALSE;
        }
        struct timespec ts = {0, 10 * 1000000L};
        nanosleep(&ts, NULL);
        waited += 10;
    }
}

/* client side of CreateFile on a pipe name; called by file.c's CreateFileA/W */
HANDLE aw_pipe_open(const char *win, DWORD access, DWORD disp)
{
    (void)access;
    (void)disp;
    char *path = pipe_path(win);
    if (!path)
        return fail(ERR_INVALID_NAME), INVALID_HANDLE_VALUE;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    free(path);
    if (fd < 0)
        return fail_errno(), INVALID_HANDLE_VALUE;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        /* no server listening, or only a stale socket file */
        close(fd);
        return fail(ERR_FILE_NOT_FOUND), INVALID_HANDLE_VALUE;
    }
    HANDLE h = new_file_handle(fd, 0);
    return h ? h : INVALID_HANDLE_VALUE;
}
