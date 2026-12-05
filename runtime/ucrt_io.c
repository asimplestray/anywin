/* UCRT low-level I/O that sits on top of msvcrt2.c's descriptors: fd <-> kernel32 HANDLE mapping
 * (_get_osfhandle / _open_osfhandle), _dup/_dup2, _setmode, _isatty, _lseek, _chsize_s, _commit,
 * _locking, the _sopen family, _access/_chmod/_umask, rmdir/mkdir, the _stat64i32 family and conio.
 *
 * File descriptors are Linux fds. A kernel32 HANDLE for a file is an H_FILE object that holds an fd
 * (sync.c / file.c). _open_osfhandle(h) returns the handle's own fd and remembers fd -> h;
 * _get_osfhandle(fd) returns that handle, or creates an H_FILE object over the fd the first time.
 * _close(fd) (msvcrt2.c) calls aw_crt_close(), which closes the HANDLE when one is attached, so the
 * descriptor is closed exactly once. fds 0..2 map to the std handles of GetStdHandle.
 * Streams stay binary: _setmode only records the mode a program asked for. */
#include "aw.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

extern HANDLE aw_std_handle(int which);
extern aw_object *aw_object_new(int type);
extern void aw_obj_set_fd(aw_object *o, int fd);
extern int *aw_obj_console(aw_object *o);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
extern int *AWCDECL __aw_msvcrt___doserrno(void);
extern int AWCDECL __aw_msvcrt__open(const char *path, int oflag, int pmode);
extern int AWCDECL __aw_msvcrt__wopen(const WCHAR *path, int oflag, int pmode);
extern int AWCDECL __aw_msvcrt__stat64(const char *path, void *out);
extern int AWCDECL __aw_msvcrt__wstat64(const WCHAR *path, void *out);
extern int AWCDECL __aw_msvcrt__fstat64(int fd, void *out);
extern int __aw_msvcrt__fmode;
extern int AWCDECL __aw_msvcrt__getch(void);

#define MAXFD 8192
static HANDLE fd_handle[MAXFD];
static unsigned fd_mode[MAXFD];
static pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER;

#define O_TEXT_ 0x4000
#define O_BINARY_ 0x8000
#define O_WTEXT_ 0x10000
#define O_U16TEXT_ 0x20000
#define O_U8TEXT_ 0x40000

/* ---- msvcrt.dll's low-level io table ---------------------------------------------------------
 * The old CRT's headers expose its descriptor table: __pioinfo[fd >> 5] points at 32 ioinfo
 * structures (0x58 bytes on x64) and _osfile(fd) / _pioinfo(fd) read them directly. The table here
 * mirrors the runtime's descriptors for fds below 2048: osfile has FOPEN (and FTEXT / FDEV / FPIPE
 * where known) for an open descriptor, osfhnd the kernel32 HANDLE once _get_osfhandle or
 * _open_osfhandle has bound one (-1 before that, as for a closed descriptor). Blocks beyond the
 * first are allocated when a descriptor in them is first opened; every other slot is NULL, as in the
 * old CRT. __badioinfo is the entry for a descriptor that is not open. */

typedef struct {
    intptr_t osfhnd;        /* 0x00 */
    unsigned char osfile;   /* 0x08 */
    char pipech;            /* 0x09 */
    int lockinitflag;       /* 0x0c */
    unsigned char lock[AW_X86 ? 24 : 40]; /* 0x10 CRITICAL_SECTION (x86: 0x0c) */
    char textmode;          /* 0x38 */
    char pipech2[2];        /* 0x39 */
    LONGLONG startpos;      /* 0x40 */
    int utf8translations;   /* 0x48 */
    char dbcsBuffer;        /* 0x4c */
    int dbcsBufferUsed;     /* 0x50 */
} aw_ioinfo;
_Static_assert(sizeof(aw_ioinfo) == (AW_X86 ? 0x40 : 0x58), "msvcrt ioinfo size");
typedef aw_ioinfo *aw_pioinfo_tab[64];
typedef aw_ioinfo aw_badioinfo_arr[32];

#define IOI_FOPEN 0x01
#define IOI_FPIPE 0x08
#define IOI_FDEV 0x40
#define IOI_FTEXT 0x80

static aw_ioinfo ioinfo_block0[32];
APIDATA(msvcrt, aw_pioinfo_tab, __pioinfo);
APIDATA(msvcrt, aw_badioinfo_arr, __badioinfo);

static void ioinfo_reset(aw_ioinfo *e)
{
    memset(e, 0, sizeof *e);
    e->osfhnd = -1;
    e->pipech = 10;
    e->textmode = 0;
}

/* fd opened (osfile != 0) or closed (osfile == 0); h is the bound HANDLE or NULL when none yet */
static void ioinfo_update(int fd, HANDLE h, unsigned char osfile)
{
    if (fd < 0 || fd >= 64 * 32)
        return;
    aw_ioinfo **slot = &__aw_msvcrt___pioinfo[fd >> 5];
    if (!*slot) {
        if (!osfile)
            return;
        *slot = malloc(32 * sizeof(aw_ioinfo));
        if (!*slot)
            return;
        for (int i = 0; i < 32; i++)
            ioinfo_reset(*slot + i);
    }
    aw_ioinfo *e = *slot + (fd & 31);
    if (!osfile) {
        ioinfo_reset(e);
        return;
    }
    e->osfile = osfile;
    if (h)
        e->osfhnd = (intptr_t)h;
}

__attribute__((constructor)) static void ioinfo_init(void)
{
    for (int i = 0; i < 32; i++) {
        ioinfo_reset(&ioinfo_block0[i]);
        ioinfo_reset(&__aw_msvcrt___badioinfo[i]);
    }
    __aw_msvcrt___pioinfo[0] = ioinfo_block0;
    for (int fd = 0; fd < 3; fd++)
        ioinfo_block0[fd].osfile = (unsigned char)(IOI_FOPEN | (isatty(fd) ? IOI_FDEV : 0));
}

static void set_doserr(void)
{
    *__aw_msvcrt___doserrno() = (int)aw_errno_to_win(errno);
}

static int fd_ok(int fd)
{
    if (fd < 0 || fcntl(fd, F_GETFD) < 0) {
        errno = EBADF;
        return 0;
    }
    return 1;
}

/* ---- hooks called by msvcrt2.c ------------------------------------------------ */

/* _open/_wopen succeeded: remember the text/binary request */
void aw_crt_note_open(int fd, int oflag)
{
    if (fd < 0 || fd >= MAXFD)
        return;
    unsigned m = oflag & (O_TEXT_ | O_BINARY_ | O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_);
    pthread_mutex_lock(&fd_lock);
    fd_mode[fd] = m;
    fd_handle[fd] = NULL;
    ioinfo_update(fd, NULL, (unsigned char)(IOI_FOPEN | ((m & O_BINARY_) || !(m & O_TEXT_) ? 0 : IOI_FTEXT)));
    pthread_mutex_unlock(&fd_lock);
}

/* _close(fd): when a HANDLE is attached it is released (which closes the fd). Returns -2 when the
 * caller must close(fd) itself, otherwise the result of the close (0 or -1). */
int aw_crt_close(int fd)
{
    HANDLE h = NULL;
    if (fd >= 0 && fd < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        h = fd_handle[fd];
        fd_handle[fd] = NULL;
        fd_mode[fd] = 0;
        ioinfo_update(fd, NULL, 0);
        pthread_mutex_unlock(&fd_lock);
    }
    if (h && aw_handle_fd(h) == fd) {
        if (!fd_ok(fd)) {
            set_doserr();
            return -1;
        }
        return __aw_kernel32_CloseHandle(h) ? 0 : -1;
    }
    return -2;
}

/* ---- fd <-> HANDLE ---------------------------------------------------------------- */

API(msvcrt, intptr_t, _get_osfhandle, (int fd))
{
    if (!fd_ok(fd)) {
        set_doserr();
        return -1;
    }
    if (fd < 3) {
        HANDLE h = aw_std_handle(fd);
        if (h && aw_handle_fd(h) == fd) {
            ioinfo_update(fd, h, (unsigned char)(IOI_FOPEN | (isatty(fd) ? IOI_FDEV : 0)));
            return (intptr_t)h;
        }
    }
    pthread_mutex_lock(&fd_lock);
    HANDLE h = fd < MAXFD ? fd_handle[fd] : NULL;
    if (h && aw_handle_fd(h) == fd) {
        pthread_mutex_unlock(&fd_lock);
        return (intptr_t)h;
    }
    aw_object *o = aw_object_new(H_FILE);
    if (!o) {
        pthread_mutex_unlock(&fd_lock);
        errno = ENOMEM;
        return -1;
    }
    aw_obj_set_fd(o, fd);
    *aw_obj_console(o) = isatty(fd) ? (fd == 0 ? 2 : 1) : 0; /* 2: console input buffer */
    h = aw_handle_alloc(H_FILE, o);
    if (!h) {
        free(o);
        pthread_mutex_unlock(&fd_lock);
        errno = EMFILE;
        return -1;
    }
    if (fd < MAXFD)
        fd_handle[fd] = h;
    if (fd < 2048)
        ioinfo_update(fd, h, (unsigned char)(IOI_FOPEN | (isatty(fd) ? IOI_FDEV : 0)));
    pthread_mutex_unlock(&fd_lock);
    return (intptr_t)h;
}

API(msvcrt, int, _open_osfhandle, (intptr_t handle, int flags))
{
    int fd = aw_handle_fd((HANDLE)handle);
    if (fd < 0) {
        errno = EBADF;
        set_doserr();
        return -1;
    }
    if (fd >= 3 && fd < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        fd_handle[fd] = (HANDLE)handle;
        fd_mode[fd] = (unsigned)flags & (O_TEXT_ | O_BINARY_ | O_WTEXT_ | O_U16TEXT_ | O_U8TEXT_);
        ioinfo_update(fd, (HANDLE)handle,
                      (unsigned char)(IOI_FOPEN | ((flags & O_TEXT_) ? IOI_FTEXT : 0) | (isatty(fd) ? IOI_FDEV : 0)));
        pthread_mutex_unlock(&fd_lock);
    }
    return fd;
}

API(msvcrt, int, _dup, (int fd))
{
    if (!fd_ok(fd)) {
        set_doserr();
        return -1;
    }
    int n = dup(fd);
    if (n < 0) {
        set_doserr();
        return -1;
    }
    if (fd < MAXFD && n < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        fd_mode[n] = fd_mode[fd];
        fd_handle[n] = NULL;
        pthread_mutex_unlock(&fd_lock);
    }
    return n;
}

/* Windows _dup2 returns 0 on success (not the new descriptor). */
API(msvcrt, int, _dup2, (int fd1, int fd2))
{
    if (!fd_ok(fd1) || fd2 < 0) {
        errno = EBADF;
        set_doserr();
        return -1;
    }
    if (fd1 == fd2)
        return 0;
    HANDLE h = NULL;
    if (fd2 >= 3 && fd2 < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        h = fd_handle[fd2];
        fd_handle[fd2] = NULL;
        pthread_mutex_unlock(&fd_lock);
    }
    if (h && aw_handle_fd(h) == fd2) {
        /* the descriptor is about to be replaced: drop the handle without closing the new fd */
        aw_obj_set_fd(aw_handle_object(h), -1);
        __aw_kernel32_CloseHandle(h);
    }
    if (dup2(fd1, fd2) < 0) {
        set_doserr();
        return -1;
    }
    if (fd1 < MAXFD && fd2 < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        fd_mode[fd2] = fd_mode[fd1];
        pthread_mutex_unlock(&fd_lock);
    }
    return 0;
}

API(msvcrt, int, _setmode, (int fd, int mode))
{
    if (!fd_ok(fd)) {
        set_doserr();
        return -1;
    }
    if (mode != O_TEXT_ && mode != O_BINARY_ && mode != O_WTEXT_ && mode != O_U16TEXT_ && mode != O_U8TEXT_) {
        errno = EINVAL;
        return -1;
    }
    unsigned old = 0;
    if (fd < MAXFD) {
        pthread_mutex_lock(&fd_lock);
        old = fd_mode[fd];
        fd_mode[fd] = (unsigned)mode;
        pthread_mutex_unlock(&fd_lock);
    }
    if (!old)
        old = (__aw_msvcrt__fmode & O_BINARY_) ? O_BINARY_ : O_TEXT_;
    return (int)old;
}

API(msvcrt, int, _isatty, (int fd))
{
    if (!fd_ok(fd))
        return 0;
    return isatty(fd) ? 1 : 0;
}

API(msvcrt, int32_t, _lseek, (int fd, int32_t off, int whence))
{
    off_t r = lseek(fd, (off_t)off, whence);
    if (r < 0) {
        set_doserr();
        return -1;
    }
    if (r > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int32_t)r;
}

API(msvcrt, int32_t, _tell, (int fd))
{
    return __aw_msvcrt__lseek(fd, 0, SEEK_CUR);
}

API(msvcrt, int64_t, _telli64, (int fd))
{
    off_t r = lseek(fd, 0, SEEK_CUR);
    if (r < 0)
        set_doserr();
    return r;
}

API(msvcrt, int32_t, _filelength, (int fd))
{
    struct stat st;
    if (fstat(fd, &st)) {
        set_doserr();
        return -1;
    }
    if (st.st_size > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int32_t)st.st_size;
}

/* returns errno (the secure-CRT convention) and sets errno */
API(msvcrt, int, _chsize_s, (int fd, int64_t size))
{
    if (!fd_ok(fd) || size < 0) {
        if (size < 0)
            errno = EINVAL;
        set_doserr();
        return errno;
    }
    if (ftruncate(fd, (off_t)size)) {
        set_doserr();
        return errno;
    }
    return 0;
}

API(msvcrt, int, _chsize, (int fd, int32_t size))
{
    return __aw_msvcrt__chsize_s(fd, size) ? -1 : 0;
}

API(msvcrt, int, _commit, (int fd))
{
    if (!fd_ok(fd)) {
        set_doserr();
        return -1;
    }
    if (fsync(fd) && errno != EINVAL && errno != EROFS) { /* terminals and pipes cannot be synced */
        set_doserr();
        return -1;
    }
    return 0;
}

/* _locking(fd, mode, nbytes): byte-range lock from the current position. 0 = unlock, 1 = lock (wait),
 * 2 = non-blocking lock, 3 / 4 = the read-lock variants. */
API(msvcrt, int, _locking, (int fd, int mode, int32_t nbytes))
{
    if (!fd_ok(fd)) {
        set_doserr();
        return -1;
    }
    if (mode < 0 || mode > 4 || nbytes < 0) {
        errno = EINVAL;
        return -1;
    }
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_whence = SEEK_CUR;
    fl.l_start = 0;
    fl.l_len = nbytes;
    fl.l_type = mode == 0 ? F_UNLCK : (mode == 3 || mode == 4) ? F_RDLCK : F_WRLCK;
    int cmd = (mode == 1 || mode == 3) ? F_SETLKW : F_SETLK;
    if (fcntl(fd, cmd, &fl)) {
        if (errno == EAGAIN)
            errno = EACCES;
        set_doserr();
        return -1;
    }
    return 0;
}

/* ---- opening ------------------------------------------------------------------------ */

API(msvcrt, int, _sopen, (const char *path, int oflag, int shflag, int pmode))
{
    (void)shflag;
    return __aw_msvcrt__open(path, oflag, (oflag & 0x100) ? pmode : 0);
}

API(msvcrt, int, _wsopen, (const WCHAR *path, int oflag, int shflag, int pmode))
{
    (void)shflag;
    return __aw_msvcrt__wopen(path, oflag, (oflag & 0x100) ? pmode : 0);
}

API(msvcrt, int, _sopen_s, (int *pfh, const char *path, int oflag, int shflag, int pmode))
{
    if (!pfh) {
        errno = EINVAL;
        return EINVAL;
    }
    *pfh = -1;
    int fd = __aw_msvcrt__sopen(path, oflag, shflag, pmode);
    if (fd < 0)
        return errno;
    *pfh = fd;
    return 0;
}

API(msvcrt, int, _wsopen_s, (int *pfh, const WCHAR *path, int oflag, int shflag, int pmode))
{
    if (!pfh) {
        errno = EINVAL;
        return EINVAL;
    }
    *pfh = -1;
    int fd = __aw_msvcrt__wsopen(path, oflag, shflag, pmode);
    if (fd < 0)
        return errno;
    *pfh = fd;
    return 0;
}

/* ---- paths and permissions ------------------------------------------------------------ */

static int do_access(char *u, int mode)
{
    if (!u || (mode & ~6)) {
        free(u);
        errno = EINVAL;
        return -1;
    }
    int m = F_OK;
    if (mode & 2)
        m |= W_OK;
    if (mode & 4)
        m |= R_OK;
    int r = access(u, m);
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _access, (const char *path, int mode))
{
    return do_access(path ? aw_unix_path(path) : NULL, mode);
}

/* _S_IWRITE (0x80) makes the file writable, otherwise it is made read-only. */
static int do_chmod(char *u, int mode)
{
    struct stat st;
    int r = -1;
    if (!u) {
        errno = EINVAL;
    } else if (!stat(u, &st)) {
        mode_t m = st.st_mode & 07777;
        if (mode & 0x80)
            m |= S_IWUSR;
        else
            m &= (mode_t)~(S_IWUSR | S_IWGRP | S_IWOTH);
        r = chmod(u, m);
    }
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _chmod, (const char *path, int mode))
{
    return do_chmod(path ? aw_unix_path(path) : NULL, mode);
}

API(msvcrt, int, _wchmod, (const WCHAR *path, int mode))
{
    return do_chmod(path ? aw_unix_pathW(path) : NULL, mode);
}

/* the mask is kept in Windows bits (_S_IREAD 0x100, _S_IWRITE 0x80) */
API(msvcrt, int, _umask, (int mask))
{
    static int cur;
    int old = cur;
    cur = mask & 0x180;
    mode_t um = 0;
    if (cur & 0x80)
        um |= 0222;
    if (cur & 0x100)
        um |= 0444;
    umask(um);
    return old;
}

API(msvcrt, int, _umask_s, (int mask, int *old))
{
    if (!old) {
        errno = EINVAL;
        return EINVAL;
    }
    *old = __aw_msvcrt__umask(mask);
    return 0;
}

static int do_rmdir(char *u)
{
    int r = -1;
    if (u)
        r = rmdir(u);
    else
        errno = EINVAL;
    free(u);
    if (r)
        set_doserr();
    return r;
}

API(msvcrt, int, _rmdir, (const char *path))
{
    return do_rmdir(path ? aw_unix_path(path) : NULL);
}

API(msvcrt, int, _wrmdir, (const WCHAR *path))
{
    return do_rmdir(path ? aw_unix_pathW(path) : NULL);
}

API(msvcrt, int, _mkdir, (const char *path))
{
    char *u = path ? aw_unix_path(path) : NULL;
    int r = u ? mkdir(u, 0777) : (errno = EINVAL, -1);
    free(u);
    if (r)
        set_doserr();
    return r;
}

/* ---- stat with a 32-bit size ----------------------------------------------------------- */

struct win_stat64 { /* struct _stat64, see msvcrt2.c */
    uint32_t st_dev;
    uint16_t st_ino;
    uint16_t st_mode;
    int16_t st_nlink, st_uid, st_gid;
    int16_t pad;
    uint32_t st_rdev;
    uint32_t pad2;
    int64_t st_size, w_atime, w_mtime, w_ctime;
};

struct win_stat64i32 { /* struct _stat64i32 */
    uint32_t st_dev;
    uint16_t st_ino;
    uint16_t st_mode;
    int16_t st_nlink, st_uid, st_gid;
    int16_t pad;
    uint32_t st_rdev;
    int32_t st_size;
    int64_t w_atime, w_mtime, w_ctime;
};
_Static_assert(sizeof(struct win_stat64i32) == 48, "struct _stat64i32");
_Static_assert(offsetof(struct win_stat64i32, w_atime) == 24, "struct _stat64i32");

static int narrow_stat(const struct win_stat64 *s, struct win_stat64i32 *o)
{
    if (s->st_size > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    o->st_dev = s->st_dev;
    o->st_ino = s->st_ino;
    o->st_mode = s->st_mode;
    o->st_nlink = s->st_nlink;
    o->st_uid = s->st_uid;
    o->st_gid = s->st_gid;
    o->pad = 0;
    o->st_rdev = s->st_rdev;
    o->st_size = (int32_t)s->st_size;
    o->w_atime = s->w_atime;
    o->w_mtime = s->w_mtime;
    o->w_ctime = s->w_ctime;
    return 0;
}

API(msvcrt, int, _stat64i32, (const char *path, struct win_stat64i32 *out))
{
    struct win_stat64 s;
    if (!out || __aw_msvcrt__stat64(path, &s))
        return -1;
    if (narrow_stat(&s, out)) {
        set_doserr();
        return -1;
    }
    return 0;
}

API(msvcrt, int, _wstat64i32, (const WCHAR *path, struct win_stat64i32 *out))
{
    struct win_stat64 s;
    if (!out || __aw_msvcrt__wstat64(path, &s))
        return -1;
    if (narrow_stat(&s, out)) {
        set_doserr();
        return -1;
    }
    return 0;
}

/* struct _stat32i64: 32-bit dev/ino and times, 64-bit size (the x64 spelling of _stati64) */
struct win_stat32i64 {
    uint32_t st_dev;
    uint16_t st_ino;
    uint16_t st_mode;
    int16_t st_nlink, st_uid, st_gid;
    int16_t pad;
    uint32_t st_rdev;
    uint32_t pad2;
    LONGLONG st_size;
    int32_t w_atime, w_mtime, w_ctime;
};
_Static_assert(sizeof(struct win_stat32i64) == 48, "struct _stat32i64");
_Static_assert(offsetof(struct win_stat32i64, st_size) == 24, "struct _stat32i64 size");

API(msvcrt, int, _wstat32i64, (const WCHAR *path, struct win_stat32i64 *out))
{
    struct win_stat64 s;
    if (!out || __aw_msvcrt__wstat64(path, &s))
        return -1;
    out->st_dev = s.st_dev;
    out->st_ino = s.st_ino;
    out->st_mode = s.st_mode;
    out->st_nlink = s.st_nlink;
    out->st_uid = s.st_uid;
    out->st_gid = s.st_gid;
    out->pad = out->pad2 = 0;
    out->st_rdev = s.st_rdev;
    out->st_size = s.st_size;
    out->w_atime = (int32_t)s.w_atime;
    out->w_mtime = (int32_t)s.w_mtime;
    out->w_ctime = (int32_t)s.w_ctime;
    return 0;
}

API(msvcrt, int, _fstat64i32, (int fd, struct win_stat64i32 *out))
{
    struct win_stat64 s;
    if (!out || __aw_msvcrt__fstat64(fd, &s))
        return -1;
    if (narrow_stat(&s, out)) {
        set_doserr();
        return -1;
    }
    return 0;
}

/* ---- conio: the console is the controlling terminal on fd 0 / fd 1 ---------------------- */

static int pushback = -1; /* _ungetch / _ungetwch: one character */
static pthread_mutex_t con_lock = PTHREAD_MUTEX_INITIALIZER;

/* used by _getch in msvcrt2.c; -1 when nothing is pushed back */
int aw_conio_pop(void)
{
    pthread_mutex_lock(&con_lock);
    int c = pushback;
    pushback = -1;
    pthread_mutex_unlock(&con_lock);
    return c;
}

static int console_write(const char *s, size_t n)
{
    fflush(stdout);
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(1, s + done, n - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)w;
    }
    return 0;
}

API(msvcrt, int, _kbhit, (void))
{
    if (pushback >= 0)
        return 1;
    struct pollfd p = {.fd = 0, .events = POLLIN};
    return poll(&p, 1, 0) > 0 && (p.revents & POLLIN) ? 1 : 0;
}

API(msvcrt, int, _putch, (int c))
{
    char b = (char)c;
    return console_write(&b, 1) ? -1 : (int)(unsigned char)b;
}

static unsigned pending_hi;

API(msvcrt, unsigned, _putwch, (unsigned wc))
{
    WCHAR u[2] = {(WCHAR)wc, 0};
    int n = 1;
    if (pending_hi) {
        u[1] = u[0];
        u[0] = (WCHAR)pending_hi;
        n = 2;
        pending_hi = 0;
    } else if (u[0] >= 0xd800 && u[0] < 0xdc00) {
        pending_hi = u[0];
        return wc;
    }
    char b[8];
    int k = aw_w2u_buf(u, n, b, (int)sizeof b);
    return console_write(b, (size_t)k) ? 0xffff : wc;
}

API(msvcrt, int, _getche, (void))
{
    int c = __aw_msvcrt__getch();
    if (c >= 0) {
        char b = (char)c;
        console_write(&b, 1);
    }
    return c;
}

API(msvcrt, int, _ungetch, (int c))
{
    if (c == -1)
        return -1;
    pthread_mutex_lock(&con_lock);
    int ok = pushback < 0;
    if (ok)
        pushback = c & 0xff;
    pthread_mutex_unlock(&con_lock);
    return ok ? c : -1;
}

API(msvcrt, unsigned, _ungetwch, (unsigned wc))
{
    if (wc == 0xffff)
        return 0xffff;
    pthread_mutex_lock(&con_lock);
    int ok = pushback < 0;
    if (ok)
        pushback = (int)(wc & 0xffff);
    pthread_mutex_unlock(&con_lock);
    return ok ? wc : 0xffff;
}

static unsigned pending_lo;

/* reads one UTF-16 unit, decoding UTF-8 from the terminal */
static unsigned getw_raw(void)
{
    if (pending_lo) {
        unsigned u = pending_lo;
        pending_lo = 0;
        return u;
    }
    int c = __aw_msvcrt__getch();
    if (c < 0)
        return 0xffff;
    if (c < 0x80)
        return (unsigned)c;
    int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    uint32_t cp = (uint32_t)c & (0x3f >> extra);
    for (int i = 0; i < extra; i++) {
        int d = __aw_msvcrt__getch();
        if (d < 0)
            return 0xffff;
        cp = (cp << 6) | ((uint32_t)d & 0x3f);
    }
    if (cp >= 0x10000) {
        cp -= 0x10000;
        pending_lo = 0xdc00 | (cp & 0x3ff);
        return 0xd800 | (cp >> 10);
    }
    return cp;
}

API(msvcrt, unsigned, _getwch, (void))
{
    pthread_mutex_lock(&con_lock);
    int pb = pushback;
    pushback = -1;
    pthread_mutex_unlock(&con_lock);
    if (pb >= 0)
        return (unsigned)pb;
    return getw_raw();
}

API(msvcrt, unsigned, _getwche, (void))
{
    unsigned u = __aw_msvcrt__getwch();
    if (u != 0xffff)
        __aw_msvcrt__putwch(u);
    return u;
}
