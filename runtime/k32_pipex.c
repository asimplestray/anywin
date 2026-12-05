/* kernel32: named and anonymous pipe operations on top of k32_pipe.c: CreateNamedPipeW,
 * WaitNamedPipeW, PeekNamedPipe, SetNamedPipeHandleState, GetNamedPipeHandleStateW, CancelIoEx.
 * Pipes are H_FILE objects over pipe/socket descriptors. */
#include "aw.h"
#include "k32.h"
#include "net_resolv.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define ERR_INVALID_FUNCTION 1
#define ERR_INVALID_HANDLE 6
#define ERR_BROKEN_PIPE 109
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_FOUND 1168
#define PIPE_NOWAIT 1u

HANDLE WINAPI __aw_kernel32_CreateNamedPipeA(const char *name, DWORD open_mode, DWORD pipe_mode, DWORD max_inst,
                                             DWORD out_size, DWORD in_size, DWORD timeout, void *sa);
BOOL WINAPI __aw_kernel32_WaitNamedPipeA(const char *name, DWORD timeout);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

API(kernel32, HANDLE, CreateNamedPipeW, (const WCHAR *name, DWORD open_mode, DWORD pipe_mode, DWORD max_inst,
                                         DWORD out_size, DWORD in_size, DWORD timeout, void *sa))
{
    char *a = name ? aw_w2u(name, -1) : NULL;
    HANDLE h = __aw_kernel32_CreateNamedPipeA(a, open_mode, pipe_mode, max_inst, out_size, in_size, timeout, sa);
    free(a);
    return h;
}

API(kernel32, BOOL, WaitNamedPipeW, (const WCHAR *name, DWORD timeout))
{
    char *a = name ? aw_w2u(name, -1) : NULL;
    BOOL r = __aw_kernel32_WaitNamedPipeA(a, timeout);
    free(a);
    return r;
}

/* Copy up to n bytes of a pipe without consuming them: tee(2) into a scratch pipe. */
static ssize_t peek_fifo(int fd, void *buf, size_t n)
{
    int tmp[2];
    if (pipe2(tmp, O_CLOEXEC | O_NONBLOCK) != 0)
        return -1;
    ssize_t got = tee(fd, tmp[1], n, SPLICE_F_NONBLOCK);
    if (got > 0)
        got = read(tmp[0], buf, (size_t)got);
    int e = errno;
    close(tmp[0]);
    close(tmp[1]);
    errno = e;
    return got;
}

API(kernel32, BOOL, PeekNamedPipe, (HANDLE h, void *buf, DWORD size, DWORD *nread, DWORD *avail, DWORD *left))
{
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    struct stat st;
    if (fstat(fd, &st) != 0 || !(S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)))
        return fail(ERR_INVALID_FUNCTION), FALSE;
    int queued = 0;
    if (ioctl(fd, FIONREAD, &queued) != 0)
        queued = 0;
    DWORD got = 0;
    if (queued > 0 && buf && size) {
        ssize_t r = S_ISSOCK(st.st_mode) ? recv(fd, buf, size, MSG_PEEK | MSG_DONTWAIT) : peek_fifo(fd, buf, size);
        if (r > 0)
            got = (DWORD)r;
    }
    if (queued == 0) { /* nothing queued: a closed writer means the pipe is broken */
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR)) && !(p.revents & POLLIN))
            return fail(ERR_BROKEN_PIPE), FALSE;
        if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN) && S_ISSOCK(st.st_mode)) {
            char c;
            if (recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0) /* orderly shutdown by the peer */
                return fail(ERR_BROKEN_PIPE), FALSE;
        }
    }
    if (nread)
        *nread = got;
    if (avail)
        *avail = (DWORD)queued;
    if (left)
        *left = 0; /* byte-mode pipes have no message boundaries */
    return TRUE;
}

API(kernel32, BOOL, SetNamedPipeHandleState, (HANDLE h, const DWORD *mode, const DWORD *collect, const DWORD *timeout))
{
    (void)collect;
    (void)timeout;
    int fd = aw_handle_fd(h);
    if (fd < 0) { /* a server instance that has no client yet has no descriptor to configure */
        aw_object *o = aw_handle_get(h, H_FILE);
        return o ? TRUE : (fail(ERR_INVALID_HANDLE), FALSE);
    }
    if (mode) {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0)
            fcntl(fd, F_SETFL, (*mode & PIPE_NOWAIT) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
    }
    return TRUE;
}

API(kernel32, BOOL, GetNamedPipeHandleStateW,
    (HANDLE h, DWORD *state, DWORD *cur, DWORD *collect, DWORD *timeout, WCHAR *user, DWORD usermax))
{
    int fd = aw_handle_fd(h);
    if (fd < 0 && !aw_handle_get(h, H_FILE))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (state) {
        int fl = fd < 0 ? 0 : fcntl(fd, F_GETFL);
        *state = fl > 0 && (fl & O_NONBLOCK) ? PIPE_NOWAIT : 0;
    }
    if (cur)
        *cur = 1;
    if (collect)
        *collect = 0;
    if (timeout)
        *timeout = 0;
    if (user && usermax) {
        aw_passwd pw;
        WCHAR *w = aw_u2w(aw_getpwuid(getuid(), &pw) == 0 ? pw.name : "user", -1);
        size_t n = w ? aw_wcslen(w) : 0;
        if (!w || n + 1 > usermax) {
            free(w);
            return fail(122), FALSE; /* ERROR_INSUFFICIENT_BUFFER */
        }
        memcpy(user, w, (n + 1) * sizeof(WCHAR));
        free(w);
    }
    return TRUE;
}

HANDLE WINAPI __aw_kernel32_CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags,
                                        HANDLE tmpl);
BOOL WINAPI __aw_kernel32_ReadFile(HANDLE h, void *buf, DWORD n, DWORD *nread, void *ov);
BOOL WINAPI __aw_kernel32_WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *ov);
BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

/* CallNamedPipe: connect (waiting up to `timeout` ms for the pipe to exist), write the request,
 * read one reply, disconnect. Pipes are byte streams here, so the reply is whatever the server
 * has written when the first read returns, up to outsz bytes. */
API(kernel32, BOOL, CallNamedPipeA,
    (const char *name, void *in, DWORD insz, void *out, DWORD outsz, DWORD *nread, DWORD timeout))
{
    if (!name || !nread || (insz && !in) || (outsz && !out))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *nread = 0;
    const DWORD GENERIC_RW = 0xC0000000u, OPEN_EXISTING = 3;
    HANDLE h = __aw_kernel32_CreateFileA(name, GENERIC_RW, 0, NULL, OPEN_EXISTING, 0, NULL);
    /* only a busy pipe is waited for; a missing one fails at once with the CreateFile error */
    if (h == INVALID_HANDLE_VALUE && timeout && aw_get_last_error() == 231 /* ERROR_PIPE_BUSY */ &&
        __aw_kernel32_WaitNamedPipeA(name, timeout))
        h = __aw_kernel32_CreateFileA(name, GENERIC_RW, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE; /* last error from CreateFile */
    DWORD done = 0;
    BOOL ok = TRUE;
    if (insz)
        ok = __aw_kernel32_WriteFile(h, in, insz, &done, NULL);
    if (ok && outsz)
        ok = __aw_kernel32_ReadFile(h, out, outsz, nread, NULL);
    DWORD err = ok ? 0 : aw_get_last_error();
    __aw_kernel32_CloseHandle(h);
    if (!ok)
        aw_set_last_error(err);
    return ok;
}

/* I/O completes before ReadFile/WriteFile return; the only requests that can be pending are an
 * overlapped ReadDirectoryChangesW and an overlapped ConnectNamedPipe */
API(kernel32, BOOL, CancelIoEx, (HANDLE h, void *ov))
{
    aw_object *o = aw_handle_object(h);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (aw_dirwatch_cancel(o, ov) | aw_pipe_cancel(o, ov))
        return TRUE;
    return fail(ERR_NOT_FOUND), FALSE;
}

/* ---- A forms and the endpoint process ids ------------------------------------------------ */
API(kernel32, BOOL, GetNamedPipeHandleStateA,
    (HANDLE h, DWORD *state, DWORD *cur, DWORD *collect, DWORD *timeout, char *user, DWORD usermax))
{
    int fd = aw_handle_fd(h);
    if (fd < 0 && !aw_handle_get(h, H_FILE))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (state) {
        int fl = fd < 0 ? 0 : fcntl(fd, F_GETFL);
        *state = fl > 0 && (fl & O_NONBLOCK) ? PIPE_NOWAIT : 0;
    }
    if (cur)
        *cur = 1;
    if (collect)
        *collect = 0;
    if (timeout)
        *timeout = 0;
    if (user && usermax) {
        aw_passwd pw;
        const char *name = aw_getpwuid(getuid(), &pw) == 0 ? pw.name : "user";
        size_t n = strlen(name);
        if (n + 1 > usermax)
            return fail(122), FALSE; /* ERROR_INSUFFICIENT_BUFFER */
        memcpy(user, name, n + 1);
    }
    return TRUE;
}

/* pid of the other end of a socketpair/Unix socket, through SO_PEERCRED */
static int socket_peer_pid(int fd)
{
    int domain = 0;
    socklen_t l = sizeof domain;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &l) != 0 || domain != AF_UNIX)
        return -1;
    struct ucred {
        pid_t pid;
        uid_t uid;
        gid_t gid;
    } cr;
    l = sizeof cr;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) != 0)
        return -1;
    return (int)cr.pid;
}

/* pid of a process (or the other end in this process) that has the same FIFO open */
static int fifo_peer_pid(const struct stat *mine, int self_fd)
{
    DIR *proc = opendir("/proc");
    if (!proc)
        return 0;
    int found = 0;
    struct dirent *pe;
    while (!found && (pe = readdir(proc))) {
        if (pe->d_name[0] < '0' || pe->d_name[0] > '9')
            continue;
        unsigned long pid = strtoul(pe->d_name, NULL, 10);
        int self = (pid_t)pid == getpid();
        char fddir[64];
        snprintf(fddir, sizeof fddir, "/proc/%lu/fd", pid);
        DIR *fds = opendir(fddir);
        if (!fds)
            continue;
        struct dirent *fe;
        while ((fe = readdir(fds))) {
            if (fe->d_name[0] == '.')
                continue;
            if (self && atoi(fe->d_name) == self_fd)
                continue;
            char path[320];
            snprintf(path, sizeof path, "%s/%s", fddir, fe->d_name);
            struct stat st;
            if (stat(path, &st) == 0 && st.st_dev == mine->st_dev && st.st_ino == mine->st_ino) {
                found = (int)pid;
                break;
            }
        }
        closedir(fds);
    }
    closedir(proc);
    return found;
}

static BOOL pipe_peer(HANDLE h, DWORD *pid)
{
    int fd = aw_handle_fd(h);
    if (pid)
        *pid = 0;
    if (!pid)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    struct stat st;
    if (fstat(fd, &st) != 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    int p = -1;
    if (S_ISSOCK(st.st_mode))
        p = socket_peer_pid(fd);
    else if (S_ISFIFO(st.st_mode))
        p = fifo_peer_pid(&st, fd);
    else
        return fail(ERR_INVALID_FUNCTION), FALSE; /* not a pipe */
    if (p <= 0)
        return fail(ERR_NOT_FOUND), FALSE;
    *pid = (DWORD)p;
    return TRUE;
}

/* The runtime has no distinct server/client ends for a FIFO: both report the process at the other
 * end. For a socketpair the peer credentials give exactly that process. */
API(kernel32, BOOL, GetNamedPipeClientProcessId, (HANDLE h, DWORD *pid))
{
    return pipe_peer(h, pid);
}

API(kernel32, BOOL, GetNamedPipeServerProcessId, (HANDLE h, DWORD *pid))
{
    return pipe_peer(h, pid);
}
