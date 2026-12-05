/* anywin runtime - SuperTuxKart bring-up, kernel-side imports (worker B).
 *
 * File and directory calls that the game and its libraries use (SDL2, sqlite3, curl, mbedtls):
 * attributes, sizes, times, byte-range locks, file-mapping helpers; shell folders; system
 * information and version queries; debug/console/heap helpers; a few ole32 / RPCRT4 / VERSION
 * entry points.  Everything goes through the runtime's handle table (aw_handle_fd) and the
 * Windows <-> Linux path mapping (aw_unix_path); Win32 error codes follow the documented ones.
 * Known limits are noted where they apply (e.g. locks are advisory, not mandatory). */
#include "aw.h"
#include "k32.h"
#include "modules.h"
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/random.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#define ERR_FILE_NOT_FOUND 2
#define ERR_PATH_NOT_FOUND 3
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_SUPPORTED 50
#define ERR_INVALID_FUNCTION 1
#define ERR_NEGATIVE_SEEK 131
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_LOCK_VIOLATION 33
#define ERR_DIRECTORY 267
#define ERR_POSSIBLE_DEADLOCK 1131
#define ERR_OLD_WIN_VERSION 1150
#define ERR_RESOURCE_DATA_NOT_FOUND 1812
#define ERR_RESOURCE_TYPE_NOT_FOUND 1813

#define FILE_ATTRIBUTE_READONLY 0x1
#define FILE_ATTRIBUTE_HIDDEN 0x2
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define INVALID_FILE_SIZE 0xFFFFFFFFu
#define INVALID_SET_FILE_POINTER 0xFFFFFFFFu

#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_FAIL ((HRESULT)0x80004005)

#define FT_EPOCH_SECS 11644473600ull

/* implemented elsewhere in the runtime */
DWORD WINAPI __aw_kernel32_GetFullPathNameW(const WCHAR *name, DWORD len, WCHAR *buf, WCHAR **filepart);
BOOL WINAPI __aw_kernel32_MoveFileExW(const WCHAR *from, const WCHAR *to, DWORD flags);
HANDLE WINAPI __aw_kernel32_CreateFileMappingA(HANDLE file, void *sa, DWORD protect, DWORD hi, DWORD lo,
                                               const char *name);
int WINAPI __aw_kernel32_CompareStringW(DWORD lcid, DWORD flags, const WCHAR *s1, int n1, const WCHAR *s2, int n2);
BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
void WINAPI __aw_kernel32_RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args);
void WINAPI __aw_oleaut32_SysFreeString(WCHAR *bstr);
int aw_view_extent(const void *addr, size_t *len);             /* file.c */
HANDLE aw_named_mapping_create(uint64_t size, const WCHAR *name); /* k32_fs.c */
int aw_seh_add_function_table(const void *table, uint32_t count, uint64_t base);   /* seh.c */
int aw_seh_delete_function_table(const void *table);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

/* errno of a path operation -> Win32 code; a missing parent directory is PATH_NOT_FOUND */
static DWORD path_err(const char *upath, int e)
{
    if (e == ENOENT && upath) {
        char *d = strdup(upath);
        char *sl = d ? strrchr(d, '/') : NULL;
        DWORD r = ERR_FILE_NOT_FOUND;
        if (sl && sl != d) {
            struct stat st;
            *sl = 0;
            if (stat(d, &st) != 0 || !S_ISDIR(st.st_mode))
                r = ERR_PATH_NOT_FOUND;
        }
        free(d);
        return r;
    }
    if (e == ENOTDIR)
        return ERR_PATH_NOT_FOUND;
    return aw_errno_to_win(e);
}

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

/* same rules as file.c (directory / read-only / dot-file hidden) */
static DWORD attrs_of(const struct stat *st, const char *upath)
{
    DWORD a = 0;
    if (S_ISDIR(st->st_mode))
        a |= FILE_ATTRIBUTE_DIRECTORY;
    if (!(st->st_mode & S_IWUSR))
        a |= FILE_ATTRIBUTE_READONLY;
    const char *name = upath ? strrchr(upath, '/') : NULL;
    name = name ? name + 1 : upath;
    if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, ".."))
        a |= FILE_ATTRIBUTE_HIDDEN;
    return a ? a : FILE_ATTRIBUTE_NORMAL;
}

/* ===================================================================== */
/* files and directories                                                  */
/* ===================================================================== */
API(kernel32, BOOL, AreFileApisANSI, (void)) { return TRUE; }

API(kernel32, BOOL, CreateDirectoryW, (const WCHAR *name, void *sa))
{
    (void)sa;
    if (!name || !*name)
        return fail(ERR_PATH_NOT_FOUND), FALSE;
    char *u = aw_unix_pathW(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int r = mkdir(u, 0777), e = errno;
    DWORD err = r ? path_err(u, e) : 0;
    free(u);
    if (r)
        return fail(err), FALSE;
    return TRUE;
}

API(kernel32, BOOL, RemoveDirectoryW, (const WCHAR *name))
{
    if (!name || !*name)
        return fail(ERR_PATH_NOT_FOUND), FALSE;
    char *u = aw_unix_pathW(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int r = rmdir(u), e = errno;
    DWORD err = 0;
    if (r)
        err = e == ENOTDIR ? ERR_DIRECTORY : path_err(u, e);
    free(u);
    if (r)
        return fail(err), FALSE;
    return TRUE;
}

API(kernel32, BOOL, RemoveDirectoryA, (const char *name))
{
    if (!name || !*name)
        return fail(ERR_PATH_NOT_FOUND), FALSE;
    WCHAR *w = aw_u2w(name, -1);
    if (!w)
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    BOOL r = __aw_kernel32_RemoveDirectoryW(w);
    free(w);
    return r;
}

API(kernel32, BOOL, DeleteFileW, (const WCHAR *name))
{
    if (!name)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *u = aw_unix_pathW(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct stat st;
    if (lstat(u, &st) == 0 && S_ISDIR(st.st_mode)) {
        free(u);
        return fail(ERR_ACCESS_DENIED), FALSE;
    }
    int r = unlink(u), e = errno;
    DWORD err = r ? path_err(u, e) : 0;
    free(u);
    if (r)
        return fail(err), FALSE;
    return TRUE;
}

static DWORD attributes_of_path(const char *u, struct stat *stp)
{
    struct stat st;
    if (stat(u, &st) != 0 && lstat(u, &st) != 0) /* a dangling link is still an entry */
        return fail(path_err(u, errno)), INVALID_FILE_ATTRIBUTES;
    if (stp)
        *stp = st;
    return attrs_of(&st, u);
}

API(kernel32, DWORD, GetFileAttributesW, (const WCHAR *name))
{
    if (!name)
        return fail(ERR_INVALID_PARAMETER), INVALID_FILE_ATTRIBUTES;
    char *u = aw_unix_pathW(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), INVALID_FILE_ATTRIBUTES;
    DWORD a = attributes_of_path(u, NULL);
    free(u);
    return a;
}

API(kernel32, DWORD, GetFileAttributesA, (const char *name))
{
    if (!name)
        return fail(ERR_INVALID_PARAMETER), INVALID_FILE_ATTRIBUTES;
    char *u = aw_unix_path(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), INVALID_FILE_ATTRIBUTES;
    DWORD a = attributes_of_path(u, NULL);
    free(u);
    return a;
}

/* WIN32_FILE_ATTRIBUTE_DATA */
struct file_attr_data {
    DWORD attrs;
    FILETIME ctime, atime, mtime;
    DWORD size_hi, size_lo;
};

API(kernel32, BOOL, GetFileAttributesExW, (const WCHAR *name, DWORD level, void *out))
{
    if (!name || !out || level != 0) /* GetFileExInfoStandard */
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *u = aw_unix_pathW(name);
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct stat st;
    DWORD a = attributes_of_path(u, &st);
    free(u);
    if (a == INVALID_FILE_ATTRIBUTES)
        return FALSE;
    struct file_attr_data *d = out;
    memset(d, 0, sizeof *d);
    d->attrs = a;
    put_ft(&d->ctime, st.st_ctim);
    put_ft(&d->atime, st.st_atim);
    put_ft(&d->mtime, st.st_mtim);
    uint64_t sz = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
    d->size_hi = (DWORD)(sz >> 32);
    d->size_lo = (DWORD)sz;
    return TRUE;
}

API(kernel32, DWORD, GetFileSize, (HANDLE h, DWORD *hi))
{
    int fd = aw_handle_fd(h);
    struct stat st;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), INVALID_FILE_SIZE;
    if (fstat(fd, &st) != 0)
        return fail(aw_errno_to_win(errno)), INVALID_FILE_SIZE;
    uint64_t sz = S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0;
    if (hi)
        *hi = (DWORD)(sz >> 32);
    aw_set_last_error(0); /* a low part of 0xFFFFFFFF is a valid size: callers check GetLastError */
    return (DWORD)sz;
}

API(kernel32, BOOL, GetFileTime, (HANDLE h, FILETIME *c, FILETIME *a, FILETIME *w))
{
    int fd = aw_handle_fd(h);
    struct stat st;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (fstat(fd, &st) != 0)
        return fail(aw_errno_to_win(errno)), FALSE;
    if (c)
        put_ft(c, st.st_ctim);
    if (a)
        put_ft(a, st.st_atim);
    if (w)
        put_ft(w, st.st_mtim);
    return TRUE;
}

/* 32-bit seek: the distance is 64 bits wide when lpDistanceToMoveHigh is given, else the sign-extended low part */
API(kernel32, DWORD, SetFilePointer, (HANDLE h, LONG lo, LONG *hi, DWORD method))
{
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), INVALID_SET_FILE_POINTER;
    int whence = method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : method == 2 ? SEEK_END : -1;
    if (whence < 0)
        return fail(ERR_INVALID_PARAMETER), INVALID_SET_FILE_POINTER;
    int64_t dist = hi ? (int64_t)(((uint64_t)(uint32_t)*hi << 32) | (uint32_t)lo) : (int64_t)lo;
    off_t r = lseek(fd, (off_t)dist, whence);
    if (r < 0) {
        int e = errno;
        return fail(e == EINVAL ? ERR_NEGATIVE_SEEK : e == ESPIPE ? ERR_INVALID_FUNCTION : aw_errno_to_win(e)),
               INVALID_SET_FILE_POINTER;
    }
    if (hi)
        *hi = (LONG)((uint64_t)r >> 32);
    aw_set_last_error(0);
    return (DWORD)r;
}

/* narrow strings are UTF-8 in this runtime, like the other *A file calls */
API(kernel32, DWORD, GetFullPathNameA, (const char *name, DWORD len, char *buf, char **filepart))
{
    if (!name || !*name)
        return fail(ERR_INVALID_PARAMETER);
    WCHAR *w = aw_u2w(name, -1);
    WCHAR wbuf[4096];
    DWORD n = __aw_kernel32_GetFullPathNameW(w, 4096, wbuf, NULL);
    free(w);
    if (!n || n >= 4096)
        return n ? fail(ERR_INSUFFICIENT_BUFFER) : 0;
    char *u = aw_w2u(wbuf, -1);
    if (!u)
        return fail(ERR_NOT_ENOUGH_MEMORY);
    DWORD need = (DWORD)strlen(u), ret;
    if (!buf || len <= need) {
        ret = need + 1;
    } else {
        memcpy(buf, u, need + 1);
        ret = need;
        if (filepart) {
            *filepart = NULL;
            for (DWORD i = 0; i < need; i++)
                if (buf[i] == '\\')
                    *filepart = buf + i + 1;
        }
    }
    free(u);
    return ret;
}

/* No 8.3 aliases exist on this file system: the (existing) long path is its own short path. */
API(kernel32, DWORD, GetShortPathNameW, (const WCHAR *name, WCHAR *buf, DWORD len))
{
    if (!name || !*name)
        return fail(ERR_INVALID_PARAMETER);
    char *u = aw_unix_pathW(name);
    struct stat st;
    if (!u)
        return fail(ERR_INVALID_PARAMETER);
    if (stat(u, &st) != 0) {
        DWORD e = path_err(u, errno);
        free(u);
        return fail(e);
    }
    free(u);
    DWORD n = (DWORD)aw_wcslen(name);
    if (!buf || len <= n)
        return n + 1;
    memcpy(buf, name, (n + 1) * sizeof(WCHAR));
    return n;
}

API(kernel32, BOOL, MoveFileExA, (const char *from, const char *to, DWORD flags))
{
    if (!from)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (!to) /* MOVEFILE_DELAY_UNTIL_REBOOT deletion: there is no reboot work list */
        return fail(ERR_NOT_SUPPORTED), FALSE;
    WCHAR *wf = aw_u2w(from, -1), *wt = aw_u2w(to, -1);
    BOOL ok = __aw_kernel32_MoveFileExW(wf, wt, flags);
    free(wf);
    free(wt);
    return ok;
}

/* free space of the file system that holds the root (NULL: the current directory) */
static BOOL disk_free_space(const char *u, int bare_root, DWORD *spc, DWORD *bps, DWORD *freec, DWORD *totalc)
{
    struct statvfs sv;
    if (statvfs(u, &sv) != 0) {
        /* a drive that is not backed by a directory yet (C:\ is created on demand) still exists
         * for Windows programs: report the file system under the home directory */
        const char *home = getenv("HOME");
        int e = errno;
        if (!(bare_root && e == ENOENT && statvfs(home && *home ? home : "/", &sv) == 0))
            return fail(path_err(u, e)), FALSE;
    }
    uint64_t cluster = 4096, frsize = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
    uint64_t freeb = (uint64_t)sv.f_bavail * frsize / cluster, totalb = (uint64_t)sv.f_blocks * frsize / cluster;
    if (spc)
        *spc = 8;
    if (bps)
        *bps = 512;
    if (freec)
        *freec = freeb > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)freeb;
    if (totalc)
        *totalc = totalb > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)totalb;
    return TRUE;
}

static int is_bare_root(const char *w)
{
    return w && w[0] && w[1] == ':' && (!w[2] || ((w[2] == '\\' || w[2] == '/') && !w[3]));
}

API(kernel32, BOOL, GetDiskFreeSpaceW, (const WCHAR *root, DWORD *spc, DWORD *bps, DWORD *freec, DWORD *totalc))
{
    char *w8 = root ? aw_w2u(root, -1) : NULL;
    char *u = root ? aw_unix_pathW(root) : strdup(".");
    BOOL ok = u ? disk_free_space(u, is_bare_root(w8), spc, bps, freec, totalc) : (fail(ERR_INVALID_PARAMETER), FALSE);
    free(w8);
    free(u);
    return ok;
}

API(kernel32, BOOL, GetDiskFreeSpaceA, (const char *root, DWORD *spc, DWORD *bps, DWORD *freec, DWORD *totalc))
{
    char *u = root ? aw_unix_path(root) : strdup(".");
    BOOL ok = u ? disk_free_space(u, is_bare_root(root), spc, bps, freec, totalc) : (fail(ERR_INVALID_PARAMETER), FALSE);
    free(u);
    return ok;
}

/* ---- file mappings ---------------------------------------------------- */
API(kernel32, HANDLE, CreateFileMappingW, (HANDLE file, void *sa, DWORD protect, DWORD hi, DWORD lo,
                                           const WCHAR *name))
{
    if (name && *name && file == INVALID_HANDLE_VALUE) /* page-file backed and named: shared (k32_fs.c) */
        return aw_named_mapping_create(((uint64_t)hi << 32) | lo, name);
    return __aw_kernel32_CreateFileMappingA(file, sa, protect, hi, lo, NULL);
}

API(kernel32, BOOL, FlushViewOfFile, (void *addr, SIZE_T bytes))
{
    if (!addr)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    size_t ext;
    if (!aw_view_extent(addr, &ext))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (!bytes || bytes > ext)
        bytes = ext;
    uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)addr & ~(pg - 1);
    if (msync((void *)start, bytes + ((uintptr_t)addr - start), MS_ASYNC) != 0)
        return fail(aw_errno_to_win(errno)), FALSE;
    return TRUE;
}

/* ---- handles ------------------------------------------------------------ */
/* Reads and writes complete before they return; the only I/O that can be pending is an overlapped
 * ReadDirectoryChangesW (k32_dirwatch.c). */
API(kernel32, BOOL, CancelIo, (HANDLE h))
{
    aw_object *o = aw_handle_object(h);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    aw_dirwatch_cancel(o, NULL);
    return TRUE;
}

/* No device in this runtime answers control codes. */
API(kernel32, BOOL, DeviceIoControl, (HANDLE h, DWORD code, void *in, DWORD insz, void *out, DWORD outsz,
                                      DWORD *returned, void *ov))
{
    (void)code;
    (void)in;
    (void)insz;
    (void)out;
    (void)outsz;
    (void)ov;
    if (returned)
        *returned = 0;
    if (!aw_handle_object(h))
        return fail(ERR_INVALID_HANDLE), FALSE;
    return fail(ERR_INVALID_FUNCTION), FALSE;
}

API(kernel32, BOOL, GetHandleInformation, (HANDLE h, DWORD *flags))
{
    if (!flags)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (h == (HANDLE)(intptr_t)-1 || h == (HANDLE)(intptr_t)-2) { /* pseudo handles */
        *flags = 0;
        return TRUE;
    }
    aw_object *o = aw_handle_object(h);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    *flags = *aw_obj_inherit(o) ? 1 : 0; /* HANDLE_FLAG_INHERIT */
    return TRUE;
}

/* ---- byte-range locks ---------------------------------------------------
 * Windows locks belong to the handle; an open file description is the Linux equivalent
 * (F_OFD_SETLK), so two handles of one process conflict, as sqlite's locking expects.
 * They are advisory: other handles can still read and write a locked range. */
#define LOCKFILE_FAIL_IMMEDIATELY 1
#define LOCKFILE_EXCLUSIVE_LOCK 2

static BOOL do_lock(HANDLE h, uint64_t off, uint64_t len, int type, int wait)
{
    int fd = aw_handle_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!len)
        return TRUE;
    if (off > (uint64_t)INT64_MAX)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (len > (uint64_t)INT64_MAX - off)
        len = (uint64_t)INT64_MAX - off;
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = (short)type;
    fl.l_whence = SEEK_SET;
    fl.l_start = (off_t)off;
    fl.l_len = (off_t)len;
    int r;
    do
        r = fcntl(fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, &fl);
    while (r < 0 && errno == EINTR);
    if (r < 0) {
        int e = errno;
        DWORD err = e == EAGAIN || e == EACCES ? ERR_LOCK_VIOLATION : e == EBADF ? ERR_ACCESS_DENIED
                  : e == EDEADLK ? ERR_POSSIBLE_DEADLOCK : e == ENOLCK ? ERR_NOT_ENOUGH_MEMORY
                  : e == EINVAL ? ERR_INVALID_PARAMETER : aw_errno_to_win(e);
        return fail(err), FALSE;
    }
    return TRUE;
}

static uint64_t u64(DWORD lo, DWORD hi) { return ((uint64_t)hi << 32) | lo; }

/* OVERLAPPED (AW_OV_*): Internal, InternalHigh, Offset, OffsetHigh, hEvent */
static uint64_t ov_offset(const void *ov) { return u64(AW_OV_OFFSET(ov), AW_OV_OFFSETHIGH(ov)); }

static void ov_done(void *ov)
{
    AW_OV_STATUS(ov) = 0;
    AW_OV_BYTES(ov) = 0;
    HANDLE ev = AW_OV_EVENT(ov);
    if (ev)
        __aw_kernel32_SetEvent((HANDLE)((uintptr_t)ev & ~(uintptr_t)1));
}

API(kernel32, BOOL, LockFile, (HANDLE h, DWORD offlo, DWORD offhi, DWORD lenlo, DWORD lenhi))
{
    return do_lock(h, u64(offlo, offhi), u64(lenlo, lenhi), F_WRLCK, 0);
}

API(kernel32, BOOL, LockFileEx, (HANDLE h, DWORD flags, DWORD reserved, DWORD lenlo, DWORD lenhi, void *ov))
{
    (void)reserved;
    if (!ov)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    BOOL ok = do_lock(h, ov_offset(ov), u64(lenlo, lenhi), (flags & LOCKFILE_EXCLUSIVE_LOCK) ? F_WRLCK : F_RDLCK,
                      !(flags & LOCKFILE_FAIL_IMMEDIATELY));
    if (ok)
        ov_done(ov); /* the lock is granted before the call returns */
    return ok;
}

API(kernel32, BOOL, UnlockFile, (HANDLE h, DWORD offlo, DWORD offhi, DWORD lenlo, DWORD lenhi))
{
    return do_lock(h, u64(offlo, offhi), u64(lenlo, lenhi), F_UNLCK, 0);
}

API(kernel32, BOOL, UnlockFileEx, (HANDLE h, DWORD reserved, DWORD lenlo, DWORD lenhi, void *ov))
{
    (void)reserved;
    if (!ov)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    return do_lock(h, ov_offset(ov), u64(lenlo, lenhi), F_UNLCK, 0);
}

/* ---- strings -------------------------------------------------------------- */
API(kernel32, int, CompareStringA, (DWORD lcid, DWORD flags, const char *s1, int n1, const char *s2, int n2))
{
    if (!s1 || !s2)
        return fail(ERR_INVALID_PARAMETER), 0;
    WCHAR *w1 = aw_u2w(s1, n1), *w2 = aw_u2w(s2, n2);
    int r = w1 && w2 ? __aw_kernel32_CompareStringW(lcid, flags, w1, (int)aw_wcslen(w1), w2, (int)aw_wcslen(w2)) : 0;
    free(w1);
    free(w2);
    return r;
}

/* ===================================================================== */
/* shell folders (CSIDL)                                                  */
/* ===================================================================== */
#define CSIDL_FLAG_CREATE 0x8000

static const struct csidl_entry {
    int csidl;
    const char *base; /* environment variable, or "C:" */
    const char *sub;
} csidl_tab[] = {
    {0x00, "USERPROFILE", "Desktop"},                 /* DESKTOP */
    {0x10, "USERPROFILE", "Desktop"},                 /* DESKTOPDIRECTORY */
    {0x02, "APPDATA", "Microsoft\\Windows\\Start Menu\\Programs"}, /* PROGRAMS */
    {0x05, "USERPROFILE", "Documents"},               /* PERSONAL */
    {0x06, "USERPROFILE", "Favorites"},
    {0x07, "APPDATA", "Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
    {0x08, "APPDATA", "Microsoft\\Windows\\Recent"},
    {0x0B, "APPDATA", "Microsoft\\Windows\\Start Menu"},
    {0x0D, "USERPROFILE", "Music"},
    {0x0E, "USERPROFILE", "Videos"},
    {0x19, "C:", "Users\\Public\\Desktop"},           /* COMMON_DESKTOPDIRECTORY */
    {0x1A, "APPDATA", NULL},
    {0x1C, "LOCALAPPDATA", NULL},
    {0x20, "LOCALAPPDATA", "Microsoft\\Windows\\INetCache"},
    {0x21, "LOCALAPPDATA", "Microsoft\\Windows\\INetCookies"},
    {0x23, "ProgramData", NULL},                      /* COMMON_APPDATA */
    {0x24, "C:", "Windows"},
    {0x25, "C:", "Windows\\System32"},
    {0x26, "C:", "Program Files"},
    {0x27, "USERPROFILE", "Pictures"},
    {0x28, "USERPROFILE", NULL},                      /* PROFILE */
    {0x2A, "C:", "Program Files (x86)"},
    {0x2E, "C:", "Users\\Public\\Documents"},
};

/* 1 found, 0 known but its base variable is unset, -1 unknown CSIDL */
static int csidl_path(int csidl, char *out, size_t cap)
{
    for (size_t i = 0; i < sizeof csidl_tab / sizeof *csidl_tab; i++) {
        if (csidl_tab[i].csidl != csidl)
            continue;
        const char *base = !strcmp(csidl_tab[i].base, "C:") ? "C:" : getenv(csidl_tab[i].base);
        if (!base || !*base)
            return 0;
        size_t bl = strlen(base);
        if (csidl_tab[i].sub)
            snprintf(out, cap, "%s%s%s", base, bl && base[bl - 1] == '\\' ? "" : "\\", csidl_tab[i].sub);
        else
            snprintf(out, cap, "%s", base);
        return 1;
    }
    return -1;
}

static void mkdir_p_unix(const char *path)
{
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    mkdir(buf, 0755);
}

static HRESULT folder_path_w(int csidl, int create, WCHAR *out)
{
    char win[4096];
    if (csidl & CSIDL_FLAG_CREATE)
        create = 1;
    csidl &= 0xFF;
    if (!out)
        return E_INVALIDARG;
    int known = csidl_path(csidl, win, sizeof win);
    if (known != 1)
        return known == 0 ? E_FAIL : E_INVALIDARG;
    if (strlen(win) >= MAX_PATH)
        return (HRESULT)0x8007007A; /* HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) */
    if (create) {
        char *u = aw_unix_path(win);
        mkdir_p_unix(u);
        free(u);
    }
    int n = aw_u2w_buf(win, -1, out, MAX_PATH - 1);
    out[n < 0 ? 0 : n] = 0;
    return 0;
}

API(shell32, HRESULT, SHGetFolderPathW, (HWND hwnd, int csidl, HANDLE token, DWORD flags, WCHAR *path))
{
    (void)hwnd;
    (void)token;
    (void)flags; /* SHGFP_TYPE_CURRENT / DEFAULT give the same folder here */
    return folder_path_w(csidl, 0, path);
}

API(shell32, BOOL, SHGetSpecialFolderPathW, (HWND hwnd, WCHAR *path, int csidl, BOOL create))
{
    (void)hwnd;
    return folder_path_w(csidl, create, path) == 0;
}

/* ===================================================================== */
/* system information                                                     */
/* ===================================================================== */
static int online_cpus(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    long max = 8 * (long)sizeof(void *); /* the processor mask is pointer-sized: 32 on x86, 64 on x64 */
    return n < 1 ? 1 : n > max ? (int)max : (int)n;
}

API(kernel32, void, GetSystemInfo, (void *si))
{
    uint8_t *p = si;
    const size_t P = sizeof(void *); /* x64 offsets in the comments; x86 reports a 32-bit Windows */
    memset(p, 0, 4 + 5 * P + 16);
    int n = online_cpus();
    if (n > (int)(8 * P))
        n = (int)(8 * P);
    *(WORD *)(p + 0) = AW_X86 ? 0 : 9;              /* PROCESSOR_ARCHITECTURE_INTEL / _AMD64 */
    *(DWORD *)(p + 4) = 4096;                       /* dwPageSize */
    *(uintptr_t *)(p + 8) = 0x10000;                /* lpMinimumApplicationAddress */
    *(uintptr_t *)(p + 8 + P) = (uintptr_t)(aw_va_limit() - 0x10001); /* 16: lpMaximumApplicationAddress */
    *(uintptr_t *)(p + 8 + 2 * P) = n >= (int)(8 * P) ? ~(uintptr_t)0 : (((uintptr_t)1 << n) - 1); /* 24 */
    p += 8 + 3 * P;                                 /* 32 */
    *(DWORD *)(p + 0) = (DWORD)n;                   /* dwNumberOfProcessors */
    *(DWORD *)(p + 4) = AW_X86 ? 586 : 8664;        /* PROCESSOR_INTEL_PENTIUM / PROCESSOR_AMD_X8664 */
    *(DWORD *)(p + 8) = 65536;                      /* dwAllocationGranularity */
    *(WORD *)(p + 12) = 6;                          /* wProcessorLevel, as PROCESSOR_LEVEL */
    *(WORD *)(p + 14) = 0x3c03;                     /* wProcessorRevision, as PROCESSOR_REVISION */
}

static int self_or_denied(HANDLE h)
{
    if (h == (HANDLE)(intptr_t)-1)
        return 1;
    if (aw_handle_get(h, H_PROCESS)) /* another process: its affinity is not ours to read or set */
        return fail(ERR_ACCESS_DENIED), 0;
    return fail(ERR_INVALID_HANDLE), 0;
}

static uint64_t cpuset_to_mask(const cpu_set_t *cs)
{
    uint64_t m = 0;
    for (int i = 0; i < 64; i++)
        if (CPU_ISSET(i, cs))
            m |= 1ull << i;
    return m;
}

API(kernel32, BOOL, GetProcessAffinityMask, (HANDLE h, DWORD_PTR *proc, DWORD_PTR *sys))
{
    if (!self_or_denied(h))
        return FALSE;
    if (!proc || !sys)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    if (sched_getaffinity(0, sizeof cs, &cs) != 0)
        return fail(aw_errno_to_win(errno)), FALSE;
    uint64_t pm = cpuset_to_mask(&cs);
    long conf = sysconf(_SC_NPROCESSORS_CONF);
    uint64_t sm = conf >= 64 ? ~0ull : conf < 1 ? 1 : ((1ull << conf) - 1);
    sm |= pm;
    if (AW_X86 && (uint32_t)pm == 0) /* x86: a DWORD_PTR holds the first 32 processors */
        pm = 1;
    *proc = (DWORD_PTR)(pm ? pm : 1);
    *sys = (DWORD_PTR)sm;
    return TRUE;
}

/* The mask applies to every thread of the process (Linux affinity is per thread). */
API(kernel32, BOOL, SetProcessAffinityMask, (HANDLE h, DWORD_PTR mask))
{
    if (!self_or_denied(h))
        return FALSE;
    DWORD_PTR pm, sm;
    if (!__aw_kernel32_GetProcessAffinityMask(h, &pm, &sm))
        return FALSE;
    if (!mask || (mask & ~sm))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    for (int i = 0; i < 64; i++)
        if (mask & (1ull << i))
            CPU_SET(i, &cs);
    int ok = 0, bad = 0;
    DIR *d = opendir("/proc/self/task");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            int tid = atoi(de->d_name);
            if (tid <= 0)
                continue;
            if (sched_setaffinity(tid, sizeof cs, &cs) == 0)
                ok++;
            else
                bad++;
        }
        closedir(d);
    } else if (sched_setaffinity(0, sizeof cs, &cs) == 0)
        ok++;
    else
        bad++;
    if (!ok)
        return fail(bad ? ERR_INVALID_PARAMETER : ERR_ACCESS_DENIED), FALSE;
    return TRUE;
}

static uint64_t meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    uint64_t v = 0;
    size_t kl = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            v = strtoull(line + kl + 1, NULL, 10);
            break;
        }
    if (f)
        fclose(f);
    return v;
}

API(kernel32, BOOL, GlobalMemoryStatusEx, (void *ms))
{
    if (!ms || *(DWORD *)ms != 64)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint64_t total = meminfo_kb("MemTotal") << 10, avail = meminfo_kb("MemAvailable") << 10;
    if (!total) {
        total = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
        avail = (uint64_t)sysconf(_SC_AVPHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
    }
    uint64_t swap = meminfo_kb("SwapTotal") << 10, swapfree = meminfo_kb("SwapFree") << 10;
    uint64_t vsz = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long long pages = 0;
        if (fscanf(f, "%llu", &pages) == 1)
            vsz = pages * 4096ull;
        fclose(f);
    }
    uint64_t totvirt = aw_va_limit() - 0x20000;
    uint8_t *p = ms;
    memset(p + 4, 0, 60);
    *(DWORD *)(p + 4) = total ? (DWORD)((total - (avail > total ? total : avail)) * 100 / total) : 0;
    *(uint64_t *)(p + 8) = total;
    *(uint64_t *)(p + 16) = avail;
    *(uint64_t *)(p + 24) = total + swap;           /* commit limit */
    *(uint64_t *)(p + 32) = avail + swapfree;
    *(uint64_t *)(p + 40) = totvirt;
    *(uint64_t *)(p + 48) = vsz < totvirt ? totvirt - vsz : 0;
    return TRUE;
}

static int read_sys_str(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    if (!fgets(out, (int)cap, f))
        out[0] = 0;
    fclose(f);
    out[strcspn(out, "\n")] = 0;
    return 1;
}

/* SYSTEM_POWER_STATUS from /sys/class/power_supply; no battery means AC line, no system battery */
API(kernel32, BOOL, GetSystemPowerStatus, (void *sps))
{
    if (!sps)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint8_t *p = sps;
    int ac = -1, battery = 0, pct = -1, charging = 0;
    DIR *d = opendir("/sys/class/power_supply");
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.')
            continue;
        char path[512], buf[64];
        snprintf(path, sizeof path, "/sys/class/power_supply/%s/type", de->d_name);
        if (!read_sys_str(path, buf, sizeof buf))
            continue;
        if (!strcmp(buf, "Mains") || !strcmp(buf, "USB")) {
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/online", de->d_name);
            if (read_sys_str(path, buf, sizeof buf) && atoi(buf) == 1)
                ac = 1;
            else if (ac < 0)
                ac = 0;
        } else if (!strcmp(buf, "Battery") && !battery) {
            battery = 1;
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/capacity", de->d_name);
            if (read_sys_str(path, buf, sizeof buf))
                pct = atoi(buf);
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/status", de->d_name);
            if (read_sys_str(path, buf, sizeof buf))
                charging = !strcmp(buf, "Charging");
        }
    }
    if (d)
        closedir(d);
    memset(p, 0, 12);
    if (!battery) {
        p[0] = ac == 0 ? 0 : 1;                      /* ACLineStatus */
        p[1] = 128;                                  /* BatteryFlag: no system battery */
        p[2] = 255;                                  /* BatteryLifePercent: unknown */
    } else {
        p[0] = ac < 0 ? 255 : (BYTE)ac;
        if (pct > 100)
            pct = 100;
        p[2] = pct < 0 ? 255 : (BYTE)pct;
        p[1] = charging ? 8 : pct < 0 ? 255 : pct > 66 ? 1 : pct > 33 ? 2 : 4;
        if (pct >= 0 && pct < 5)
            p[1] |= 4;
    }
    p[3] = 0;                                        /* SystemStatusFlag: battery saver off */
    *(DWORD *)(p + 4) = 0xFFFFFFFFu;                 /* BatteryLifeTime unknown */
    *(DWORD *)(p + 8) = 0xFFFFFFFFu;                 /* BatteryFullLifeTime unknown */
    return TRUE;
}

/* ---- time ----------------------------------------------------------------- */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

API(kernel32, void, GetSystemTime, (SYSTEMTIME * st))
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    st->wYear = (WORD)(tm.tm_year + 1900);
    st->wMonth = (WORD)(tm.tm_mon + 1);
    st->wDayOfWeek = (WORD)tm.tm_wday;
    st->wDay = (WORD)tm.tm_mday;
    st->wHour = (WORD)tm.tm_hour;
    st->wMinute = (WORD)tm.tm_min;
    st->wSecond = (WORD)tm.tm_sec;
    st->wMilliseconds = (WORD)(ts.tv_nsec / 1000000);
}

API(kernel32, BOOL, SystemTimeToFileTime, (const SYSTEMTIME *st, FILETIME *ft))
{
    static const unsigned mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (!st || !ft)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    unsigned y = st->wYear, m = st->wMonth, d = st->wDay;
    if (y < 1601 || y > 30827 || m < 1 || m > 12 || st->wHour > 23 || st->wMinute > 59 || st->wSecond > 59 ||
        st->wMilliseconds > 999)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    unsigned dim = mdays[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
    if (d < 1 || d > dim)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int64_t secs = days_from_civil(y, m, d) * 86400 + st->wHour * 3600 + st->wMinute * 60 + st->wSecond;
    uint64_t t = (uint64_t)(secs + (int64_t)FT_EPOCH_SECS) * 10000000ull + (uint64_t)st->wMilliseconds * 10000ull;
    ft->dwLowDateTime = (DWORD)t;
    ft->dwHighDateTime = (DWORD)(t >> 32);
    return TRUE;
}

/* ---- execution state / error mode / debugging ------------------------------------ */
static DWORD exec_state = 0x80000000u; /* ES_CONTINUOUS */
DWORD aw_error_mode; /* read by GetErrorMode (k32_sysinfo.c) */
#define error_mode aw_error_mode

/* Returns the previous state, as Windows does; there is no idle timer to hold off. */
API(kernel32, DWORD, SetThreadExecutionState, (DWORD flags))
{
    if (flags & 0x7FFFFFF0u) /* undefined bits */
        return 0;
    DWORD prev = __atomic_load_n(&exec_state, __ATOMIC_RELAXED);
    if (flags & 0x80000000u)
        __atomic_store_n(&exec_state, flags, __ATOMIC_RELAXED);
    return prev;
}

API(kernel32, UINT, SetErrorMode, (UINT mode))
{
    return __atomic_exchange_n(&error_mode, mode, __ATOMIC_RELAXED);
}

API(kernel32, void, OutputDebugStringA, (const char *s))
{
    /* with no debugger attached Windows discards the text; the runtime shows it under ANYWIN_DEBUG */
    if (!aw_debug || !s)
        return;
    fprintf(stderr, "[debug] %s", s);
}

/* EXCEPTION_BREAKPOINT through the SEH dispatcher: handlers see it, unhandled it ends the process */
API(kernel32, void, DebugBreak, (void))
{
    __aw_kernel32_RaiseException(0x80000003u, 0, 0, NULL);
}

/* Only the current thread could be captured, and not at the caller's registers; the pthreads
 * layer that asks (cancellation) copes with failure. */
API(kernel32, BOOL, GetThreadContext, (HANDLE h, void *ctx))
{
    (void)h;
    (void)ctx;
    return fail(ERR_NOT_SUPPORTED), FALSE;
}

API(kernel32, BOOL, SetThreadContext, (HANDLE h, const void *ctx))
{
    (void)h;
    (void)ctx;
    return fail(ERR_NOT_SUPPORTED), FALSE;
}

API(kernel32, uint8_t, RtlAddFunctionTable, (const void *table, DWORD count, uint64_t base))
{
    if (!table || !count)
        return fail(ERR_INVALID_PARAMETER), 0;
    return aw_seh_add_function_table(table, count, base) ? 1 : 0;
}

API(kernel32, uint8_t, RtlDeleteFunctionTable, (const void *table))
{
    return aw_seh_delete_function_table(table) ? 1 : 0;
}

/* ---- heaps ------------------------------------------------------------------------ */
/* HeapAlloc / HeapFree take any heap handle and use the C allocator, so a created heap is only a
 * valid, distinct handle; destroying it forgets the handle (blocks are not tracked per heap). */
struct heap_rec {
    uint64_t magic;
    struct heap_rec *next;
};
#define HEAP_MAGIC 0x41575F48454150ull
static struct heap_rec *heap_list;
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;

static int heap_valid(HANDLE h)
{
    if (h == aw_process_heap())
        return 1;
    int ok = 0;
    pthread_mutex_lock(&heap_lock);
    for (struct heap_rec *r = heap_list; r; r = r->next)
        if ((HANDLE)r == h) {
            ok = 1;
            break;
        }
    pthread_mutex_unlock(&heap_lock);
    return ok;
}

API(kernel32, HANDLE, HeapCreate, (DWORD flags, SIZE_T initial, SIZE_T max))
{
    (void)flags;
    (void)initial;
    (void)max;
    struct heap_rec *r = calloc(1, sizeof *r);
    if (!r)
        return fail(ERR_NOT_ENOUGH_MEMORY), NULL;
    r->magic = HEAP_MAGIC;
    pthread_mutex_lock(&heap_lock);
    r->next = heap_list;
    heap_list = r;
    pthread_mutex_unlock(&heap_lock);
    return r;
}

API(kernel32, BOOL, HeapDestroy, (HANDLE h))
{
    struct heap_rec *found = NULL;
    pthread_mutex_lock(&heap_lock);
    for (struct heap_rec **pp = &heap_list; *pp; pp = &(*pp)->next)
        if ((HANDLE)*pp == h) {
            found = *pp;
            *pp = found->next;
            break;
        }
    pthread_mutex_unlock(&heap_lock);
    if (!found)
        return fail(ERR_INVALID_HANDLE), FALSE; /* includes the process heap, which cannot be destroyed */
    found->magic = 0;
    free(found);
    return TRUE;
}

API(kernel32, BOOL, HeapValidate, (HANDLE h, DWORD flags, const void *mem))
{
    (void)flags;
    (void)mem; /* the C allocator offers no per-block check */
    if (!heap_valid(h))
        return fail(ERR_INVALID_HANDLE), FALSE;
    return TRUE;
}

API(kernel32, SIZE_T, HeapCompact, (HANDLE h, DWORD flags))
{
    (void)flags;
    if (!heap_valid(h))
        return fail(ERR_INVALID_HANDLE), 0;
    malloc_trim(0);
    struct mallinfo2 mi = mallinfo2();
    if (!mi.fordblks)
        aw_set_last_error(0);
    return (SIZE_T)mi.fordblks;
}

/* ===================================================================== */
/* console                                                                */
/* ===================================================================== */
static WORD console_attr = 7; /* white on black */
extern int aw_console_cursor_x, aw_console_cursor_y;

static int tty_fd(HANDLE h)
{
    int fd = aw_handle_fd(h);
    if (fd < 0 || !isatty(fd))
        return -1;
    return fd;
}

API(kernel32, BOOL, GetConsoleScreenBufferInfo, (HANDLE h, void *info))
{
    int fd = tty_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    if (!info)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct winsize ws;
    int cols = 80, rows = 25;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
        cols = ws.ws_col;
        rows = ws.ws_row;
    }
    int16_t *s = info; /* CONSOLE_SCREEN_BUFFER_INFO: size, cursor, attrs, window, max size = 22 bytes */
    memset(s, 0, 22);
    s[0] = (int16_t)cols;
    s[1] = (int16_t)rows;
    s[2] = (int16_t)aw_console_cursor_x; /* cursor position as SetConsoleCursorPosition left it */
    s[3] = (int16_t)aw_console_cursor_y;
    *(WORD *)&s[4] = console_attr;
    s[5] = 0;                       /* srWindow */
    s[6] = 0;
    s[7] = (int16_t)(cols - 1);
    s[8] = (int16_t)(rows - 1);
    s[9] = (int16_t)cols;           /* dwMaximumWindowSize */
    s[10] = (int16_t)rows;
    return TRUE;
}

/* Colors are sent to the terminal as ANSI SGR sequences. */
API(kernel32, BOOL, SetConsoleTextAttribute, (HANDLE h, WORD attr))
{
    int fd = tty_fd(h);
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE), FALSE;
    int fg = ((attr & 4) ? 1 : 0) | ((attr & 2) ? 2 : 0) | ((attr & 1) ? 4 : 0);
    int bg = ((attr & 0x40) ? 1 : 0) | ((attr & 0x20) ? 2 : 0) | ((attr & 0x10) ? 4 : 0);
    char seq[48];
    int n = snprintf(seq, sizeof seq, "\x1b[0;%d;%dm", (attr & 8 ? 90 : 30) + fg, (attr & 0x80 ? 100 : 40) + bg);
    ssize_t w = write(fd, seq, (size_t)n);
    (void)w;
    console_attr = attr;
    return TRUE;
}

/* ===================================================================== */
/* resources                                                              */
/* ===================================================================== */
typedef BOOL(WINAPI *ENUMRESNAMEPROCW)(HMODULE, const WCHAR *, WCHAR *, LONG_PTR);

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint16_t rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static WCHAR fold(WCHAR c) { return c >= 'A' && c <= 'Z' ? (WCHAR)(c + 32) : c; }

/* is the type directory entry (id or name offset in `name`) the wanted type? */
static int type_matches(const uint8_t *res, uint32_t name, const WCHAR *type)
{
    if (IS_INTRESOURCE(type)) {
        if (name & 0x80000000u)
            return 0;
        return name == (uint32_t)(uintptr_t)type;
    }
    if (!(name & 0x80000000u)) { /* numeric entry: the wanted name may be "#id" */
        if (type[0] != '#')
            return 0;
        uint32_t v = 0;
        const WCHAR *p = type + 1;
        if (!*p)
            return 0;
        for (; *p >= '0' && *p <= '9'; p++)
            v = v * 10 + (uint32_t)(*p - '0');
        return !*p && v == name;
    }
    const uint8_t *s = res + (name & 0x7fffffffu);
    uint16_t len = rd16(s);
    size_t tl = aw_wcslen(type);
    if (len != tl)
        return 0;
    for (size_t i = 0; i < len; i++)
        if (fold(rd16(s + 2 + 2 * i)) != fold(type[i]))
            return 0;
    return 1;
}

API(kernel32, BOOL, EnumResourceNamesW, (HMODULE mod, const WCHAR *type, ENUMRESNAMEPROCW cb, LONG_PTR lparam))
{
    if (!type || !cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    void *h = (void *)((uintptr_t)mod & ~(uintptr_t)3); /* data-file load flags live in the low bits */
    int mi = h ? aw_mod_find_handle(h) : 0;
    if (mi < 0)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE; /* system DLLs carry no resources */
    const uint8_t *base = (const uint8_t *)(uintptr_t)aw_mod_get(mi)->base;
    uint32_t pe = rd32(base + 0x3c);
    const uint8_t *opt = base + pe + 24;
    if (rd32(opt + AW_PE_NDIRS_OFF) < 3 || !rd32(opt + AW_PE_DIRS_OFF + 16))
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    const uint8_t *res = base + rd32(opt + AW_PE_DIRS_OFF + 16), *lim = res + rd32(opt + AW_PE_DIRS_OFF + 20);
    if (res + 16 > lim)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    /* type level */
    uint32_t ntype = (uint32_t)rd16(res + 12) + rd16(res + 14), tdir = 0;
    int found = 0;
    for (uint32_t i = 0; i < ntype && res + 16 + 8 * (i + 1) <= lim; i++) {
        const uint8_t *e = res + 16 + 8 * i;
        if (type_matches(res, rd32(e), type)) {
            uint32_t off = rd32(e + 4);
            if (off & 0x80000000u) {
                tdir = off & 0x7fffffffu;
                found = 1;
            }
            break;
        }
    }
    if (!found)
        return fail(ERR_RESOURCE_TYPE_NOT_FOUND), FALSE;
    const uint8_t *nd = res + tdir;
    if (nd + 16 > lim)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    uint32_t nn = (uint32_t)rd16(nd + 12) + rd16(nd + 14);
    for (uint32_t i = 0; i < nn && nd + 16 + 8 * (i + 1) <= lim; i++) {
        const uint8_t *e = nd + 16 + 8 * i;
        uint32_t name = rd32(e);
        WCHAR *nm, *owned = NULL;
        if (name & 0x80000000u) {
            const uint8_t *s = res + (name & 0x7fffffffu);
            uint16_t len = rd16(s);
            owned = malloc(((size_t)len + 1) * sizeof(WCHAR));
            if (!owned)
                return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
            memcpy(owned, s + 2, (size_t)len * sizeof(WCHAR));
            owned[len] = 0;
            nm = owned;
        } else
            nm = (WCHAR *)(uintptr_t)(name & 0xFFFF);
        BOOL go = cb(mod, type, nm, lparam);
        free(owned);
        if (!go)
            break;
    }
    return TRUE;
}

/* EnumResourceLanguages: the language entries under one type and name. The callback gets the type
 * and name pointers the caller passed (the A entry: its own narrow strings). */
typedef BOOL(WINAPI *ENUMRESLANGPROC)(HMODULE, const void *, const void *, WORD, LONG_PTR);

/* the entry of directory `dir` that matches `want` (an id or a name), or NULL */
static const uint8_t *res_find(const uint8_t *res, const uint8_t *lim, uint32_t dir, const WCHAR *want)
{
    const uint8_t *d = res + dir;
    if (d + 16 > lim)
        return NULL;
    uint32_t n = (uint32_t)rd16(d + 12) + rd16(d + 14);
    for (uint32_t i = 0; i < n && d + 16 + 8 * (i + 1) <= lim; i++) {
        const uint8_t *e = d + 16 + 8 * i;
        if (type_matches(res, rd32(e), want))
            return e;
    }
    return NULL;
}

static BOOL enum_langs(HMODULE mod, const WCHAR *type, const WCHAR *name, const void *cb_type, const void *cb_name,
                       ENUMRESLANGPROC cb, LONG_PTR lparam)
{
    if (!type || !name || !cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    void *h = (void *)((uintptr_t)mod & ~(uintptr_t)3);
    int mi = h ? aw_mod_find_handle(h) : 0;
    if (mi < 0)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    const uint8_t *base = (const uint8_t *)(uintptr_t)aw_mod_get(mi)->base;
    const uint8_t *opt = base + rd32(base + 0x3c) + 24;
    if (rd32(opt + AW_PE_NDIRS_OFF) < 3 || !rd32(opt + AW_PE_DIRS_OFF + 16))
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    const uint8_t *res = base + rd32(opt + AW_PE_DIRS_OFF + 16), *lim = res + rd32(opt + AW_PE_DIRS_OFF + 20);
    const uint8_t *te = res_find(res, lim, 0, type);
    if (!te || !(rd32(te + 4) & 0x80000000u))
        return fail(ERR_RESOURCE_TYPE_NOT_FOUND), FALSE;
    const uint8_t *ne = res_find(res, lim, rd32(te + 4) & 0x7fffffffu, name);
    if (!ne || !(rd32(ne + 4) & 0x80000000u))
        return fail(1814), FALSE; /* ERROR_RESOURCE_NAME_NOT_FOUND */
    const uint8_t *ld = res + (rd32(ne + 4) & 0x7fffffffu);
    if (ld + 16 > lim)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    uint32_t nl = (uint32_t)rd16(ld + 12) + rd16(ld + 14);
    for (uint32_t i = 0; i < nl && ld + 16 + 8 * (i + 1) <= lim; i++) {
        uint32_t lang = rd32(ld + 16 + 8 * i);
        if (lang & 0x80000000u)
            continue; /* languages are ids */
        if (!cb(mod, cb_type, cb_name, (WORD)lang, lparam))
            break;
    }
    return TRUE;
}

API(kernel32, BOOL, EnumResourceLanguagesW,
    (HMODULE mod, const WCHAR *type, const WCHAR *name, ENUMRESLANGPROC cb, LONG_PTR lparam))
{
    return enum_langs(mod, type, name, type, name, cb, lparam);
}

API(kernel32, BOOL, EnumResourceLanguagesA,
    (HMODULE mod, const char *type, const char *name, ENUMRESLANGPROC cb, LONG_PTR lparam))
{
    WCHAR *wt = IS_INTRESOURCE(type) ? (WCHAR *)type : aw_u2w(type, -1);
    WCHAR *wn = IS_INTRESOURCE(name) ? (WCHAR *)name : aw_u2w(name, -1);
    BOOL r = enum_langs(mod, wt, wn, type, name, cb, lparam);
    if (!IS_INTRESOURCE(type))
        free(wt);
    if (!IS_INTRESOURCE(name))
        free(wn);
    return r;
}

/* EnumResourceTypes: the type entries of a module's resource directory, ids as MAKEINTRESOURCE and
 * names as strings (narrow for the A entry). */
typedef BOOL(WINAPI *ENUMRESTYPEPROC)(HMODULE, void *, LONG_PTR);

static BOOL enum_types(HMODULE mod, ENUMRESTYPEPROC cb, LONG_PTR lparam, int narrow)
{
    if (!cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    void *h = (void *)((uintptr_t)mod & ~(uintptr_t)3);
    int mi = h ? aw_mod_find_handle(h) : 0;
    if (mi < 0)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    const uint8_t *base = (const uint8_t *)(uintptr_t)aw_mod_get(mi)->base;
    const uint8_t *opt = base + rd32(base + 0x3c) + 24;
    if (rd32(opt + AW_PE_NDIRS_OFF) < 3 || !rd32(opt + AW_PE_DIRS_OFF + 16))
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    const uint8_t *res = base + rd32(opt + AW_PE_DIRS_OFF + 16), *lim = res + rd32(opt + AW_PE_DIRS_OFF + 20);
    if (res + 16 > lim)
        return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
    uint32_t n = (uint32_t)rd16(res + 12) + rd16(res + 14);
    for (uint32_t i = 0; i < n && res + 16 + 8 * (i + 1) <= lim; i++) {
        uint32_t name = rd32(res + 16 + 8 * i);
        void *arg, *owned = NULL;
        if (name & 0x80000000u) {
            const uint8_t *str = res + (name & 0x7fffffffu);
            uint16_t len = rd16(str);
            WCHAR *w = malloc(((size_t)len + 1) * sizeof(WCHAR));
            if (!w)
                return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
            memcpy(w, str + 2, (size_t)len * sizeof(WCHAR));
            w[len] = 0;
            if (narrow) {
                owned = aw_w2u(w, -1);
                free(w);
            } else
                owned = w;
            if (!owned)
                return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
            arg = owned;
        } else
            arg = (void *)(uintptr_t)(name & 0xFFFF);
        BOOL go = cb(mod, arg, lparam);
        free(owned);
        if (!go)
            break;
    }
    return TRUE;
}

API(kernel32, BOOL, EnumResourceTypesW, (HMODULE mod, ENUMRESTYPEPROC cb, LONG_PTR lparam))
{
    return enum_types(mod, cb, lparam, 0);
}

API(kernel32, BOOL, EnumResourceTypesA, (HMODULE mod, ENUMRESTYPEPROC cb, LONG_PTR lparam))
{
    return enum_types(mod, cb, lparam, 1);
}

/* EnumResourceNamesA: the W enumeration with the names narrowed; the callback gets the caller's type */
typedef BOOL(WINAPI *ENUMRESNAMEPROCA)(HMODULE, const char *, char *, LONG_PTR);
struct names_a {
    const char *type;
    ENUMRESNAMEPROCA cb;
    LONG_PTR lparam;
};

static BOOL WINAPI names_a_thunk(HMODULE mod, const WCHAR *type, WCHAR *name, LONG_PTR lp)
{
    (void)type;
    struct names_a *c = (struct names_a *)lp;
    if (IS_INTRESOURCE(name))
        return c->cb(mod, c->type, (char *)name, c->lparam);
    char *u = aw_w2u(name, -1);
    BOOL go = u ? c->cb(mod, c->type, u, c->lparam) : FALSE;
    free(u);
    return go;
}

API(kernel32, BOOL, EnumResourceNamesA, (HMODULE mod, const char *type, ENUMRESNAMEPROCA cb, LONG_PTR lparam))
{
    if (!type || !cb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    struct names_a c = {type, cb, lparam};
    WCHAR *wt = IS_INTRESOURCE(type) ? (WCHAR *)type : aw_u2w(type, -1);
    BOOL r = __aw_kernel32_EnumResourceNamesW(mod, wt, names_a_thunk, (LONG_PTR)&c);
    if (!IS_INTRESOURCE(type))
        free(wt);
    return r;
}

/* ===================================================================== */
/* versions                                                               */
/* ===================================================================== */
/* Windows 10, build 19045 - what the PEB (start.c) and the registry (advapi32.c) report. */
#define OS_MAJOR 10
#define OS_MINOR 0
#define OS_BUILD 19045
#define OS_PLATFORM 2 /* VER_PLATFORM_WIN32_NT */
#define OS_SUITE 0x100 /* VER_SUITE_SINGLEUSERTS */
#define OS_PRODUCT 1   /* VER_NT_WORKSTATION */

API(kernel32, BOOL, GetVersionExW, (void *vi))
{
    uint8_t *p = vi;
    if (!p)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD sz = *(DWORD *)p;
    if (sz != 276 && sz != 284)
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    memset(p + 4, 0, sz - 4);
    *(DWORD *)(p + 4) = OS_MAJOR;
    *(DWORD *)(p + 8) = OS_MINOR;
    *(DWORD *)(p + 12) = OS_BUILD;
    *(DWORD *)(p + 16) = OS_PLATFORM;
    if (sz == 284) {
        *(WORD *)(p + 280) = OS_SUITE;
        p[282] = OS_PRODUCT;
    }
    return TRUE;
}

/* RtlGetVersion: the same record (RTL_OSVERSIONINFOW / EXW); ntdll reports the true version
 * regardless of the program's manifest, and returns an NTSTATUS. */
API(ntdll, LONG, RtlGetVersion, (void *vi))
{
    return __aw_kernel32_GetVersionExW(vi) ? 0 : (LONG)0xC000000Du; /* STATUS_INVALID_PARAMETER */
}

API(kernel32, BOOL, GetVersionExA, (void *vi))
{
    uint8_t *p = vi;
    if (!p)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD sz = *(DWORD *)p;
    if (sz != 148 && sz != 156)
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    memset(p + 4, 0, sz - 4);
    *(DWORD *)(p + 4) = OS_MAJOR;
    *(DWORD *)(p + 8) = OS_MINOR;
    *(DWORD *)(p + 12) = OS_BUILD;
    *(DWORD *)(p + 16) = OS_PLATFORM;
    if (sz == 156) {
        *(WORD *)(p + 152) = OS_SUITE;
        p[154] = OS_PRODUCT;
    }
    return TRUE;
}

/* ULONGLONG condition mask: three bits per field, in this field order */
#define VER_MINORVERSION 0x01
#define VER_MAJORVERSION 0x02
#define VER_BUILDNUMBER 0x04
#define VER_PLATFORMID 0x08
#define VER_SERVICEPACKMINOR 0x10
#define VER_SERVICEPACKMAJOR 0x20
#define VER_SUITENAME 0x40
#define VER_PRODUCT_TYPE 0x80

enum { VC_EQUAL = 1, VC_GREATER, VC_GREATER_EQUAL, VC_LESS, VC_LESS_EQUAL, VC_AND, VC_OR };

API(kernel32, ULONGLONG, VerSetConditionMask, (ULONGLONG mask, DWORD types, BYTE cond))
{
    cond &= 7;
    if (!types || !cond)
        return mask;
    for (int bit = 0; bit < 8; bit++)
        if (types & (1u << bit)) {
            mask &= ~(7ull << (3 * bit));
            mask |= (ULONGLONG)cond << (3 * bit);
        }
    return mask;
}

static int cond_of(ULONGLONG mask, DWORD typebit)
{
    int bit = __builtin_ctz(typebit);
    return (int)((mask >> (3 * bit)) & 7);
}

/* a (current) cmp b (requested) under condition c; ties are `equal` */
static int compare_ok(uint64_t cur, uint64_t req, int c)
{
    switch (c) {
    case VC_GREATER: return cur > req;
    case VC_GREATER_EQUAL: return cur >= req;
    case VC_LESS: return cur < req;
    case VC_LESS_EQUAL: return cur <= req;
    default: return cur == req;
    }
}

API(kernel32, BOOL, VerifyVersionInfoW, (void *vi, DWORD types, ULONGLONG mask))
{
    const uint8_t *p = vi;
    if (!p || *(const DWORD *)p < 276 || (types & ~0xFFu))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int ex = *(const DWORD *)p >= 284;
    DWORD req_major = *(const DWORD *)(p + 4), req_minor = *(const DWORD *)(p + 8);
    DWORD req_build = *(const DWORD *)(p + 12), req_plat = *(const DWORD *)(p + 16);
    DWORD req_spmaj = ex ? *(const WORD *)(p + 276) : 0, req_spmin = ex ? *(const WORD *)(p + 278) : 0;
    DWORD req_suite = ex ? *(const WORD *)(p + 280) : 0, req_prod = ex ? p[282] : 0;

    int ok = 1;
    /* fields that are tested on their own */
    if (types & VER_BUILDNUMBER)
        ok &= compare_ok(OS_BUILD, req_build, cond_of(mask, VER_BUILDNUMBER));
    if (types & VER_PLATFORMID)
        ok &= compare_ok(OS_PLATFORM, req_plat, cond_of(mask, VER_PLATFORMID));
    if (types & VER_PRODUCT_TYPE)
        ok &= compare_ok(OS_PRODUCT, req_prod, cond_of(mask, VER_PRODUCT_TYPE));
    if (types & VER_SUITENAME) {
        int c = cond_of(mask, VER_SUITENAME);
        if (c == VC_OR)
            ok &= req_suite ? (OS_SUITE & req_suite) != 0 : 1;
        else /* VER_AND (also the default): every requested suite bit must be present */
            ok &= (OS_SUITE & req_suite) == req_suite;
    }
    /* version fields are tested in order: the first that differs decides, equal ones defer to the next */
    struct { DWORD bit; uint64_t cur, req; } v[4] = {
        {VER_MAJORVERSION, OS_MAJOR, req_major},
        {VER_MINORVERSION, OS_MINOR, req_minor},
        {VER_SERVICEPACKMAJOR, 0, req_spmaj},
        {VER_SERVICEPACKMINOR, 0, req_spmin},
    };
    if (ok) {
        int last_cond = 0, decided = 0;
        for (int i = 0; i < 4 && !decided; i++) {
            if (!(types & v[i].bit))
                continue;
            int c = cond_of(mask, v[i].bit);
            last_cond = c;
            if (v[i].cur != v[i].req) {
                ok = compare_ok(v[i].cur, v[i].req, c);
                decided = 1;
            }
        }
        if (!decided && last_cond)
            ok = last_cond != VC_GREATER && last_cond != VC_LESS; /* all equal: only inclusive conditions hold */
    }
    if (!ok)
        return fail(ERR_OLD_WIN_VERSION), FALSE;
    return TRUE;
}

/* ---- VERSION.dll (ANSI): modules carry no readable version resources here ---- */
API(version, DWORD, GetFileVersionInfoSizeA, (const char *file, DWORD *handle))
{
    (void)file;
    if (handle)
        *handle = 0;
    return fail(ERR_RESOURCE_DATA_NOT_FOUND);
}

API(version, BOOL, GetFileVersionInfoA, (const char *file, DWORD handle, DWORD len, void *data))
{
    (void)file;
    (void)handle;
    (void)len;
    (void)data;
    return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
}

API(version, BOOL, VerQueryValueA, (const void *block, const char *sub, void **out, UINT *len))
{
    (void)block;
    (void)sub;
    if (out)
        *out = NULL;
    if (len)
        *len = 0;
    return fail(ERR_RESOURCE_DATA_NOT_FOUND), FALSE;
}

/* ===================================================================== */
/* ole32 / RPCRT4                                                         */
/* ===================================================================== */
#define CO_E_CLASSSTRING ((HRESULT)0x800401F3)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154)
#define STG_E_INVALIDPARAMETER ((HRESULT)0x80030057)

typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} GUID_L;

static int hexval(WCHAR c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int parse_hex(const WCHAR *s, int digits, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < digits; i++) {
        int h = hexval(s[i]);
        if (h < 0)
            return 0;
        v = v << 4 | (uint32_t)h;
    }
    *out = v;
    return 1;
}

/* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" */
HRESULT WINAPI __aw_ole32_CLSIDFromString(const WCHAR *s, GUID_L *id);
/* IIDFromString parses the same "{...}" form; a NULL string gives GUID_NULL */
API(ole32, HRESULT, IIDFromString, (const WCHAR *s, GUID_L *id))
{
    if (!s) {
        if (id)
            memset(id, 0, sizeof *id);
        return 0;
    }
    return __aw_ole32_CLSIDFromString(s, id);
}
API(ole32, HRESULT, CLSIDFromString, (const WCHAR *s, GUID_L *id))
{
    if (!id)
        return E_INVALIDARG;
    if (!s) {
        memset(id, 0, sizeof *id);
        return 0;
    }
    if (s[0] != '{')
        return REGDB_E_CLASSNOTREG; /* ProgIDs are resolved through the registry, which has no classes */
    if (aw_wcslen(s) != 38 || s[37] != '}' || s[9] != '-' || s[14] != '-' || s[19] != '-' || s[24] != '-')
        return CO_E_CLASSSTRING;
    uint32_t a, b, c, d, e[6];
    if (!parse_hex(s + 1, 8, &a) || !parse_hex(s + 10, 4, &b) || !parse_hex(s + 15, 4, &c) ||
        !parse_hex(s + 20, 4, &d))
        return CO_E_CLASSSTRING;
    for (int i = 0; i < 6; i++)
        if (!parse_hex(s + 25 + 2 * i, 2, &e[i]))
            return CO_E_CLASSSTRING;
    id->d1 = a;
    id->d2 = (uint16_t)b;
    id->d3 = (uint16_t)c;
    id->d4[0] = (uint8_t)(d >> 8);
    id->d4[1] = (uint8_t)d;
    for (int i = 0; i < 6; i++)
        id->d4[2 + i] = (uint8_t)e[i];
    return 0;
}

API(ole32, HRESULT, StringFromCLSID, (const GUID_L *id, WCHAR **out))
{
    if (!id || !out)
        return E_INVALIDARG;
    char t[48];
    snprintf(t, sizeof t, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", id->d1, id->d2, id->d3, id->d4[0],
             id->d4[1], id->d4[2], id->d4[3], id->d4[4], id->d4[5], id->d4[6], id->d4[7]);
    WCHAR *w = malloc(39 * sizeof(WCHAR)); /* CoTaskMemFree is free() */
    if (!w)
        return (HRESULT)0x8007000E; /* E_OUTOFMEMORY */
    for (int i = 0; i < 39; i++)
        w[i] = (WCHAR)(unsigned char)t[i];
    *out = w;
    return 0;
}

enum { VT_BSTR = 8, VT_DISPATCH = 9, VT_UNKNOWN = 13, VT_LPSTR = 30, VT_LPWSTR = 31, VT_STREAM = 66,
       VT_STORAGE = 67, VT_STREAMED_OBJECT = 68, VT_STORED_OBJECT = 69, VT_BLOB = 65, VT_BLOB_OBJECT = 70,
       VT_CF = 71, VT_CLSID = 72, VT_VARIANT = 12, VT_VECTOR = 0x1000, VT_ARRAY = 0x2000 };

static void release_iface(void *p)
{
    if (!p)
        return;
    void **vtbl = *(void ***)p;
    ((ULONG(WINAPI *)(void *))vtbl[2])(p);
}

static void clear_value(uint16_t vt, void *ptr, const uint8_t *pv);

API(ole32, HRESULT, PropVariantClear, (void *pv))
{
    if (!pv)
        return 0;
    uint8_t *p = pv;
    uint16_t vt = *(uint16_t *)p;
    if (vt & VT_ARRAY) /* SAFEARRAYs come from oleaut32, which this runtime does not provide */
        return STG_E_INVALIDPARAMETER;
    if (vt & VT_VECTOR) {
        uint16_t base = vt & ~VT_VECTOR;
        uint32_t n = *(uint32_t *)(p + 8);
        uint8_t *elems = *(uint8_t **)(p + 16);
        if (elems) {
            for (uint32_t i = 0; i < n; i++) {
                if (base == VT_VARIANT)
                    __aw_ole32_PropVariantClear(elems + AW_VARIANT_SIZE * (size_t)i);
                else if (base == VT_LPSTR || base == VT_LPWSTR || base == VT_BSTR || base == VT_UNKNOWN ||
                         base == VT_DISPATCH)
                    clear_value(base, ((void **)elems)[i], NULL);
            }
            free(elems);
        }
    } else
        clear_value(vt, *(void **)(p + 8), p);
    memset(p, 0, AW_VARIANT_SIZE); /* VT_EMPTY */
    return 0;
}

/* frees what a value of type vt owns; ptr is its pointer-sized payload, pv the PROPVARIANT (for BLOBs) */
static void clear_value(uint16_t vt, void *ptr, const uint8_t *pv)
{
    switch (vt) {
    case VT_LPSTR:
    case VT_LPWSTR:
    case VT_CLSID:
        free(ptr);
        break;
    case VT_BSTR:
        __aw_oleaut32_SysFreeString(ptr);
        break;
    case VT_BLOB:
    case VT_BLOB_OBJECT:
        if (pv)
            free(*(void **)(pv + 8 + sizeof(void *))); /* BLOB { ULONG cbSize; BYTE *pBlobData; } */
        break;
    case VT_UNKNOWN:
    case VT_DISPATCH:
    case VT_STREAM:
    case VT_STORAGE:
    case VT_STREAMED_OBJECT:
    case VT_STORED_OBJECT:
        release_iface(ptr);
        break;
    default:
        break;
    }
}

static void random_bytes(void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            for (size_t i = 0; i < n; i++)
                p[i] = (uint8_t)rand();
            return;
        }
        p += r;
        n -= (size_t)r;
    }
}

/* version 4 (random) GUID */
API(rpcrt4, LONG, UuidCreate, (GUID_L * id))
{
    if (!id)
        return 87;
    uint8_t b[16];
    random_bytes(b, 16);
    memcpy(&id->d1, b, 4);
    memcpy(&id->d2, b + 4, 2);
    memcpy(&id->d3, b + 6, 2);
    memcpy(id->d4, b + 8, 8);
    id->d3 = (uint16_t)((id->d3 & 0x0FFF) | 0x4000);       /* version 4 in the top nibble of time_hi_and_version */
    id->d4[0] = (uint8_t)((id->d4[0] & 0x3F) | 0x80);      /* RFC 4122 variant */
    return 0; /* RPC_S_OK */
}

/* version 1 (time based) GUID with a random multicast node id, as Windows does without a NIC */
API(rpcrt4, LONG, UuidCreateSequential, (GUID_L * id))
{
    static uint8_t node[6];
    static uint16_t clock_seq;
    static uint64_t last_ts;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!id)
        return 87;
    pthread_mutex_lock(&lock);
    if (!node[0] && !node[1]) {
        random_bytes(node, 6);
        node[0] |= 1;
        random_bytes(&clock_seq, 2);
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    /* 100 ns ticks since 1582-10-15 */
    uint64_t t = ((uint64_t)ts.tv_sec) * 10000000ull + (uint64_t)ts.tv_nsec / 100 + 0x01B21DD213814000ull;
    if (t <= last_ts)
        t = last_ts + 1;
    last_ts = t;
    uint16_t cs = clock_seq;
    pthread_mutex_unlock(&lock);
    id->d1 = (uint32_t)t;
    id->d2 = (uint16_t)(t >> 32);
    id->d3 = (uint16_t)(((t >> 48) & 0x0FFF) | 0x1000);
    id->d4[0] = (uint8_t)(((cs >> 8) & 0x3F) | 0x80);
    id->d4[1] = (uint8_t)cs;
    memcpy(id->d4 + 2, node, 6);
    return 0;
}
