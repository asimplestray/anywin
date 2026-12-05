/* anywin runtime - files, directories, paths and file mappings (kernel32).
 *
 * Windows paths reach libc through aw_unix_path()/aw_unix_pathW() (drive roots, separators and
 * case-insensitive matching). A file handle is an H_FILE object holding the fd and, for
 * FILE_FLAG_DELETE_ON_CLOSE or FileDispositionInfo, the path to unlink on close. A find handle
 * is an H_FIND object whose ext points to a find_state. */
#include "aw.h"
#include "k32.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define ERR_FILE_NOT_FOUND 2
#define ERR_PATH_NOT_FOUND 3
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_SUPPORTED 50
#define ERR_NO_MORE_FILES 18
#define ERR_ALREADY_EXISTS 183
#define ERR_BAD_LENGTH 24
#define ERR_CALL_NOT_IMPLEMENTED 120

#define FILE_ATTRIBUTE_READONLY 0x1
#define FILE_ATTRIBUTE_HIDDEN 0x2
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400
#define FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u
#define FILE_MAP_COPY 0x1
#define FILE_MAP_WRITE 0x2
#define MOVEFILE_REPLACE_EXISTING 0x1

#define FT_EPOCH_SECS 11644473600ull

BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

/* WIN32_FIND_DATAW, x64 layout */
typedef struct find_data_w {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1;
    WCHAR cFileName[260];
    WCHAR cAlternateFileName[14];
} FIND_DATA_W;

/* ---- time and attribute conversion ------------------------------------- */
static uint64_t ts_to_ft64(struct timespec ts)
{
    return ((uint64_t)ts.tv_sec + FT_EPOCH_SECS) * 10000000ull + (uint64_t)ts.tv_nsec / 100u;
}

static void put_ft(FILETIME *ft, struct timespec ts)
{
    uint64_t t = ts_to_ft64(ts);
    ft->dwLowDateTime = (DWORD)t;
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

static struct timespec ft_to_ts(uint64_t t)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(t / 10000000ull) - (time_t)FT_EPOCH_SECS;
    ts.tv_nsec = (long)((t % 10000000ull) * 100u);
    return ts;
}

static DWORD attrs_of(const struct stat *st, const char *name)
{
    DWORD a = 0;
    if (S_ISDIR(st->st_mode))
        a |= FILE_ATTRIBUTE_DIRECTORY;
    if (S_ISLNK(st->st_mode))
        a |= FILE_ATTRIBUTE_REPARSE_POINT;
    if (!(st->st_mode & S_IWUSR))
        a |= FILE_ATTRIBUTE_READONLY;
    if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, ".."))
        a |= FILE_ATTRIBUTE_HIDDEN;
    return a ? a : FILE_ATTRIBUTE_NORMAL;
}

static DWORD fail(DWORD err)
{
    aw_set_last_error(err);
    return 0;
}

static DWORD fail_errno(void)
{
    aw_set_last_error(aw_errno_to_win(errno));
    return 0;
}

/* ---- Windows path helpers ----------------------------------------------- */
/* Turns a (possibly relative) Windows path into an absolute one with normalized components. */
static void win_full_path(const char *in, char *out, size_t cap)
{
    char gc[4096], joined[8192], cwd[4096];
    if (!getcwd(gc, sizeof gc))
        gc[0] = 0;
    char *wc = aw_win_path(gc[0] ? gc : "/");
    snprintf(cwd, sizeof cwd, "%s", wc);
    free(wc);
    int absdrive = strlen(in) >= 3 && isalpha((unsigned char)in[0]) && in[1] == ':' && (in[2] == '\\' || in[2] == '/');
    if (absdrive)
        snprintf(joined, sizeof joined, "%s", in);
    else if (in[0] == '\\' || in[0] == '/')
        snprintf(joined, sizeof joined, "%.2s%s", cwd, in);
    else if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        /* drive-relative ("Z:." or "Z:dir"): relative to that drive's current directory, which is
         * the process's current directory on its own drive (the MSVC CRT's _getcwd asks for "X:."),
         * else the drive's root (no per-drive directories are kept) */
        if (toupper((unsigned char)in[0]) == toupper((unsigned char)cwd[0]) && cwd[1] == ':')
            snprintf(joined, sizeof joined, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '\\' ? "" : "\\", in + 2);
        else
            snprintf(joined, sizeof joined, "%c:\\%s", toupper((unsigned char)in[0]), in + 2);
    }
    else
        snprintf(joined, sizeof joined, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '\\' ? "" : "\\", in);

    /* trailing spaces and periods of a path that does not end in a separator are dropped, as in
     * aw_unix_path (a last segment of "." or ".." is resolved below instead) */
    {
        size_t jl0 = strlen(joined);
        const char *seg = joined + jl0;
        while (seg > joined && seg[-1] != '\\' && seg[-1] != '/')
            seg--;
        if (strcmp(seg, ".") && strcmp(seg, ".."))
            while (jl0 > (size_t)(seg - joined) && (joined[jl0 - 1] == ' ' || joined[jl0 - 1] == '.'))
                joined[--jl0] = 0;
    }
    /* normalize: drive root first, then components with . and .. resolved */
    char comps[8192] = "";
    size_t cl = 0;
    char dr = (char)toupper((unsigned char)joined[0]);
    const char *p = joined + 2;
    while (*p) {
        while (*p == '\\' || *p == '/')
            p++;
        if (!*p)
            break;
        const char *e = p;
        while (*e && *e != '\\' && *e != '/')
            e++;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') {
            /* current directory: nothing to add */
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (cl > 0 && comps[cl - 1] != '\\')
                cl--;
            if (cl > 0)
                cl--;
        } else if (cl + 1 + len < sizeof comps) {
            comps[cl++] = '\\';
            memcpy(comps + cl, p, len);
            cl += len;
        }
        p = e;
    }
    /* like Windows, a trailing separator survives ("C:\\a\\b\\" stays as is): callers append
     * file names to the result directly */
    size_t jl = strlen(joined);
    if (cl && jl && (joined[jl - 1] == '\\' || joined[jl - 1] == '/') && cl + 1 < sizeof comps)
        comps[cl++] = '\\';
    comps[cl] = 0;
    snprintf(out, cap, "%c:%s", dr, cl ? comps : "\\");
}

/* Windows path -> unix directory, last component (pattern) split off. */
static void split_pattern(const char *u, char *dirwin, size_t cap, const char **pattern)
{
    const char *s = strrchr(u, '\\');
    const char *s2 = strrchr(u, '/');
    if (!s || (s2 && s2 > s))
        s = s2;
    if (!s) {
        snprintf(dirwin, cap, "%s", ".");
        *pattern = u;
        return;
    }
    size_t n = (size_t)(s - u);
    if (n == 0)
        snprintf(dirwin, cap, "\\");
    else if (n == 2 && u[1] == ':')
        snprintf(dirwin, cap, "%.2s\\", u);
    else
        snprintf(dirwin, cap, "%.*s", (int)n, u);
    *pattern = s + 1;
}

/* ---- CreateFile / ReadFile ----------------------------------------------- */
static HANDLE open_file(const char *wpath, DWORD access, DWORD disp, DWORD flags)
{
    char *u = aw_unix_path(wpath);
    struct stat st;
    int existed = stat(u, &st) == 0;
    if (existed && S_ISDIR(st.st_mode) && !(flags & FILE_FLAG_BACKUP_SEMANTICS)) {
        free(u);
        aw_set_last_error(ERR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    int rd = (access & 0x80000000u) || !(access & 0x40000000u);
    int wr = access & 0x40000000u;
    int of = rd && wr ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
    switch (disp) {
    case 1: of |= O_CREAT | O_EXCL; break;   /* CREATE_NEW */
    case 2: of |= O_CREAT | O_TRUNC; break;  /* CREATE_ALWAYS */
    case 3: break;                           /* OPEN_EXISTING */
    case 4: of |= O_CREAT; break;            /* OPEN_ALWAYS */
    case 5: of |= O_TRUNC; break;            /* TRUNCATE_EXISTING */
    default:
        free(u);
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (existed && S_ISDIR(st.st_mode))
        of = O_RDONLY | O_DIRECTORY;
    int fd = open(u, of | O_CLOEXEC, 0666);
    if (fd < 0) {
        int e = errno;
        TRACE("CreateFile \"%s\" (%s) failed: %s", wpath, u, strerror(e));
        free(u);
        aw_set_last_error(aw_errno_to_win(e));
        return INVALID_HANDLE_VALUE;
    }
    /* CREATE_ALWAYS and OPEN_ALWAYS report ERROR_ALREADY_EXISTS on success when the file was there */
    aw_set_last_error((disp == 2 || disp == 4) && existed ? ERR_ALREADY_EXISTS : 0);
    aw_object *o = aw_object_new(H_FILE);
    aw_obj_set_fd(o, fd);
    *aw_obj_path(o) = u; /* freed by the handle close path */
    *aw_obj_delete_on_close(o) = (flags & FILE_FLAG_DELETE_ON_CLOSE) ? 1 : 0;
    HANDLE h = aw_handle_alloc(H_FILE, o);
    if (!h) {
        close(fd);
        free(u);
        free(o);
        aw_set_last_error(ERR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

API(kernel32, HANDLE, CreateFileW, (const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags,
                                    HANDLE tmpl))
{
    (void)share;
    (void)sa;
    (void)tmpl;
    char *w = aw_w2u(name, -1);
    if (!w) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (aw_pipe_name(w)) { /* \\.\pipe\NAME connects to a named pipe (k32_pipe.c) */
        HANDLE ph = aw_pipe_open(w, access, disp);
        free(w);
        return ph;
    }
    HANDLE h = open_file(w, access, disp, flags);
    free(w);
    return h;
}

API(kernel32, HANDLE, CreateFileA, (const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags,
                                    HANDLE tmpl))
{
    (void)share;
    (void)sa;
    (void)tmpl;
    if (!name) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (aw_pipe_name(name))
        return aw_pipe_open(name, access, disp);
    return open_file(name, access, disp, flags);
}

/* CREATEFILE2_EXTENDED_PARAMETERS (x64): dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags,
 * lpSecurityAttributes, hTemplateFile. */
typedef struct {
    DWORD dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags;
    void *sa;
    HANDLE tmpl;
} CREATE_FILE2_PARAMS;

API(kernel32, HANDLE, CreateFile2,
    (const WCHAR *name, DWORD access, DWORD share, DWORD disp, const CREATE_FILE2_PARAMS *params))
{
    DWORD flags = 0;
    void *sa = NULL;
    HANDLE tmpl = NULL;
    if (params) {
        if (params->dwSize < sizeof *params) {
            aw_set_last_error(ERR_INVALID_PARAMETER);
            return INVALID_HANDLE_VALUE;
        }
        flags = params->dwFileAttributes | params->dwFileFlags;
        sa = params->sa;
        tmpl = params->tmpl;
    }
    return __aw_kernel32_CreateFileW(name, access, share, sa, disp, flags, tmpl);
}

/* ReOpenFile: a new handle on the same path with the requested access and flags. The original
 * handle is left untouched, as on Windows. */
API(kernel32, HANDLE, ReOpenFile, (HANDLE file, DWORD access, DWORD share, DWORD flags))
{
    aw_object *o = aw_handle_get(file, H_FILE);
    char **path = o ? aw_obj_path(o) : NULL;
    if (!o || !path || !*path || aw_obj_fd(o) < 0) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return INVALID_HANDLE_VALUE;
    }
    return __aw_kernel32_CreateFileA(*path, access, share, NULL, 3 /* OPEN_EXISTING */, flags, NULL);
}

API(kernel32, BOOL, ReadFile, (HANDLE h, void *buf, DWORD n, DWORD *nread, void *ov))
{
    if (nread)
        *nread = 0;
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    ssize_t r;
    if (ov) {
        /* OVERLAPPED Offset/OffsetHigh; the call is synchronous */
        uint64_t off = AW_OV_OFFSET(ov) | ((uint64_t)AW_OV_OFFSETHIGH(ov) << 32);
        do
            r = pread(fd, buf, n, (off_t)off);
        while (r < 0 && errno == EINTR);
    } else {
        do
            r = read(fd, buf, n);
        while (r < 0 && errno == EINTR);
    }
    if (r < 0) {
        fail_errno();
        return FALSE;
    }
    if (ov) { /* OVERLAPPED result: Internal = status 0, InternalHigh = bytes transferred */
        AW_OV_STATUS(ov) = 0;
        AW_OV_BYTES(ov) = (ULONG_PTR)r;
    }
    if (nread)
        *nread = (DWORD)r;
    return TRUE;
}

/* ---- ReadFileEx / WriteFileEx --------------------------------------------------------------
 * The request runs at OVERLAPPED.Offset/OffsetHigh and its completion routine
 * (error, bytes, OVERLAPPED*) is queued as a user APC for the calling thread, so it runs only when
 * that thread enters an alertable wait (SleepEx, WaitFor*Ex, MsgWaitForMultipleObjectsEx), which
 * then returns WAIT_IO_COMPLETION. A file (seekable descriptor) is transferred before the call
 * returns, as its transfer never blocks; a pipe, socket or character device is transferred by a
 * detached worker thread, so a read with nothing to read is pending (Internal == STATUS_PENDING)
 * until data arrives and does not block the caller. */
#define ERR_HANDLE_EOF 38
#define ERR_BROKEN_PIPE 109
#define STATUS_PENDING_L 0x103u
#define STATUS_END_OF_FILE_L 0xC0000011u
#define STATUS_UNSUCCESSFUL_L 0xC0000001u

int aw_apc_queue(DWORD tid, void(WINAPI *fn)(ULONG_PTR), ULONG_PTR arg); /* sync.c */

typedef void(WINAPI *FILE_IO_COMPLETION)(DWORD err, DWORD bytes, void *ov);

struct fio {
    int fd, write, seekable;
    void *buf;
    DWORD n, err, bytes;
    int64_t at; /* -1: the current position (append for a write at offset -1) */
    int append;
    void *ov;
    FILE_IO_COMPLETION cr;
    DWORD tid;
};

/* does the transfer; fills err and bytes (err 0 on success) */
static void fio_transfer(struct fio *f)
{
    DWORD done = 0;
    f->err = 0;
    if (f->append)
        lseek(f->fd, 0, SEEK_END);
    while (done < f->n) {
        ssize_t r;
        if (f->write)
            r = f->at >= 0 ? pwrite(f->fd, (const char *)f->buf + done, f->n - done, (off_t)(f->at + done))
                           : write(f->fd, (const char *)f->buf + done, f->n - done);
        else
            r = f->at >= 0 ? pread(f->fd, (char *)f->buf + done, f->n - done, (off_t)(f->at + done))
                           : read(f->fd, (char *)f->buf + done, f->n - done);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            f->err = aw_errno_to_win(errno);
            break;
        }
        if (r == 0) { /* end of file (a read) */
            if (!f->write)
                f->err = f->seekable ? ERR_HANDLE_EOF : ERR_BROKEN_PIPE;
            break;
        }
        done += (DWORD)r;
        if (!f->write)
            break; /* a read returns what is there, as the Windows read does */
    }
    f->bytes = done;
    if (f->err == ERR_HANDLE_EOF && done)
        f->err = 0;
}

static uint32_t fio_status(DWORD err)
{
    switch (err) {
    case 0: return 0;
    case ERR_HANDLE_EOF: return STATUS_END_OF_FILE_L;
    case ERR_ACCESS_DENIED: return 0xC0000022u;
    default: return STATUS_UNSUCCESSFUL_L;
    }
}

static void fio_publish(struct fio *f)
{
    AW_OV_BYTES(f->ov) = f->bytes;
    __atomic_store_n(&AW_OV_STATUS(f->ov), (ULONG_PTR)fio_status(f->err), __ATOMIC_RELEASE);
}

/* the user APC: runs the completion routine on the thread that started the request */
static void WINAPI fio_apc(ULONG_PTR arg)
{
    struct fio *f = (struct fio *)arg;
    FILE_IO_COMPLETION cr = f->cr;
    DWORD err = f->err, bytes = f->bytes;
    void *ov = f->ov;
    free(f);
    cr(err, bytes, ov);
}

static void *fio_worker(void *p)
{
    struct fio *f = p;
    fio_transfer(f);
    fio_publish(f);
    if (!aw_apc_queue(f->tid, fio_apc, (ULONG_PTR)f))
        free(f);
    return NULL;
}

static BOOL file_io_ex(HANDLE h, void *buf, DWORD n, void *ov, FILE_IO_COMPLETION cr, int write)
{
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!ov || !cr || (!buf && n))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct fio *f = calloc(1, sizeof *f);
    if (!f)
        return fail(8 /* ERROR_NOT_ENOUGH_MEMORY */), FALSE;
    f->fd = fd;
    f->write = write;
    f->buf = buf;
    f->n = n;
    f->ov = ov;
    f->cr = cr;
    f->tid = aw_current_tid();
    f->seekable = lseek(fd, 0, SEEK_CUR) >= 0;
    f->at = -1;
    if (f->seekable) {
        if (write && AW_OV_OFFSET(ov) == 0xFFFFFFFFu && AW_OV_OFFSETHIGH(ov) == 0xFFFFFFFFu)
            f->append = 1;
        else
            f->at = (int64_t)(AW_OV_OFFSET(ov) | ((uint64_t)AW_OV_OFFSETHIGH(ov) << 32));
    }
    __atomic_store_n(&AW_OV_STATUS(ov), (ULONG_PTR)STATUS_PENDING_L, __ATOMIC_RELEASE);
    AW_OV_BYTES(ov) = 0;
    if (f->seekable) {
        fio_transfer(f);
        if (!write && f->err == ERR_HANDLE_EOF && !f->bytes) {
            /* a read that starts at the end of a file fails at once, no routine is queued */
            fio_publish(f);
            free(f);
            return fail(ERR_HANDLE_EOF), FALSE;
        }
        fio_publish(f);
        if (!aw_apc_queue(f->tid, fio_apc, (ULONG_PTR)f)) {
            free(f);
            return fail(8), FALSE;
        }
        return TRUE;
    }
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 256 * 1024);
    int rc = pthread_create(&t, &a, fio_worker, f);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        free(f);
        return fail(8), FALSE;
    }
    return TRUE;
}

API(kernel32, BOOL, ReadFileEx, (HANDLE h, void *buf, DWORD n, void *ov, FILE_IO_COMPLETION cr))
{
    return file_io_ex(h, buf, n, ov, cr, 0);
}

API(kernel32, BOOL, WriteFileEx, (HANDLE h, const void *buf, DWORD n, void *ov, FILE_IO_COMPLETION cr))
{
    return file_io_ex(h, (void *)buf, n, ov, cr, 1);
}

/* ---- find -------------------------------------------------------------------- */
struct find_state {
    char **names;  /* listing in Windows order (aw_dir_list: ".", "..", then sorted) */
    size_t n, pos;
    char *pattern; /* UTF-8, Windows wildcards (* and ?) */
    char *dirunix;
};
extern char **aw_dir_list(const char *dir, size_t *count); /* msvcrt2.c */

void aw_find_release(void *p)
{
    struct find_state *st = p;
    if (!st)
        return;
    for (size_t i = 0; i < st->n; i++)
        free(st->names[i]);
    free(st->names);
    free(st->pattern);
    free(st->dirunix);
    free(st);
}

static void fill_find_data(FIND_DATA_W *d, const char *dirunix, const char *name)
{
    memset(d, 0, sizeof *d);
    struct stat st;
    char *full = NULL;
    if (asprintf(&full, "%s/%s", dirunix, name) >= 0 && lstat(full, &st) == 0) {
        d->dwFileAttributes = attrs_of(&st, name);
        put_ft(&d->ftCreationTime, st.st_ctim);
        put_ft(&d->ftLastAccessTime, st.st_atim);
        put_ft(&d->ftLastWriteTime, st.st_mtim);
        uint64_t size = (uint64_t)st.st_size;
        d->nFileSizeHigh = (DWORD)(size >> 32);
        d->nFileSizeLow = (DWORD)size;
    } else {
        d->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    }
    free(full);
    WCHAR *w = aw_u2w(name, -1);
    size_t wl = aw_wcslen(w);
    if (wl > 259)
        wl = 259;
    memcpy(d->cFileName, w, wl * sizeof(WCHAR));
    d->cFileName[wl] = 0;
    free(w);
}

/* advances to the next entry matching the pattern; 0 when there are none left */
static int next_match(struct find_state *st, FIND_DATA_W *d)
{
    while (st->pos < st->n) {
        const char *name = st->names[st->pos++];
        if (fnmatch(st->pattern, name, FNM_CASEFOLD | FNM_NOESCAPE) == 0) {
            fill_find_data(d, st->dirunix, name);
            return 1;
        }
    }
    return 0;
}

API(kernel32, HANDLE, FindFirstFileExW, (const WCHAR *name, DWORD level, FIND_DATA_W *data, DWORD searchop,
                                         void *filter, DWORD flags))
{
    (void)level;
    (void)searchop;
    (void)filter;
    (void)flags;
    char *u = aw_w2u(name, -1);
    if (!u || !*u) {
        free(u);
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    char dirwin[4096];
    const char *pattern;
    split_pattern(u, dirwin, sizeof dirwin, &pattern);
    struct find_state *st = calloc(1, sizeof *st);
    st->pattern = strdup(strcmp(pattern, "*.*") ? pattern : "*");
    st->dirunix = aw_unix_path(dirwin);
    free(u);
    st->names = st->dirunix ? aw_dir_list(st->dirunix, &st->n) : NULL;
    if (!st->names) {
        int e = errno;
        aw_find_release(st);
        aw_set_last_error(aw_errno_to_win(e));
        return INVALID_HANDLE_VALUE;
    }
    if (!next_match(st, data)) {
        aw_find_release(st);
        aw_set_last_error(ERR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    aw_object *o = aw_object_new(H_FIND);
    *aw_obj_ext(o) = st;
    HANDLE h = aw_handle_alloc(H_FIND, o);
    if (!h) {
        aw_find_release(st);
        free(o);
        aw_set_last_error(8);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

API(kernel32, BOOL, FindNextFileW, (HANDLE h, FIND_DATA_W *data))
{
    aw_object *o = aw_handle_get(h, H_FIND);
    struct find_state *st = o ? *aw_obj_ext(o) : NULL;
    if (!st) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (!next_match(st, data)) {
        aw_set_last_error(ERR_NO_MORE_FILES);
        return FALSE;
    }
    return TRUE;
}

API(kernel32, BOOL, FindClose, (HANDLE h))
{
    return __aw_kernel32_CloseHandle(h);
}

/* ---- directories and paths ------------------------------------------------ */
API(kernel32, DWORD, GetCurrentDirectoryW, (DWORD len, WCHAR *buf))
{
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd))
        return fail_errno();
    char *win = aw_win_path(cwd);
    WCHAR *w = aw_u2w(win, -1);
    free(win);
    DWORD n = (DWORD)aw_wcslen(w);
    if (len <= n || !buf) {
        free(w);
        return n + 1;
    }
    memcpy(buf, w, (n + 1) * sizeof(WCHAR));
    free(w);
    return n;
}

API(kernel32, DWORD, GetFullPathNameW, (const WCHAR *name, DWORD len, WCHAR *buf, WCHAR **filepart))
{
    char *u = aw_w2u(name, -1);
    if (!u)
        return fail(ERR_INVALID_PARAMETER);
    char full[8192];
    win_full_path(u, full, sizeof full);
    free(u);
    WCHAR *w = aw_u2w(full, -1);
    DWORD n = (DWORD)aw_wcslen(w);
    if (len <= n || !buf) {
        free(w);
        return n + 1;
    }
    memcpy(buf, w, (n + 1) * sizeof(WCHAR));
    if (filepart) {
        *filepart = NULL;
        for (DWORD i = 0; i < n; i++)
            if (buf[i] == '\\')
                *filepart = buf + i + 1;
    }
    free(w);
    return n;
}

static int file_exists(const char *wpath)
{
    char *u = aw_unix_path(wpath);
    struct stat st;
    int ok = stat(u, &st) == 0 && S_ISREG(st.st_mode);
    free(u);
    return ok;
}

/* tries one candidate; on success stores its full Windows path in *found */
static int try_candidate(const char *name, const char *ext, int add_ext, char **found)
{
    char full[8192], cand[8192];
    snprintf(cand, sizeof cand, "%s%s", name, add_ext ? ext : "");
    win_full_path(cand, full, sizeof full);
    if (!file_exists(full))
        return 0;
    *found = strdup(full);
    return 1;
}

API(kernel32, DWORD, SearchPathW, (const WCHAR *path, const WCHAR *file, const WCHAR *ext, DWORD len, WCHAR *buf,
                                   WCHAR **filepart))
{
    char *f = aw_w2u(file, -1);
    char *e = aw_w2u(ext, -1);
    char *dirs = aw_w2u(path, -1);
    if (!f || !*f) {
        free(f);
        free(e);
        free(dirs);
        return fail(ERR_INVALID_PARAMETER);
    }
    const char *ex = e && *e ? e : "";
    const char *dot = strrchr(f, '.');
    int has_ext = dot && !strchr(dot, '\\') && !strchr(dot, '/');
    char *found = NULL;
    if (strchr(f, '\\') || strchr(f, '/') || (isalpha((unsigned char)f[0]) && f[1] == ':')) {
        if (!try_candidate(f, ex, 0, &found) && !has_ext)
            try_candidate(f, ex, 1, &found);
    } else {
        /* explicit directories (';' separated, Windows form); without them: the working directory, then PATH */
        int explicit_dirs = dirs && *dirs;
        char *list = strdup(explicit_dirs ? dirs : ".");
        for (char *tok = strtok(list, ";"); tok && !found; tok = strtok(NULL, ";")) {
            char dirw[4096], name[8192];
            if (tok[0] == '/') {
                char *wp = aw_win_path(tok);
                snprintf(dirw, sizeof dirw, "%s", wp);
                free(wp);
            } else
                snprintf(dirw, sizeof dirw, "%s", tok);
            snprintf(name, sizeof name, "%s\\%s", dirw, f);
            if (!try_candidate(name, ex, 0, &found) && !has_ext)
                try_candidate(name, ex, 1, &found);
        }
        if (!explicit_dirs && !found) {
            /* PATH uses ':' separators and Linux directories */
            const char *pe = getenv("PATH");
            char *pl = strdup(pe ? pe : "");
            for (char *tok = strtok(pl, ":"); tok && !found; tok = strtok(NULL, ":")) {
                char *wp = aw_win_path(tok);
                char name[8192];
                snprintf(name, sizeof name, "%s\\%s", wp, f);
                free(wp);
                if (!try_candidate(name, ex, 0, &found) && !has_ext)
                    try_candidate(name, ex, 1, &found);
            }
            free(pl);
        }
        free(list);
    }
    free(f);
    free(e);
    free(dirs);
    if (!found)
        return fail(ERR_FILE_NOT_FOUND);
    WCHAR *w = aw_u2w(found, -1);
    DWORD n = (DWORD)aw_wcslen(w);
    DWORD ret = n;
    if (len <= n || !buf) {
        ret = n + 1;
    } else {
        memcpy(buf, w, (n + 1) * sizeof(WCHAR));
        if (filepart) {
            *filepart = NULL;
            for (DWORD i = 0; i < n; i++)
                if (buf[i] == '\\')
                    *filepart = buf + i + 1;
        }
    }
    free(w);
    free(found);
    return ret;
}

/* %TEMP% as a Windows directory with a trailing backslash; created when missing. */
API(kernel32, DWORD, GetTempPathW, (DWORD len, WCHAR *buf))
{
    const char *t = getenv("TEMP");
    if (!t || !*t)
        t = "Z:\\tmp";
    char dir[4096];
    size_t n = strlen(t);
    snprintf(dir, sizeof dir, "%s%s", t, n && t[n - 1] == '\\' ? "" : "\\");
    char *u = aw_unix_path(dir);
    mkdir(u, 0700);
    free(u);
    WCHAR *w = aw_u2w(dir, -1);
    DWORD wl = (DWORD)aw_wcslen(w);
    if (len <= wl || !buf) {
        free(w);
        return wl + 1;
    }
    memcpy(buf, w, (wl + 1) * sizeof(WCHAR));
    free(w);
    return wl;
}

static int copy_file_unix(const char *from, const char *to)
{
    int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[65536];
    ssize_t r;
    int ok = 0;
    while ((r = read(in, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0; off < r;) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) {
                ok = -1;
                goto done;
            }
            off += w;
        }
    }
    ok = r < 0 ? -1 : 0;
done:
    close(in);
    close(out);
    return ok;
}

API(kernel32, BOOL, MoveFileExW, (const WCHAR *from, const WCHAR *to, DWORD flags))
{
    char *uf = aw_unix_pathW(from), *ut = aw_unix_pathW(to);
    BOOL ok = FALSE;
    struct stat st;
    if (!uf || !ut) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
    } else if (lstat(uf, &st) != 0) {
        fail_errno(); /* a missing source is reported before an existing destination */
    } else if (!(flags & MOVEFILE_REPLACE_EXISTING) && lstat(ut, &st) == 0) {
        aw_set_last_error(ERR_ALREADY_EXISTS);
    } else if (rename(uf, ut) == 0) {
        ok = TRUE;
    } else if (errno == EXDEV && lstat(uf, &st) == 0 && !S_ISDIR(st.st_mode) && copy_file_unix(uf, ut) == 0 &&
               unlink(uf) == 0) {
        ok = TRUE; /* different file systems: copy, then remove the source */
    } else {
        fail_errno();
    }
    free(uf);
    free(ut);
    return ok;
}

/* ---- handle information --------------------------------------------------- */
struct by_handle_info {
    DWORD attributes;
    FILETIME ctime, atime, mtime;
    DWORD volume;
    DWORD size_hi, size_lo;
    DWORD links;
    DWORD index_hi, index_lo;
};

API(kernel32, BOOL, GetFileInformationByHandle, (HANDLE h, struct by_handle_info *info))
{
    int fd = aw_handle_fd(h);
    struct stat st;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (fstat(fd, &st) != 0)
        return fail_errno(), FALSE;
    memset(info, 0, sizeof *info);
    info->attributes = attrs_of(&st, NULL);
    put_ft(&info->ctime, st.st_ctim);
    put_ft(&info->atime, st.st_atim);
    put_ft(&info->mtime, st.st_mtim);
    info->volume = (DWORD)st.st_dev;
    info->size_hi = (DWORD)((uint64_t)st.st_size >> 32);
    info->size_lo = (DWORD)st.st_size;
    info->links = (DWORD)st.st_nlink;
    info->index_hi = (DWORD)((uint64_t)st.st_ino >> 32);
    info->index_lo = (DWORD)st.st_ino;
    return TRUE;
}

/* FILE_INFO_BY_HANDLE_CLASS: 0 FileBasicInfo, 1 FileStandardInfo */
API(kernel32, BOOL, GetFileInformationByHandleEx, (HANDLE h, DWORD cls, void *buf, DWORD size))
{
    int fd = aw_handle_fd(h);
    struct stat st;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (fstat(fd, &st) != 0)
        return fail_errno(), FALSE;
    if (cls == 0) {
        if (size < 40)
            return fail(ERR_BAD_LENGTH), FALSE;
        uint64_t *q = buf;
        q[0] = ts_to_ft64(st.st_ctim);
        q[1] = ts_to_ft64(st.st_atim);
        q[2] = ts_to_ft64(st.st_mtim);
        q[3] = ts_to_ft64(st.st_ctim);
        *(DWORD *)((char *)buf + 32) = attrs_of(&st, NULL);
        return TRUE;
    }
    if (cls == 1) {
        if (size < 24)
            return fail(ERR_BAD_LENGTH), FALSE;
        uint64_t *q = buf;
        q[0] = (uint64_t)((st.st_blocks * 512 + 4095) / 4096 * 4096); /* AllocationSize */
        q[1] = (uint64_t)st.st_size;                                  /* EndOfFile */
        *(DWORD *)((char *)buf + 16) = (DWORD)st.st_nlink;
        *((char *)buf + 20) = 0;                                      /* DeletePending */
        *((char *)buf + 21) = S_ISDIR(st.st_mode) ? 1 : 0;            /* Directory */
        return TRUE;
    }
    return fail(ERR_INVALID_PARAMETER), FALSE;
}

API(kernel32, BOOL, SetFileInformationByHandle, (HANDLE h, DWORD cls, void *buf, DWORD size))
{
    (void)size;
    aw_object *o = aw_handle_object(h);
    if (!o || aw_obj_fd(o) < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (cls == 0)                 /* FileBasicInfo: timestamps and attributes are not changed here */
        return TRUE;
    if (cls == 4) {               /* FileDispositionInfo: DeleteFile flag, applied on close */
        *aw_obj_delete_on_close(o) = *(BYTE *)buf ? 1 : 0;
        return TRUE;
    }
    return fail(ERR_CALL_NOT_IMPLEMENTED), FALSE;
}

API(kernel32, BOOL, SetFileTime, (HANDLE h, const FILETIME *created, const FILETIME *access, const FILETIME *write))
{
    (void)created;
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    if (access)
        ts[0] = ft_to_ts(((uint64_t)access->dwHighDateTime << 32) | access->dwLowDateTime);
    if (write)
        ts[1] = ft_to_ts(((uint64_t)write->dwHighDateTime << 32) | write->dwLowDateTime);
    if (futimens(fd, ts) != 0)
        return fail_errno(), FALSE;
    return TRUE;
}

/* ---- file mappings -------------------------------------------------------- */
/* Live views: base address and length, so UnmapViewOfFile can release them. */
#define MAX_VIEWS 256
static struct { void *addr; size_t len; } views[MAX_VIEWS];
static pthread_mutex_t views_lock = PTHREAD_MUTEX_INITIALIZER;

API(kernel32, HANDLE, CreateFileMappingA, (HANDLE file, void *sa, DWORD protect, DWORD hi, DWORD lo, const char *name))
{
    (void)sa;
    (void)protect;
    (void)name;
    uint64_t size = ((uint64_t)hi << 32) | lo;
    int fd;
    if (file == INVALID_HANDLE_VALUE) {
        fd = memfd_create("anywin-mapping", MFD_CLOEXEC);
        if (fd < 0)
            return fail_errno(), NULL;
        if (!size || ftruncate(fd, (off_t)size) != 0) {
            close(fd);
            return fail(ERR_INVALID_PARAMETER), NULL;
        }
    } else {
        int src = aw_handle_fd(file);
        if (src < 0)
            return fail(ERR_INVALID_HANDLE), NULL;
        fd = fcntl(src, F_DUPFD_CLOEXEC, 0);
        if (fd < 0)
            return fail_errno(), NULL;
        if (!size) {
            struct stat st;
            fstat(fd, &st);
            size = (uint64_t)st.st_size;
        }
    }
    aw_object *o = aw_object_new(H_MAPPING);
    aw_obj_set_fd(o, fd);
    *aw_obj_ext(o) = (void *)(uintptr_t)size; /* size kept in the pointer slot, nothing to free */
    HANDLE h = aw_handle_alloc(H_MAPPING, o);
    if (!h) {
        close(fd);
        free(o);
        return fail(8), NULL;
    }
    aw_set_last_error(0);
    return h;
}

#define ERR_INVALID_ADDRESS 487
#define ERR_MAPPED_ALIGNMENT 1132

/* MapViewOfFile and MapViewOfFileEx: with a base address the view goes exactly there or the call
 * fails (ERROR_INVALID_ADDRESS when the range is taken); the address and the file offset must be
 * 64 KiB aligned (the allocation granularity). */
static void *map_view(HANDLE h, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T bytes, void *want)
{
    aw_object *o = aw_handle_get(h, H_MAPPING);
    if (!o)
        return fail(ERR_INVALID_HANDLE), NULL;
    uint64_t total = (uint64_t)(uintptr_t)*aw_obj_ext(o);
    uint64_t off = ((uint64_t)off_hi << 32) | off_lo;
    if (off > total)
        return fail(ERR_INVALID_PARAMETER), NULL;
    size_t len = bytes ? bytes : (size_t)(total - off);
    if (!len)
        return fail(ERR_INVALID_PARAMETER), NULL;
    /* mmap needs a page-aligned offset: map from the page below and return the adjusted pointer */
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t base = off - off % pg;
    size_t delta = (size_t)(off - base);
    int prot = PROT_READ | ((access & FILE_MAP_WRITE) ? PROT_WRITE : 0);
    /* FILE_MAP_COPY (1) alone is copy-on-write; FILE_MAP_ALL_ACCESS contains that bit but also WRITE */
    int flags = ((access & 0x7) == FILE_MAP_COPY) ? MAP_PRIVATE : MAP_SHARED;
    if (want && (((uintptr_t)want & 0xFFFF) || (off & 0xFFFF)))
        return fail(ERR_MAPPED_ALIGNMENT), NULL;
    void *p = mmap(want, len + delta, prot, flags | (want ? MAP_FIXED_NOREPLACE : 0), aw_obj_fd(o), (off_t)base);
    if (p == MAP_FAILED)
        return fail(want && errno == EEXIST ? ERR_INVALID_ADDRESS : aw_errno_to_win(errno)), NULL;
    if (want && p != want) { /* a kernel without MAP_FIXED_NOREPLACE treats the address as a hint */
        munmap(p, len + delta);
        return fail(ERR_INVALID_ADDRESS), NULL;
    }
    pthread_mutex_lock(&views_lock);
    for (int i = 0; i < MAX_VIEWS; i++)
        if (!views[i].addr) {
            views[i].addr = p;
            views[i].len = len + delta;
            break;
        }
    pthread_mutex_unlock(&views_lock);
    aw_set_last_error(0);
    return (char *)p + delta;
}

API(kernel32, void *, MapViewOfFile, (HANDLE h, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T bytes))
{
    return map_view(h, access, off_hi, off_lo, bytes, NULL);
}

API(kernel32, void *, MapViewOfFileEx, (HANDLE h, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T bytes, void *base))
{
    return map_view(h, access, off_hi, off_lo, bytes, base);
}

API(kernel32, BOOL, UnmapViewOfFile, (void *addr))
{
    if (!addr)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
    void *base = (void *)((uintptr_t)addr - ((uintptr_t)addr % pg));
    size_t len = 0;
    pthread_mutex_lock(&views_lock);
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].addr == base) {
            len = views[i].len;
            views[i].addr = NULL;
            break;
        }
    pthread_mutex_unlock(&views_lock);
    if (!len)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (munmap(base, len) != 0)
        return fail_errno(), FALSE;
    return TRUE;
}

/* Extent of the live view that contains addr (stk_kernel.c: FlushViewOfFile with a zero length):
 * *len = bytes from addr to the end of the view; returns 0 when addr is in no view. */
int aw_view_extent(const void *addr, size_t *len)
{
    int ok = 0;
    pthread_mutex_lock(&views_lock);
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].addr && (const char *)addr >= (const char *)views[i].addr &&
            (const char *)addr < (const char *)views[i].addr + views[i].len) {
            *len = (size_t)((const char *)views[i].addr + views[i].len - (const char *)addr);
            ok = 1;
            break;
        }
    pthread_mutex_unlock(&views_lock);
    return ok;
}
