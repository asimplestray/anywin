/* ws2_32: WSAPoll, WSARecv and WSASend.
 *
 * WSAPoll is poll(2) with the Winsock event bits translated. WSARecv/WSASend take the scatter/
 * gather description and run sendmsg/recvmsg; without an OVERLAPPED they are synchronous. With
 * one, an operation that can start at once completes in the call (and queues a completion packet
 * on the port the socket is associated with); one that would block gets STATUS_PENDING, a worker
 * waits for readiness and completes the OVERLAPPED later, through aw_iocp_complete, so libuv can
 * drive sockets from its completion port. Completion routines are not run (WSAEOPNOTSUPP), as for
 * the datagram entry points in stk_net.c. */
#include "aw.h"
#include "k32.h"
#include "ws2_int.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

typedef struct {
    ULONG len;
    char *buf;
} WSABUF_L; /* x64: ULONG, 4 bytes padding, pointer */

#define WSA_IO_PENDING 997
#define STATUS_PENDING 0x103u
#define STATUS_UNSUCCESSFUL 0xC0000001u
#define WS_MSG_OOB 1
#define WS_MSG_PEEK 2
#define WS_MSG_DONTROUTE 4
#define WS_MSG_PARTIAL 0x8000

#define WSA_POLLRDNORM 0x0100
#define WSA_POLLRDBAND 0x0200
#define WSA_POLLIN (WSA_POLLRDNORM | WSA_POLLRDBAND)
#define WSA_POLLPRI 0x0400
#define WSA_POLLWRNORM 0x0010
#define WSA_POLLOUT WSA_POLLWRNORM

static int sock_fd(SOCKET s)
{
    int fd = (int)s;
    if (fd < 0 || fcntl(fd, F_GETFD) < 0) {
        ws_set_error(WSAENOTSOCK);
        return -1;
    }
    return fd;
}

static struct iovec *make_iov(const WSABUF_L *b, DWORD n, struct iovec *small, int cap)
{
    struct iovec *iov = n <= (DWORD)cap ? small : malloc(n * sizeof *iov);
    if (!iov)
        return NULL;
    for (DWORD i = 0; i < n; i++) {
        iov[i].iov_base = b[i].buf;
        iov[i].iov_len = b[i].len;
    }
    return iov;
}

/* ---- pending overlapped request ------------------------------------------------------------- */
struct op {
    SOCKET s;
    int write;
    struct iovec *iov;
    DWORD count, flags;
    void *ov;
};

static void *op_worker(void *p)
{
    struct op *o = p;
    ssize_t r;
    int lf = 0;
    if (o->write)
        lf = (int)(o->flags & WS_MSG_DONTROUTE) | MSG_NOSIGNAL;
    else
        lf = (int)(o->flags & (WS_MSG_OOB | WS_MSG_PEEK));
    for (;;) {
        struct pollfd pf = {(int)o->s, (short)(o->write ? POLLOUT : POLLIN), 0};
        int pr = poll(&pf, 1, -1);
        if (pr < 0 && errno == EINTR)
            continue;
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = o->iov;
        mh.msg_iovlen = o->count;
        r = o->write ? sendmsg((int)o->s, &mh, lf) : recvmsg((int)o->s, &mh, lf);
        if (r < 0 && (errno == EINTR || errno == EAGAIN))
            continue; /* a readiness race or a signal: wait for the next readiness */
        break;
    }
    uint32_t status = r < 0 ? STATUS_UNSUCCESSFUL : 0;
    aw_iocp_complete((HANDLE)o->s, o->ov, status, r < 0 ? 0 : (uint64_t)r);
    free(o->iov);
    free(o);
    return NULL;
}

static int start_pending(SOCKET s, int write, struct iovec *iov, DWORD count, DWORD flags, void *ov)
{
    struct op *o = calloc(1, sizeof *o);
    if (!o) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    o->s = s;
    o->write = write;
    o->iov = iov;
    o->count = count;
    o->flags = flags;
    o->ov = ov;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 256 * 1024);
    int rc = pthread_create(&t, &a, op_worker, o);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        free(o);
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR; /* the caller still owns iov */
    }
    ws_set_error(WSA_IO_PENDING);
    return 0; /* the worker owns the request now */
}

/* ---- WSARecv / WSASend ----------------------------------------------------------------------- */
API(ws2_32, int, WSARecv, (SOCKET s, const WSABUF_L *bufs, DWORD count, DWORD *recvd, DWORD *flags, void *ov,
                           void *completion))
{
    if (!bufs || !count || !flags || (!recvd && !ov)) {
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    int fd = sock_fd(s);
    if (fd < 0)
        return SOCKET_ERROR;
    if (completion) {
        ws_set_error(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    struct iovec small[16], *iov = make_iov(bufs, count, small, ov ? 0 : 16);
    if (!iov) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    if (ov) /* the result fields read STATUS_PENDING until the call or the worker completes it */
        __atomic_store_n(&AW_OV_STATUS(ov), STATUS_PENDING, __ATOMIC_RELEASE);
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov;
    mh.msg_iovlen = count;
    ssize_t r = recvmsg(fd, &mh, (int)(*flags & (WS_MSG_OOB | WS_MSG_PEEK)) | (ov ? MSG_DONTWAIT : 0));
    int e = errno;
    ws_async_read_done(fd);
    if (r < 0 && e == EAGAIN && ov) {
        if (start_pending(s, 0, iov, count, *flags, ov) != 0) {
            free(iov);
            return SOCKET_ERROR;
        }
        return SOCKET_ERROR; /* WSA_IO_PENDING */
    }
    if (iov != small)
        free(iov);
    if (r < 0) {
        ws_set_error(ws_errno_wsa(e));
        return SOCKET_ERROR;
    }
    if (recvd)
        *recvd = (DWORD)r;
    *flags = 0;
    if (mh.msg_flags & MSG_TRUNC) {
        *flags = WS_MSG_PARTIAL;
        if (ov)
            aw_iocp_complete(NULL, ov, 0, (uint64_t)r);
        ws_set_error(WSAEMSGSIZE);
        return SOCKET_ERROR;
    }
    if (ov) {
        if (aw_iocp_skip_success((HANDLE)s))
            aw_iocp_complete(NULL, ov, 0, (uint64_t)r); /* inline success: no packet */
        else
            aw_iocp_complete((HANDLE)s, ov, 0, (uint64_t)r);
    }
    return 0;
}

API(ws2_32, int, WSASend, (SOCKET s, const WSABUF_L *bufs, DWORD count, DWORD *sent, DWORD flags, void *ov,
                           void *completion))
{
    if (!bufs || !count || (!sent && !ov)) {
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    int fd = sock_fd(s);
    if (fd < 0)
        return SOCKET_ERROR;
    if (completion) {
        ws_set_error(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (flags & ~(WS_MSG_OOB | WS_MSG_DONTROUTE)) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    struct iovec small[16], *iov = make_iov(bufs, count, small, ov ? 0 : 16);
    if (!iov) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    if (ov)
        __atomic_store_n(&AW_OV_STATUS(ov), STATUS_PENDING, __ATOMIC_RELEASE);
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov;
    mh.msg_iovlen = count;
    ssize_t r = sendmsg(fd, &mh, (int)(flags & (WS_MSG_OOB | WS_MSG_DONTROUTE)) | MSG_NOSIGNAL | (ov ? MSG_DONTWAIT : 0));
    int e = errno;
    if (r < 0 && e == EAGAIN && ov) {
        if (start_pending(s, 1, iov, count, flags, ov) != 0) {
            free(iov);
            return SOCKET_ERROR;
        }
        return SOCKET_ERROR; /* WSA_IO_PENDING */
    }
    if (iov != small)
        free(iov);
    if (r < 0) {
        if (e == EAGAIN)
            ws_async_write_blocked(fd);
        ws_set_error(ws_errno_wsa(e));
        return SOCKET_ERROR;
    }
    if (sent)
        *sent = (DWORD)r;
    if (ov) {
        if (aw_iocp_skip_success((HANDLE)s))
            aw_iocp_complete(NULL, ov, 0, (uint64_t)r);
        else
            aw_iocp_complete((HANDLE)s, ov, 0, (uint64_t)r);
    }
    return 0;
}

/* ---- WSAPoll --------------------------------------------------------------------------------- */
typedef struct {
    SOCKET fd;
    SHORT events, revents;
} WSAPOLLFD_L;

API(ws2_32, int, WSAPoll, (WSAPOLLFD_L *fds, ULONG count, int timeout))
{
    if (timeout < -1 || (count && !fds)) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    struct pollfd *pf = count ? calloc(count, sizeof *pf) : NULL;
    if (count && !pf) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    for (ULONG i = 0; i < count; i++) {
        SHORT ev = fds[i].events;
        short p = 0;
        if (ev & WSA_POLLRDNORM)
            p |= POLLIN;
        if (ev & WSA_POLLRDBAND)
            p |= POLLPRI;
        if (ev & WSA_POLLWRNORM)
            p |= POLLOUT;
        fds[i].revents = 0;
        if (fds[i].fd == INVALID_SOCKET) {
            fds[i].revents = 0x0004; /* POLLNVAL */
            pf[i].fd = -1;
        } else {
            pf[i].fd = (int)fds[i].fd;
            pf[i].events = p;
        }
    }
    int r = poll(pf, (nfds_t)count, timeout);
    int e = errno;
    if (r < 0 && e != EINTR) {
        free(pf);
        ws_set_error(ws_errno_wsa(e));
        return SOCKET_ERROR;
    }
    int ready = 0;
    for (ULONG i = 0; i < count; i++) {
        short re = pf ? pf[i].revents : 0;
        SHORT out = fds[i].revents;
        if (re & POLLIN)
            out |= WSA_POLLRDNORM;
        if (re & POLLPRI)
            out |= WSA_POLLRDBAND;
        if (re & POLLOUT)
            out |= WSA_POLLWRNORM;
        if (re & POLLERR)
            out |= 0x0001;
        if (re & POLLHUP)
            out |= 0x0002;
        if (re & POLLNVAL)
            out |= 0x0004;
        fds[i].revents = out;
        if (out)
            ready++;
    }
    free(pf);
    if (r < 0) { /* interrupted: report no descriptors, as poll(2) does */
        ws_set_error(WSAEINTR);
        return SOCKET_ERROR;
    }
    return ready;
}
