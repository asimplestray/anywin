/* kernel32: ReadDirectoryChangesW over inotify.
 *
 * The first call on a directory handle starts watching it (changes made before that are not
 * reported); the kernel then queues events against the handle until they are read, so changes made
 * between two calls are not lost. Without an OVERLAPPED the call blocks until at least one change
 * that matches the filter is available. With an OVERLAPPED it returns at once and a helper thread
 * completes the request later: OVERLAPPED.Internal goes from STATUS_PENDING to 0, InternalHigh holds
 * the byte count and hEvent is signaled (GetOverlappedResult waits for it). A completion routine
 * needs APC delivery, which the runtime does not have: that form fails with ERROR_NOT_SUPPORTED.
 *
 * Reported actions: FILE_ACTION_ADDED (create, move in), REMOVED (delete, move out), MODIFIED
 * (write, attribute change, access) and RENAMED_OLD_NAME / RENAMED_NEW_NAME for a move inside the
 * watched tree. A buffer too small for the pending changes returns zero bytes (the changes are
 * lost), as Windows does. Closing the handle cancels a pending request: it completes with
 * STATUS_CANCELLED. */
#include "aw.h"
#include "k32.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_NOT_SUPPORTED 50
#define ERR_INVALID_PARAMETER 87

#define STATUS_PENDING 0x103u
#define STATUS_CANCELLED 0xC0000120u

#define FILE_NOTIFY_CHANGE_FILE_NAME 0x001
#define FILE_NOTIFY_CHANGE_DIR_NAME 0x002
#define FILE_NOTIFY_CHANGE_ATTRIBUTES 0x004
#define FILE_NOTIFY_CHANGE_SIZE 0x008
#define FILE_NOTIFY_CHANGE_LAST_WRITE 0x010
#define FILE_NOTIFY_CHANGE_LAST_ACCESS 0x020
#define FILE_NOTIFY_CHANGE_CREATION 0x040
#define FILE_NOTIFY_CHANGE_SECURITY 0x100
#define FILE_NOTIFY_CHANGE_ALL 0x17F

enum { ACT_ADDED = 1, ACT_REMOVED = 2, ACT_MODIFIED = 3, ACT_RENAMED_OLD = 4, ACT_RENAMED_NEW = 5 };

struct wd_entry {
    int wd;
    char *rel; /* directory relative to the watched root, backslash separated; "" for the root */
};

struct watch {
    struct watch *next;
    aw_object *obj;
    char *root; /* unix path of the watched directory */
    int ifd;    /* inotify descriptor */
    int efd;    /* eventfd: written to cancel a pending request */
    int subtree;
    DWORD filter;
    struct wd_entry *wds;
    int nwd;
    int active;  /* an overlapped request is outstanding */
    void *ov;    /* its OVERLAPPED (NULL for a synchronous call), for CancelIoEx */
    int closing;
};

static pthread_mutex_t dw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dw_idle = PTHREAD_COND_INITIALIZER;
static struct watch *watches;

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static uint32_t mask_of(DWORD filter)
{
    uint32_t m = 0;
    if (filter & (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME))
        m |= IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
    if (filter & (FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY | FILE_NOTIFY_CHANGE_CREATION))
        m |= IN_ATTRIB;
    if (filter & (FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE))
        m |= IN_MODIFY;
    if (filter & FILE_NOTIFY_CHANGE_LAST_ACCESS)
        m |= IN_ACCESS;
    return m;
}

/* ---- watch descriptors ---- */
static int wd_add(struct watch *w, int wd, const char *rel)
{
    for (int i = 0; i < w->nwd; i++)
        if (w->wds[i].wd == wd) { /* the same directory again: keep the first name */
            return 0;
        }
    struct wd_entry *n = realloc(w->wds, (size_t)(w->nwd + 1) * sizeof *n);
    if (!n)
        return -1;
    w->wds = n;
    w->wds[w->nwd].wd = wd;
    w->wds[w->nwd].rel = strdup(rel);
    w->nwd++;
    return 0;
}

static const char *wd_rel(struct watch *w, int wd)
{
    for (int i = 0; i < w->nwd; i++)
        if (w->wds[i].wd == wd)
            return w->wds[i].rel;
    return NULL;
}

static void wd_drop(struct watch *w, int wd)
{
    for (int i = 0; i < w->nwd; i++)
        if (w->wds[i].wd == wd) {
            free(w->wds[i].rel);
            w->wds[i] = w->wds[--w->nwd];
            return;
        }
}

/* watches `abs` and, for a subtree, every directory below it */
static void add_tree(struct watch *w, const char *abs, const char *rel, int depth)
{
    int wd = inotify_add_watch(w->ifd, abs, mask_of(w->filter) | IN_ONLYDIR | IN_DONT_FOLLOW);
    if (wd < 0)
        return;
    wd_add(w, wd, rel);
    if (!w->subtree || depth > 64)
        return;
    DIR *d = opendir(abs);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char *sub = NULL, *srel = NULL;
        if (asprintf(&sub, "%s/%s", abs, de->d_name) < 0)
            continue;
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode) &&
            asprintf(&srel, "%s%s%s", rel, *rel ? "\\" : "", de->d_name) >= 0)
            add_tree(w, sub, srel, depth + 1);
        free(sub);
        free(srel);
    }
    closedir(d);
}

static void watch_free(struct watch *w)
{
    for (int i = 0; i < w->nwd; i++)
        free(w->wds[i].rel);
    free(w->wds);
    if (w->ifd >= 0)
        close(w->ifd);
    if (w->efd >= 0)
        close(w->efd);
    free(w->root);
    free(w);
}

/* called by the CloseHandle path for every closed file handle (declared in k32.h) */
void aw_dirwatch_release(aw_object *o)
{
    pthread_mutex_lock(&dw_lock);
    struct watch **pp = &watches;
    while (*pp && (*pp)->obj != o)
        pp = &(*pp)->next;
    struct watch *w = *pp;
    if (!w) {
        pthread_mutex_unlock(&dw_lock);
        return;
    }
    w->closing = 1;
    if (w->active) {
        uint64_t one = 1;
        ssize_t r = write(w->efd, &one, sizeof one);
        (void)r;
        while (w->active)
            pthread_cond_wait(&dw_idle, &dw_lock);
    }
    *pp = w->next;
    pthread_mutex_unlock(&dw_lock);
    watch_free(w);
}

/* CancelIo / CancelIoEx (declared in k32.h): aborts the outstanding overlapped request of handle
 * object `o` (any request when ov is NULL, else the one using that OVERLAPPED). The request then
 * completes with STATUS_CANCELLED. Returns 1 when there was one. */
int aw_dirwatch_cancel(aw_object *o, void *ov)
{
    int done = 0;
    pthread_mutex_lock(&dw_lock);
    for (struct watch *w = watches; w; w = w->next)
        if (w->obj == o && w->active && w->ov && (!ov || ov == w->ov)) {
            uint64_t one = 1;
            ssize_t r = write(w->efd, &one, sizeof one);
            (void)r;
            done = 1;
        }
    pthread_mutex_unlock(&dw_lock);
    return done;
}

/* ---- event conversion ---- */
static int wants(DWORD filter, uint32_t mask)
{
    if (mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))
        return (mask & IN_ISDIR) ? (filter & FILE_NOTIFY_CHANGE_DIR_NAME) != 0
                                 : (filter & FILE_NOTIFY_CHANGE_FILE_NAME) != 0;
    if (mask & IN_MODIFY)
        return (filter & (FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE)) != 0;
    if (mask & IN_ATTRIB)
        return (filter & (FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SECURITY |
                          FILE_NOTIFY_CHANGE_CREATION)) != 0;
    if (mask & IN_ACCESS)
        return (filter & FILE_NOTIFY_CHANGE_LAST_ACCESS) != 0;
    return 0;
}

/* appends one FILE_NOTIFY_INFORMATION (NextEntryOffset, Action, FileNameLength, FileName); the last
 * entry's NextEntryOffset is patched to 0 by the caller. Returns 0 when it does not fit. */
static int put_entry(uint8_t *out, DWORD cap, DWORD *used, DWORD *last, DWORD action, const char *rel,
                     const char *name)
{
    char *path = NULL;
    if (asprintf(&path, "%s%s%s", rel, *rel ? "\\" : "", name) < 0)
        return 0;
    WCHAR *w = aw_u2w(path, -1);
    free(path);
    if (!w)
        return 0;
    DWORD nbytes = (DWORD)(aw_wcslen(w) * sizeof(WCHAR));
    DWORD need = (12 + nbytes + 3) & ~3u;
    if (*used + need > cap) {
        free(w);
        return 0;
    }
    uint8_t *e = out + *used;
    memset(e, 0, need);
    *(DWORD *)(e + 4) = action;
    *(DWORD *)(e + 8) = nbytes;
    memcpy(e + 12, w, nbytes);
    free(w);
    if (*last != (DWORD)-1)
        *(DWORD *)(out + *last) = *used - *last;
    *last = *used;
    *used += need;
    return 1;
}

/* Reads queued inotify events and converts the ones matching the filter into `out` (capacity cap).
 * Waits for events; use_cancel lets a write to the watch's eventfd abort the wait. Returns 0 with *bytes set (0 on overflow),
 * 1 when cancelled, -1 with errno on a failure. */
static int collect(struct watch *w, int use_cancel, uint8_t *out, DWORD cap, DWORD *bytes)
{
    union {
        char b[16384];
        struct inotify_event align;
    } buf;
    for (;;) {
        struct pollfd pf[2] = {{w->ifd, POLLIN, 0}, {w->efd, POLLIN, 0}};
        int pr = poll(pf, use_cancel ? 2 : 1, -1);
        if (pr < 0 && errno == EINTR)
            continue;
        if (pr < 0)
            return -1;
        if (use_cancel && (pf[1].revents & POLLIN)) {
            uint64_t x;
            ssize_t rr = read(w->efd, &x, sizeof x); /* consumed: the next request is not cancelled */
            (void)rr;
            return 1;
        }
        ssize_t n = read(w->ifd, buf.b, sizeof buf.b);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            return -1;
        DWORD used = 0, last = (DWORD)-1;
        int overflow = 0;
        /* first pass: index the events so a MOVED_FROM can find its MOVED_TO */
        char *p = buf.b;
        enum { MAXEV = sizeof buf.b / sizeof(struct inotify_event) }; /* every event fits */
        struct inotify_event *evs[MAXEV];
        int ne = 0;
        while (p < buf.b + n && ne < MAXEV) {
            struct inotify_event *ev = (struct inotify_event *)p;
            evs[ne++] = ev;
            p += sizeof *ev + ev->len;
        }
        uint8_t consumed[MAXEV] = {0};
        pthread_mutex_lock(&dw_lock);
        for (int i = 0; i < ne && !overflow; i++) {
            struct inotify_event *ev = evs[i];
            if (ev->mask & IN_Q_OVERFLOW) {
                overflow = 1;
                break;
            }
            if (ev->mask & IN_IGNORED) {
                wd_drop(w, ev->wd);
                continue;
            }
            if (consumed[i])
                continue;
            const char *rel = wd_rel(w, ev->wd);
            if (!rel || !ev->len)
                continue;
            uint32_t m = ev->mask;
            if (w->subtree && (m & IN_ISDIR) && (m & (IN_CREATE | IN_MOVED_TO))) {
                char *abs = NULL, *nrel = NULL;
                /* the directory's unix path: root plus its relative path plus the name */
                char *rel_unix = strdup(rel);
                for (char *q = rel_unix; rel_unix && *q; q++)
                    if (*q == '\\')
                        *q = '/';
                if (rel_unix && asprintf(&abs, "%s%s%s/%s", w->root, *rel_unix ? "/" : "", rel_unix, ev->name) >= 0 &&
                    asprintf(&nrel, "%s%s%s", rel, *rel ? "\\" : "", ev->name) >= 0)
                    add_tree(w, abs, nrel, 1);
                free(abs);
                free(nrel);
                free(rel_unix);
            }
            if (!wants(w->filter, m))
                continue;
            if (m & IN_MOVED_FROM) {
                int to = -1;
                for (int j = i + 1; j < ne; j++)
                    if ((evs[j]->mask & IN_MOVED_TO) && evs[j]->cookie == ev->cookie && !consumed[j]) {
                        to = j;
                        break;
                    }
                if (to >= 0) {
                    const char *rel2 = wd_rel(w, evs[to]->wd);
                    if (!rel2 || !put_entry(out, cap, &used, &last, ACT_RENAMED_OLD, rel, ev->name) ||
                        !put_entry(out, cap, &used, &last, ACT_RENAMED_NEW, rel2, evs[to]->name)) {
                        overflow = 1;
                        break;
                    }
                    consumed[to] = 1;
                    continue;
                }
            }
            DWORD act = (m & (IN_CREATE | IN_MOVED_TO)) ? ACT_ADDED
                        : (m & (IN_DELETE | IN_MOVED_FROM)) ? ACT_REMOVED
                                                            : ACT_MODIFIED;
            if (!put_entry(out, cap, &used, &last, act, rel, ev->name))
                overflow = 1;
        }
        pthread_mutex_unlock(&dw_lock);
        if (overflow) {
            *bytes = 0;
            return 0;
        }
        if (used) {
            *(DWORD *)(out + last) = 0;
            *bytes = used;
            return 0;
        }
        /* nothing in this batch matched: wait for more */
    }
}

/* ---- the API ---- */
struct async_req {
    struct watch *w;
    uint8_t *buf;
    DWORD cap;
    char *ov;
    aw_object *ev;
};

static void *async_thread(void *arg)
{
    struct async_req r = *(struct async_req *)arg;
    free(arg);
    DWORD bytes = 0;
    int rc = collect(r.w, 1, r.buf, r.cap, &bytes);
    uint64_t status = rc == 0 ? 0 : rc == 1 ? STATUS_CANCELLED : 0xC0000185u; /* STATUS_IO_DEVICE_ERROR */
    /* complete the request before clearing `active`, all under the lock: CloseHandle waits for
     * `active` to drop and the program may then free the OVERLAPPED and close the event, and a new
     * request on the handle (which takes the lock) must find this one finished */
    pthread_mutex_lock(&dw_lock);
    __atomic_store_n(&AW_OV_BYTES(r.ov), (ULONG_PTR)(rc == 0 ? bytes : 0), __ATOMIC_RELAXED);
    __atomic_store_n(&AW_OV_STATUS(r.ov), (ULONG_PTR)status, __ATOMIC_RELEASE);
    if (r.ev)
        aw_obj_signal(r.ev);
    r.w->active = 0;
    r.w->ov = NULL;
    pthread_cond_broadcast(&dw_idle);
    pthread_mutex_unlock(&dw_lock);
    return NULL;
}

static struct watch *watch_for(aw_object *o, DWORD filter, int subtree)
{
    struct watch *w;
    for (w = watches; w; w = w->next)
        if (w->obj == o)
            break;
    if (!w) {
        const char *root = *aw_obj_path(o);
        w = calloc(1, sizeof *w);
        if (!w)
            return NULL;
        w->obj = o;
        w->root = strdup(root);
        w->ifd = inotify_init1(IN_CLOEXEC);
        w->efd = eventfd(0, EFD_CLOEXEC);
        if (!w->root || w->ifd < 0 || w->efd < 0) {
            watch_free(w);
            return NULL;
        }
        w->filter = filter;
        w->subtree = subtree;
        add_tree(w, w->root, "", 0);
        w->next = watches;
        watches = w;
        return w;
    }
    if (w->filter != filter || w->subtree != subtree) { /* a changed filter re-arms the watches */
        for (int i = 0; i < w->nwd; i++) { /* from scratch: a flat watch must not keep the subdirectories */
            inotify_rm_watch(w->ifd, w->wds[i].wd);
            free(w->wds[i].rel);
        }
        w->nwd = 0;
        w->filter = filter;
        w->subtree = subtree;
        add_tree(w, w->root, "", 0);
    }
    return w;
}

API(kernel32, BOOL, ReadDirectoryChangesW,
    (HANDLE dir, void *buffer, DWORD len, BOOL subtree, DWORD filter, DWORD *returned, void *ov, void *routine))
{
    if (returned)
        *returned = 0;
    aw_object *o = aw_handle_get(dir, H_FILE);
    struct stat st;
    if (!o || aw_obj_fd(o) < 0 || !*aw_obj_path(o) || fstat(aw_obj_fd(o), &st) != 0 || !S_ISDIR(st.st_mode))
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!buffer || !len || !filter || (filter & ~(DWORD)FILE_NOTIFY_CHANGE_ALL))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (routine)
        return fail(ERR_NOT_SUPPORTED), FALSE; /* APC completion is not available */
    pthread_mutex_lock(&dw_lock);
    struct watch *w = watch_for(o, filter, subtree != 0);
    if (!w) {
        pthread_mutex_unlock(&dw_lock);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    if (w->active) { /* one outstanding request per handle */
        pthread_mutex_unlock(&dw_lock);
        return fail(ERR_INVALID_PARAMETER), FALSE;
    }
    if (!ov) {
        w->active = 1; /* keeps CloseHandle from freeing the watch under a blocked call */
        pthread_mutex_unlock(&dw_lock);
        DWORD bytes = 0;
        int rc = collect(w, 1, buffer, len, &bytes);
        pthread_mutex_lock(&dw_lock);
        w->active = 0;
        pthread_cond_broadcast(&dw_idle);
        pthread_mutex_unlock(&dw_lock);
        if (rc != 0)
            return fail(rc == 1 ? 995 : aw_errno_to_win(errno)), FALSE; /* ERROR_OPERATION_ABORTED */
        if (returned)
            *returned = bytes;
        return TRUE;
    }
    struct async_req *r = calloc(1, sizeof *r);
    if (!r) {
        pthread_mutex_unlock(&dw_lock);
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    HANDLE hev = AW_OV_EVENT(ov);
    r->w = w;
    r->buf = buffer;
    r->cap = len;
    r->ov = ov;
    r->ev = aw_handle_get((HANDLE)((uintptr_t)hev & ~(uintptr_t)1), H_EVENT);
    if (r->ev)
        aw_obj_reset(r->ev);
    AW_OV_BYTES(ov) = 0;
    AW_OV_STATUS(ov) = STATUS_PENDING;
    w->active = 1;
    w->ov = ov;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int pe = pthread_create(&t, &at, async_thread, r);
    pthread_attr_destroy(&at);
    if (pe) {
        w->active = 0;
        pthread_mutex_unlock(&dw_lock);
        free(r);
        AW_OV_STATUS(ov) = 0;
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    }
    pthread_mutex_unlock(&dw_lock);
    return TRUE;
}
