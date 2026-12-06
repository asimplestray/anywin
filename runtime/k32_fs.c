/* kernel32: file system extras: long and final path names, attributes, copy and links, volumes
 * and drives, PathCch helpers and named file mappings.
 *
 * Drives follow util.c: Z: is the Unix root, any other letter exists when its root directory
 * does (ANYWIN_DRIVE_X or ~/.anywin/drive_x). Volume GUID paths are derived from the drive letter. */
#include "aw.h"
#include "k32.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

#define ERR_FILE_NOT_FOUND 2
#define ERR_PATH_NOT_FOUND 3
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_FILE_EXISTS 80
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_FILENAME_EXCED_RANGE 206
#define ERR_MORE_DATA 234
#define ERR_NO_MORE_FILES 18
#define ERR_ALREADY_EXISTS 183
#define ERR_INVALID_NAME 123

#define HR_WIN32(e) ((HRESULT)(0x80070000u | (e)))
#define S_OK 0
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define STRSAFE_E_INSUFFICIENT_BUFFER ((HRESULT)0x8007007Au)

DWORD WINAPI __aw_kernel32_GetFullPathNameW(const WCHAR *name, DWORD len, WCHAR *buf, WCHAR **filepart);
DWORD WINAPI __aw_kernel32_GetFileAttributesW(const WCHAR *name);
BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
BOOL WINAPI __aw_kernel32_GetFileAttributesExW(const WCHAR *name, DWORD level, void *out);
BOOL WINAPI __aw_kernel32_MoveFileExW(const WCHAR *from, const WCHAR *to, DWORD flags);
BOOL WINAPI __aw_kernel32_GetDiskFreeSpaceExW(const WCHAR *dir, uint64_t *avail, uint64_t *total, uint64_t *freeb);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static DWORD path_err(int e)
{
    return e == ENOENT ? ERR_FILE_NOT_FOUND : aw_errno_to_win(e);
}

/* copy a UTF-8 string out as UTF-16 with the GetXxxPathName length convention:
 * returns chars written (no NUL) or the size needed (with NUL) when the buffer is too small */
static DWORD put_wide(const char *s, WCHAR *buf, DWORD cch)
{
    WCHAR *w = aw_u2w(s, -1);
    if (!w)
        return fail(ERR_NOT_ENOUGH_MEMORY);
    DWORD n = (DWORD)aw_wcslen(w);
    DWORD r;
    if (!buf || cch <= n) {
        r = n + 1;
    } else {
        memcpy(buf, w, (n + 1) * sizeof(WCHAR));
        r = n;
    }
    free(w);
    return r;
}

/* the A forms of GetShortPathName / GetLongPathName: the W function on converted strings */
typedef DWORD(WINAPI *PATHFN_W)(const WCHAR *, WCHAR *, DWORD);
static DWORD path_a(PATHFN_W fn, const char *in, char *out, DWORD cch)
{
    if (!in)
        return fail(ERR_INVALID_PARAMETER);
    WCHAR *w = aw_u2w(in, -1);
    if (!w)
        return fail(ERR_INVALID_PARAMETER);
    DWORD need = fn(w, NULL, 0);
    WCHAR *r = need ? malloc((size_t)need * sizeof(WCHAR)) : NULL;
    DWORD got = r ? fn(w, r, need) : 0;
    free(w);
    if (!got) {
        free(r);
        return 0;
    }
    char *u = aw_w2u(r, -1);
    free(r);
    if (!u)
        return fail(ERR_INVALID_PARAMETER);
    DWORD len = (DWORD)strlen(u);
    if (!out || cch <= len) {
        free(u);
        return len + 1; /* the size the buffer needs, with the terminator */
    }
    memcpy(out, u, len + 1);
    free(u);
    return len;
}

extern DWORD WINAPI __aw_kernel32_GetShortPathNameW(const WCHAR *name, WCHAR *buf, DWORD len);
DWORD WINAPI __aw_kernel32_GetLongPathNameW(const WCHAR *path, WCHAR *buf, DWORD cch);
API(kernel32, DWORD, GetShortPathNameA, (const char *in, char *out, DWORD cch))
{
    return path_a(__aw_kernel32_GetShortPathNameW, in, out, cch);
}
API(kernel32, DWORD, GetLongPathNameA, (const char *in, char *out, DWORD cch))
{
    return path_a(__aw_kernel32_GetLongPathNameW, in, out, cch);
}

/* ---- long and final path names ---- */
API(kernel32, DWORD, GetLongPathNameW, (const WCHAR *path, WCHAR *buf, DWORD cch))
{
    if (!path || !*path)
        return fail(ERR_INVALID_PARAMETER);
    char *u = aw_unix_pathW(path); /* matches components case-insensitively against the disk */
    struct stat st;
    if (!u)
        return fail(ERR_INVALID_PARAMETER);
    if (lstat(u, &st) != 0) {
        int e = errno;
        free(u);
        return fail(e == ENOENT ? ERR_FILE_NOT_FOUND : path_err(e));
    }
    char *w = aw_win_path(u); /* a relative input has a relative Unix form: the result stays relative */
    DWORD r = put_wide(w, buf, cch);
    free(w);
    free(u);
    return r;
}

/* the final path of an open handle in the form the flags ask for, as UTF-8 in out; 0 on failure */
static int final_path(HANDLE h, DWORD flags, char *out, size_t size)
{
    int fd = aw_handle_fd(h);
    if (fd < 0) {
        if ((intptr_t)h == -1 || !aw_handle_object(h))
            return fail(ERR_INVALID_HANDLE), 0;
        return fail(ERR_INVALID_HANDLE), 0;
    }
    char proc[64], target[4096];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc, target, sizeof target - 1);
    if (n <= 0 || target[0] != '/')
        return fail(ERR_INVALID_HANDLE), 0;
    target[n] = 0;
    char *sfx = strstr(target, " (deleted)");
    if (sfx && sfx[10] == 0)
        *sfx = 0;
    char *w = aw_win_path(target); /* "X:\dir\file" */
    switch (flags & 0xf) {
    case 0: /* VOLUME_NAME_DOS */
        snprintf(out, size, "\\\\?\\%s", w);
        break;
    case 4: /* VOLUME_NAME_NONE */
        snprintf(out, size, "%s", w + 2);
        break;
    case 1: { /* VOLUME_NAME_GUID */
        int idx = (w[0] | 32) - 'a';
        snprintf(out, size, "\\\\?\\Volume{0e8f2a00-0000-0000-0000-0000000000%02x}%s", idx & 0xff, w + 2);
        break;
    }
    case 2: /* VOLUME_NAME_NT */
        snprintf(out, size, "\\Device\\HarddiskVolume%d%s", (w[0] | 32) - 'a' + 1, w + 2);
        break;
    default:
        free(w);
        return fail(ERR_INVALID_PARAMETER), 0;
    }
    free(w);
    return 1;
}

API(kernel32, DWORD, GetFinalPathNameByHandleW, (HANDLE h, WCHAR *buf, DWORD cch, DWORD flags))
{
    char out[4400];
    if (!final_path(h, flags, out, sizeof out))
        return 0;
    return put_wide(out, buf, cch);
}

/* the A form: the same path, with the W form's length convention (chars without the NUL, or the
 * size needed with the NUL when the buffer is too small) */
API(kernel32, DWORD, GetFinalPathNameByHandleA, (HANDLE h, char *buf, DWORD cch, DWORD flags))
{
    char out[4400];
    if (!final_path(h, flags, out, sizeof out))
        return 0;
    DWORD n = (DWORD)strlen(out);
    if (!buf || cch <= n)
        return n + 1;
    memcpy(buf, out, n + 1);
    return n;
}

/* ---- attributes, copy, links ---- */
BOOL WINAPI __aw_kernel32_SetFileAttributesW(const WCHAR *path, DWORD attrs);

API(kernel32, BOOL, SetFileAttributesA, (const char *path, DWORD attrs))
{
    WCHAR *w = path ? aw_u2w(path, -1) : NULL;
    if (!w)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    BOOL r = __aw_kernel32_SetFileAttributesW(w, attrs);
    free(w);
    return r;
}

API(kernel32, BOOL, SetFileAttributesW, (const WCHAR *path, DWORD attrs))
{
    if (!path || !*path)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *u = aw_unix_pathW(path);
    struct stat st;
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (stat(u, &st) != 0) {
        int e = errno;
        free(u);
        return fail(path_err(e)), FALSE;
    }
    /* only FILE_ATTRIBUTE_READONLY has a Unix counterpart: the write bits */
    mode_t m = st.st_mode & 07777;
    mode_t nm = (attrs & 1) ? (m & ~(mode_t)0222) : (m | S_IWUSR);
    BOOL ok = TRUE;
    if (nm != m && chmod(u, nm) != 0) {
        fail(aw_errno_to_win(errno));
        ok = FALSE;
    }
    free(u);
    return ok;
}

/* LPPROGRESS_ROUTINE (CopyFileExW): sizes and byte counts are LARGE_INTEGER values passed by value */
typedef DWORD(WINAPI *COPY_PROGRESS)(int64_t total, int64_t transferred, int64_t stream_total,
                                     int64_t stream_transferred, DWORD stream, DWORD reason, HANDLE src,
                                     HANDLE dst, void *data);
#define CALLBACK_CHUNK_FINISHED 0
#define CALLBACK_STREAM_SWITCH 1
#define PROGRESS_CONTINUE 0
#define PROGRESS_CANCEL 1
#define PROGRESS_STOP 2
#define PROGRESS_QUIET 3
#define ERR_REQUEST_ABORTED 1235

/* an H_FILE handle over a duplicate of fd, so progress callbacks get handles they can query */
static HANDLE wrap_fd(int fd)
{
    int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (d < 0)
        return NULL;
    aw_object *o = aw_object_new(H_FILE);
    aw_obj_set_fd(o, d);
    HANDLE h = aw_handle_alloc(H_FILE, o);
    if (!h) {
        close(d);
        free(o);
    }
    return h;
}

/* Copies src to dst. With a progress routine it is called when the stream starts and after every
 * chunk; PROGRESS_CANCEL removes the destination, PROGRESS_STOP leaves what was copied. A nonzero
 * *cancel aborts the same way as PROGRESS_CANCEL. */
static DWORD copy_files_ex(const char *src, const char *dst, int fail_if_exists, COPY_PROGRESS progress, void *data,
                           const BOOL *cancel)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return path_err(errno);
    struct stat st;
    if (fstat(in, &st) != 0 || S_ISDIR(st.st_mode)) {
        int e = errno;
        close(in);
        return S_ISDIR(st.st_mode) ? ERR_ACCESS_DENIED : aw_errno_to_win(e);
    }
    struct stat dst_st;
    if (stat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
        close(in);
        return ERR_ACCESS_DENIED;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_CLOEXEC | (fail_if_exists ? O_EXCL : O_TRUNC), st.st_mode & 0777);
    if (out < 0) {
        int e = errno;
        close(in);
        return e == EEXIST ? ERR_FILE_EXISTS : path_err(e);
    }
    DWORD err = 0;
    int keep = 0, quiet = 0;
    int64_t total = S_ISREG(st.st_mode) ? (int64_t)st.st_size : 0, done = 0;
    HANDLE hin = progress ? wrap_fd(in) : NULL, hout = progress ? wrap_fd(out) : NULL;
#define REPORT(reason)                                                                                     \
    do {                                                                                                   \
        if (progress && !quiet) {                                                                          \
            DWORD pr = progress(total, done, total, done, 1, (reason), hin, hout, data);                   \
            if (pr == PROGRESS_CANCEL) {                                                                   \
                err = ERR_REQUEST_ABORTED;                                                                 \
            } else if (pr == PROGRESS_STOP) {                                                              \
                err = ERR_REQUEST_ABORTED;                                                                 \
                keep = 1;                                                                                  \
            } else if (pr == PROGRESS_QUIET) {                                                             \
                quiet = 1;                                                                                 \
            }                                                                                              \
        }                                                                                                  \
    } while (0)
    REPORT(CALLBACK_STREAM_SWITCH);
    enum { CHUNK = 65536 };
    char *local = malloc(CHUNK);
    if (!local)
        err = ERR_NOT_ENOUGH_MEMORY;
    while (!err) {
        if (cancel && *cancel) {
            err = ERR_REQUEST_ABORTED;
            break;
        }
        ssize_t r = read(in, local, CHUNK);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            if (r < 0)
                err = aw_errno_to_win(errno);
            break;
        }
        for (ssize_t off = 0; off < r;) {
            ssize_t w = write(out, local + off, (size_t)(r - off));
            if (w < 0 && errno == EINTR)
                continue;
            if (w < 0) {
                err = aw_errno_to_win(errno);
                break;
            }
            off += w;
        }
        if (err)
            break;
        done += r;
        REPORT(CALLBACK_CHUNK_FINISHED);
    }
#undef REPORT
    free(local);
    if (hin)
        __aw_kernel32_CloseHandle(hin);
    if (hout)
        __aw_kernel32_CloseHandle(hout);
    close(in);
    if (!err) { /* like Windows, the copy keeps the source's last-write time */
        struct timespec ts[2] = {st.st_atim, st.st_mtim};
        futimens(out, ts);
    }
    if (close(out) != 0 && !err)
        err = aw_errno_to_win(errno);
    if (err && !keep)
        unlink(dst);
    return err;
}

static DWORD copy_files(const char *src, const char *dst, int fail_if_exists)
{
    return copy_files_ex(src, dst, fail_if_exists, NULL, NULL, NULL);
}

API(kernel32, BOOL, CopyFileW, (const WCHAR *src, const WCHAR *dst, BOOL fail_if_exists))
{
    if (!src || !dst)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *s = aw_unix_pathW(src), *d = aw_unix_pathW(dst);
    DWORD err = s && d ? copy_files(s, d, fail_if_exists) : ERR_INVALID_PARAMETER;
    free(s);
    free(d);
    if (err)
        return fail(err), FALSE;
    return TRUE;
}

/* COPY_FILE_FAIL_IF_EXISTS is 1; the other flags (restartable, symlink and encryption options) do not
 * change how a plain file is copied here */
API(kernel32, BOOL, CopyFileExW, (const WCHAR *src, const WCHAR *dst, COPY_PROGRESS progress, void *data,
                                  const BOOL *cancel, DWORD flags))
{
    if (!src || !dst)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *s = aw_unix_pathW(src), *d = aw_unix_pathW(dst);
    DWORD err = s && d ? copy_files_ex(s, d, (flags & 1) != 0, progress, data, cancel) : ERR_INVALID_PARAMETER;
    free(s);
    free(d);
    if (err)
        return fail(err), FALSE;
    return TRUE;
}

API(kernel32, BOOL, CopyFileExA, (const char *src, const char *dst, COPY_PROGRESS progress, void *data,
                                  const BOOL *cancel, DWORD flags))
{
    WCHAR *s = src ? aw_u2w(src, -1) : NULL;
    WCHAR *d = dst ? aw_u2w(dst, -1) : NULL;
    BOOL ok = __aw_kernel32_CopyFileExW(s, d, progress, data, cancel, flags); /* NULL names: ERROR_INVALID_PARAMETER */
    free(s);
    free(d);
    return ok;
}

/* ---- ANSI forms: the runtime's ANSI strings are UTF-8, so these convert and call the wide form ---- */
API(kernel32, BOOL, GetFileAttributesExA, (const char *name, DWORD level, void *out))
{
    if (!name)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    WCHAR *w = aw_u2w(name, -1);
    if (!w)
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    BOOL ok = __aw_kernel32_GetFileAttributesExW(w, level, out);
    free(w);
    return ok;
}

API(kernel32, BOOL, MoveFileW, (const WCHAR *from, const WCHAR *to))
{
    return __aw_kernel32_MoveFileExW(from, to, 0);
}

API(kernel32, BOOL, GetDiskFreeSpaceExA, (const char *dir, uint64_t *avail, uint64_t *total, uint64_t *freeb))
{
    WCHAR *w = dir ? aw_u2w(dir, -1) : NULL; /* NULL: the disk of the current directory */
    if (dir && !w)
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    BOOL ok = __aw_kernel32_GetDiskFreeSpaceExW(w, avail, total, freeb);
    free(w);
    return ok;
}

/* COPYFILE2_EXTENDED_PARAMETERS: dwSize, dwCopyFlags (COPY_FILE_FAIL_IF_EXISTS = 1), pfCancel, ... */
API(kernel32, HRESULT, CopyFile2, (const WCHAR *src, const WCHAR *dst, const void *params))
{
    DWORD flags = params ? ((const DWORD *)params)[1] : 0;
    const BOOL *cancel = params ? *(BOOL *const *)((const char *)params + 8) : NULL;
    if (cancel && *cancel)
        return HR_WIN32(1235); /* ERROR_REQUEST_ABORTED */
    if (!src || !dst)
        return E_INVALIDARG;
    char *s = aw_unix_pathW(src), *d = aw_unix_pathW(dst);
    DWORD err = s && d ? copy_files(s, d, (flags & 1) != 0) : ERR_INVALID_PARAMETER;
    free(s);
    free(d);
    return err ? HR_WIN32(err) : S_OK;
}

API(kernel32, BOOL, CreateHardLinkW, (const WCHAR *link, const WCHAR *existing, void *sa))
{
    (void)sa;
    if (!link || !existing)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *l = aw_unix_pathW(link), *e = aw_unix_pathW(existing);
    int r = l && e ? linkat(AT_FDCWD, e, AT_FDCWD, l, 0) : -1;
    int er = r ? (l && e ? errno : EINVAL) : 0;
    free(l);
    free(e);
    if (r)
        return fail(er == EEXIST ? ERR_ALREADY_EXISTS : path_err(er)), FALSE;
    return TRUE;
}

API(kernel32, BYTE, CreateSymbolicLinkW, (const WCHAR *link, const WCHAR *target, DWORD flags))
{
    (void)flags; /* SYMBOLIC_LINK_FLAG_DIRECTORY / ALLOW_UNPRIVILEGED_CREATE: no distinction on Unix */
    if (!link || !target || !*link || !*target)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *l = aw_unix_pathW(link), *t8 = aw_w2u(target, -1);
    char *t;
    int absolute = t8 && (t8[0] == '\\' || t8[0] == '/' || (t8[0] && t8[1] == ':'));
    if (absolute) {
        t = aw_unix_path(t8);
    } else {
        t = t8 ? strdup(t8) : NULL;
        for (char *p = t; p && *p; p++)
            if (*p == '\\')
                *p = '/';
    }
    int r = l && t ? symlink(t, l) : -1;
    int er = r ? (l && t ? errno : EINVAL) : 0;
    free(l);
    free(t);
    free(t8);
    if (r)
        return fail(er == EEXIST ? ERR_ALREADY_EXISTS : path_err(er)), FALSE;
    return TRUE;
}

API(kernel32, BOOL, GetDiskFreeSpaceExW, (const WCHAR *dir, uint64_t *avail, uint64_t *total, uint64_t *freeb))
{
    char *u = dir && *dir ? aw_unix_pathW(dir) : strdup(".");
    struct statvfs sv;
    if (!u)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    int r = statvfs(u, &sv), e = errno;
    if (r && dir && dir[0] && dir[1] == ':' && (!dir[2] || ((dir[2] == '\\' || dir[2] == '/') && !dir[3])) &&
        e == ENOENT) { /* a drive root that is created on demand: report the home file system */
        const char *home = getenv("HOME");
        r = statvfs(home && *home ? home : "/", &sv);
    }
    free(u);
    if (r)
        return fail(path_err(e)), FALSE;
    uint64_t fr = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
    if (avail)
        *avail = (uint64_t)sv.f_bavail * fr;
    if (total)
        *total = (uint64_t)sv.f_blocks * fr;
    if (freeb)
        *freeb = (uint64_t)sv.f_bfree * fr;
    return TRUE;
}

/* ---- drives and volumes ---- */
static int drive_exists(int letter)
{
    char root[4] = {(char)letter, ':', '\\', 0};
    char *u = aw_unix_path(root);
    struct stat st;
    int ok = u && stat(u, &st) == 0 && S_ISDIR(st.st_mode);
    free(u);
    return ok;
}

API(kernel32, DWORD, GetLogicalDrives, (void))
{
    DWORD m = 0;
    for (int l = 'A'; l <= 'Z'; l++)
        if (l == 'Z' || drive_exists(l))
            m |= 1u << (l - 'A');
    return m;
}

API(kernel32, DWORD, GetLogicalDriveStringsW, (DWORD cch, WCHAR *buf))
{
    DWORD m = __aw_kernel32_GetLogicalDrives(), n = 0;
    for (int i = 0; i < 26; i++)
        if (m & (1u << i))
            n += 4;
    if (!buf || cch < n + 1)
        return n + 1;
    WCHAR *p = buf;
    for (int i = 0; i < 26; i++)
        if (m & (1u << i)) {
            *p++ = (WCHAR)('A' + i);
            *p++ = ':';
            *p++ = '\\';
            *p++ = 0;
        }
    *p = 0;
    return n;
}

API(kernel32, DWORD, GetLogicalDriveStringsA, (DWORD cch, char *buf))
{
    DWORD m = __aw_kernel32_GetLogicalDrives(), n = 0;
    for (int i = 0; i < 26; i++)
        if (m & (1u << i))
            n += 4;
    if (!buf || cch < n + 1)
        return n + 1;
    char *p = buf;
    for (int i = 0; i < 26; i++)
        if (m & (1u << i)) {
            *p++ = (char)('A' + i);
            *p++ = ':';
            *p++ = '\\';
            *p++ = 0;
        }
    *p = 0;
    return n;
}

API(kernel32, UINT, GetDriveTypeW, (const WCHAR *root))
{
    int letter;
    if (!root) {
        letter = aw_curdir_win[0] ? aw_curdir_win[0] : 'Z';
    } else if (root[0] && root[1] == ':') {
        letter = root[0];
    } else {
        return 1; /* DRIVE_NO_ROOT_DIR: UNC and device names are not drives */
    }
    letter = toupper(letter);
    if (letter < 'A' || letter > 'Z')
        return 1;
    return (letter == 'Z' || drive_exists(letter)) ? 3 : 1; /* DRIVE_FIXED */
}

API(kernel32, UINT, GetDriveTypeA, (const char *root))
{
    if (!root)
        return __aw_kernel32_GetDriveTypeW(NULL);
    WCHAR *w = aw_u2w(root, -1);
    if (!w)
        return 1; /* DRIVE_NO_ROOT_DIR */
    UINT t = __aw_kernel32_GetDriveTypeW(w);
    free(w);
    return t;
}

/* GetVolumeInformation: the volume that holds a drive. Linux volumes have no label, so the label is
 * empty; the serial number is the device number of the drive's directory (the same value
 * GetFileInformationByHandle reports); names are case preserved and stored as UTF-8. The file system
 * name is one a Windows program can meet: FAT32 and exFAT for those Linux file systems, NTFS for every
 * other (programs compare it against the Windows names, and NTFS also reports case-sensitive search). */
#define FILE_CASE_SENSITIVE_SEARCH 0x00000001u
#define FILE_CASE_PRESERVED_NAMES 0x00000002u
#define FILE_UNICODE_ON_DISK 0x00000004u
#define VOLUME_NAME_MAX 255

static const struct {
    uint32_t magic;
    const char *name;
} fs_type_names[] = {
    {0x4d44, "FAT32"}, /* MSDOS_SUPER_MAGIC (vfat) */
    {0x2011BAB0u, "exFAT"},
};

API(kernel32, BOOL, GetVolumeInformationW, (const WCHAR *root, WCHAR *volname, DWORD volsize, DWORD *serial,
                                            DWORD *maxcomp, DWORD *flags, WCHAR *fsname, DWORD fssize))
{
    int letter;
    if (!root) {
        letter = aw_curdir_win[0] ? aw_curdir_win[0] : 'Z';
    } else if (root[0] && root[1] == ':') {
        letter = root[0];
    } else {
        return fail(ERR_INVALID_NAME), FALSE; /* UNC and device names have no drive letter */
    }
    letter = toupper(letter);
    if (letter < 'A' || letter > 'Z' || (letter != 'Z' && !drive_exists(letter)))
        return fail(ERR_PATH_NOT_FOUND), FALSE;
    char dir[4] = {(char)letter, ':', '\\', 0};
    char *u = aw_unix_path(dir);
    struct stat st;
    struct statfs sf;
    if (!u || stat(u, &st) || statfs(u, &sf)) {
        int e = u ? errno : ENOENT;
        free(u);
        return fail(path_err(e)), FALSE;
    }
    free(u);
    const char *fs = "NTFS";
    for (size_t i = 0; i < sizeof fs_type_names / sizeof *fs_type_names; i++)
        if (fs_type_names[i].magic == (uint32_t)sf.f_type)
            fs = fs_type_names[i].name;
    size_t fsl = strlen(fs);
    if (fsname && fssize && fssize < fsl + 1)
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    if (volname && volsize)
        volname[0] = 0;
    if (fsname && fssize) {
        for (size_t i = 0; i <= fsl; i++)
            fsname[i] = (WCHAR)(unsigned char)fs[i];
    }
    if (serial)
        *serial = (DWORD)st.st_dev;
    if (maxcomp)
        *maxcomp = VOLUME_NAME_MAX;
    if (flags) {
        /* FAT names are case insensitive; the other file systems listed here are case sensitive */
        *flags = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK |
                 (sf.f_type == 0x4d44 ? 0 : FILE_CASE_SENSITIVE_SEARCH);
    }
    return TRUE;
}

/* the ANSI form copies the wide result out, with the byte count the buffer must hold */
static BOOL wide_result_to_a(const WCHAR *w, char *out, DWORD cch)
{
    char *u = aw_w2u(w, -1);
    if (!u)
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    size_t n = strlen(u);
    BOOL ok = n < cch;
    if (ok)
        memcpy(out, u, n + 1);
    else
        fail(ERR_INSUFFICIENT_BUFFER);
    free(u);
    return ok;
}

API(kernel32, BOOL, GetVolumeInformationA, (const char *root, char *volname, DWORD volsize, DWORD *serial,
                                            DWORD *maxcomp, DWORD *flags, char *fsname, DWORD fssize))
{
    WCHAR *wroot = NULL, *wvol = NULL, *wfs = NULL;
    if (root && !(wroot = aw_u2w(root, -1)))
        return fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    if (volname && volsize && !(wvol = calloc(volsize, sizeof(WCHAR))))
        return free(wroot), fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    if (fsname && fssize && !(wfs = calloc(fssize, sizeof(WCHAR))))
        return free(wroot), free(wvol), fail(ERR_NOT_ENOUGH_MEMORY), FALSE;
    BOOL ok = __aw_kernel32_GetVolumeInformationW(wroot, wvol, volsize, serial, maxcomp, flags, wfs, fssize);
    if (ok && wvol)
        ok = wide_result_to_a(wvol, volname, volsize);
    if (ok && wfs)
        ok = wide_result_to_a(wfs, fsname, fssize);
    free(wroot);
    free(wvol);
    free(wfs);
    return ok;
}

API(kernel32, BOOL, GetVolumePathNameW, (const WCHAR *file, WCHAR *buf, DWORD cch))
{
    if (!file || !buf)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    WCHAR full[1024];
    DWORD n = __aw_kernel32_GetFullPathNameW(file, 1024, full, NULL);
    if (!n || n >= 1024)
        return fail(n ? ERR_FILENAME_EXCED_RANGE : aw_get_last_error()), FALSE;
    WCHAR *p = full;
    if (!memcmp(p, (WCHAR[]){'\\', '\\', '?', '\\'}, 8) || !memcmp(p, (WCHAR[]){'\\', '\\', '.', '\\'}, 8))
        p += 4;
    DWORD len;
    if (p[0] && p[1] == ':') {
        len = 3;
    } else if (p[0] == '\\' && p[1] == '\\') { /* \\server\share\ */
        DWORD seen = 0;
        len = 2;
        while (p[len] && seen < 2) {
            if (p[len] == '\\')
                seen++;
            if (seen < 2)
                len++;
        }
        len++;
    } else {
        len = 1;
    }
    if (cch < len + 1)
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    memcpy(buf, p, len * sizeof(WCHAR));
    if (len == 3 && buf[2] != '\\')
        buf[2] = '\\';
    buf[len] = 0;
    return TRUE;
}

static void volume_name(int letter, char *out, size_t n)
{
    snprintf(out, n, "\\\\?\\Volume{0e8f2a00-0000-0000-0000-0000000000%02x}\\", (toupper(letter) - 'A') & 0xff);
}

static int volume_letter(const WCHAR *name)
{
    char *u = aw_w2u(name, -1);
    int letter = -1;
    const char *p = u ? strstr(u, "-0000000000") : NULL;
    if (p && strlen(p) >= 13) {
        int idx = (int)strtol((char[]){p[11], p[12], 0}, NULL, 16);
        if (idx >= 0 && idx < 26 && !strncmp(u, "\\\\?\\Volume{", 11))
            letter = 'A' + idx;
    }
    free(u);
    return letter;
}

#define VOLFIND_MAGIC 0x564f4c46u
struct volfind {
    DWORD magic;
    int next; /* next letter index to examine */
};

API(kernel32, BOOL, FindNextVolumeW, (HANDLE h, WCHAR *name, DWORD cch))
{
    struct volfind *f = h;
    if (!f || h == INVALID_HANDLE_VALUE || f->magic != VOLFIND_MAGIC)
        return fail(ERR_INVALID_HANDLE), FALSE;
    while (f->next < 26) {
        int l = 'A' + f->next++;
        if (l != 'Z' && !drive_exists(l))
            continue;
        char v[96];
        volume_name(l, v, sizeof v);
        if (cch < strlen(v) + 1)
            return fail(ERR_FILENAME_EXCED_RANGE), FALSE;
        aw_u2w_buf(v, -1, name, (int)cch);
        name[strlen(v)] = 0;
        return TRUE;
    }
    return fail(ERR_NO_MORE_FILES), FALSE;
}

API(kernel32, HANDLE, FindFirstVolumeW, (WCHAR *name, DWORD cch))
{
    struct volfind *f = calloc(1, sizeof *f);
    if (!f)
        return fail(ERR_NOT_ENOUGH_MEMORY), INVALID_HANDLE_VALUE;
    f->magic = VOLFIND_MAGIC;
    if (!__aw_kernel32_FindNextVolumeW(f, name, cch)) {
        free(f);
        return INVALID_HANDLE_VALUE;
    }
    return f;
}

API(kernel32, BOOL, FindVolumeClose, (HANDLE h))
{
    struct volfind *f = h;
    if (!f || h == INVALID_HANDLE_VALUE || f->magic != VOLFIND_MAGIC)
        return fail(ERR_INVALID_HANDLE), FALSE;
    f->magic = 0;
    free(f);
    return TRUE;
}

API(kernel32, BOOL, GetVolumePathNamesForVolumeNameW, (const WCHAR *vol, WCHAR *buf, DWORD cch, DWORD *needed))
{
    int l = vol ? volume_letter(vol) : -1;
    if (l < 0 || !(l == 'Z' || drive_exists(l)))
        return fail(ERR_FILE_NOT_FOUND), FALSE;
    if (needed)
        *needed = 5; /* "X:\" NUL NUL */
    if (!buf || cch < 5)
        return fail(ERR_MORE_DATA), FALSE;
    buf[0] = (WCHAR)l;
    buf[1] = ':';
    buf[2] = '\\';
    buf[3] = 0;
    buf[4] = 0;
    return TRUE;
}

API(kernel32, BOOL, GetVolumeNameForVolumeMountPointW, (const WCHAR *mp, WCHAR *buf, DWORD cch))
{
    if (!mp || !mp[0] || mp[1] != ':' || mp[2] != '\\' || mp[3])
        return fail(ERR_INVALID_NAME), FALSE;
    int l = toupper(mp[0]);
    if (!(l == 'Z' || (l >= 'A' && l <= 'Y' && drive_exists(l))))
        return fail(ERR_FILE_NOT_FOUND), FALSE;
    char v[96];
    volume_name(l, v, sizeof v);
    if (cch < strlen(v) + 1)
        return fail(ERR_FILENAME_EXCED_RANGE), FALSE;
    aw_u2w_buf(v, -1, buf, (int)cch);
    buf[strlen(v)] = 0;
    return TRUE;
}

API(kernel32, BOOL, NeedCurrentDirectoryForExePathW, (const WCHAR *exe))
{
    (void)exe;
    const char *v = getenv("NoDefaultCurrentDirectoryInExePath");
    return v ? FALSE : TRUE;
}

/* ---- PathCch ---- */
/* length of the root of a path (drive, UNC share, \\?\ forms, or a lone backslash); 0 when none */
static size_t root_len(const WCHAR *p)
{
    size_t n = 0;
    if (p[0] == '\\' && p[1] == '\\' && (p[2] == '?' || p[2] == '.') && p[3] == '\\') {
        n = 4;
        if (p[n] && p[n + 1] == ':')
            return p[n + 2] == '\\' ? n + 3 : n + 2;
        if ((p[n] | 32) == 'u' && (p[n + 1] | 32) == 'n' && (p[n + 2] | 32) == 'c' && p[n + 3] == '\\') {
            n += 4;
            int seen = 0;
            while (p[n] && seen < 2) {
                if (p[n] == '\\')
                    seen++;
                n++;
            }
            return n;
        }
        return n;
    }
    if (p[0] == '\\' && p[1] == '\\') { /* \\server\share\ */
        int seen = 0;
        n = 2;
        while (p[n] && seen < 2) {
            if (p[n] == '\\')
                seen++;
            n++;
        }
        return n;
    }
    if (p[0] && p[1] == ':')
        return p[2] == '\\' ? 3 : 0; /* C:foo has no root in the PathCch sense */
    if (p[0] == '\\')
        return 1;
    return 0;
}

API(kernel32, HRESULT, PathCchSkipRoot, (const WCHAR *path, const WCHAR **end))
{
    if (!path || !end)
        return E_INVALIDARG;
    size_t n = root_len(path);
    if (!n)
        return E_INVALIDARG;
    *end = path + n;
    return S_OK;
}

/* canonical form of path (slashes made backslashes, "." and ".." resolved, no repeated
 * separators) into out, which holds cap chars; returns its length */
static size_t canonicalize(const WCHAR *path, WCHAR *out, size_t cap)
{
    size_t rl = root_len(path), n = 0, plen = aw_wcslen(path);
    for (size_t i = 0; i < rl && n + 1 < cap; i++)
        out[n++] = path[i] == '/' ? '\\' : path[i];
    size_t floor = n; /* the root is never popped */
    const WCHAR *p = path + rl;
    while (*p) {
        while (*p == '\\' || *p == '/')
            p++;
        if (!*p)
            break;
        const WCHAR *s = p;
        while (*p && *p != '\\' && *p != '/')
            p++;
        size_t len = (size_t)(p - s);
        if (len == 1 && s[0] == '.')
            continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            while (n > floor && out[n - 1] != '\\')
                n--;
            if (n > floor)
                n--; /* the separator before the popped component */
            continue;
        }
        if (n && out[n - 1] != '\\' && n + 1 < cap)
            out[n++] = '\\';
        for (size_t i = 0; i < len && n + 1 < cap; i++)
            out[n++] = s[i];
    }
    if (n > floor && plen && (path[plen - 1] == '\\' || path[plen - 1] == '/') && n + 1 < cap)
        out[n++] = '\\';
    out[n] = 0;
    return n;
}

API(kernel32, HRESULT, PathCchCombineEx, (WCHAR *out, size_t cch, const WCHAR *p1, const WCHAR *p2, ULONG flags))
{
    if (!out || !cch || (!p1 && !p2))
        return E_INVALIDARG;
    size_t l1 = p1 ? aw_wcslen(p1) : 0, l2 = p2 ? aw_wcslen(p2) : 0;
    if (l1 > 32767 || l2 > 32767)
        return HR_WIN32(ERR_FILENAME_EXCED_RANGE);
    WCHAR *joined = malloc((l1 + l2 + 4) * sizeof(WCHAR));
    if (!joined)
        return E_OUTOFMEMORY;
    size_t n = 0;
    if (!l2) {
        memcpy(joined, p1, l1 * sizeof(WCHAR));
        n = l1;
    } else if (!l1 || root_len(p2) > 1) { /* p2 is fully qualified, or there is no p1 */
        memcpy(joined, p2, l2 * sizeof(WCHAR));
        n = l2;
    } else {
        size_t keep = l1;
        if (p2[0] == '\\' || p2[0] == '/') { /* rooted p2: p1's drive or share, then p2 */
            keep = root_len(p1);
            while (keep && (p1[keep - 1] == '\\' || p1[keep - 1] == '/'))
                keep--;
        }
        memcpy(joined, p1, keep * sizeof(WCHAR));
        n = keep;
        if (n && joined[n - 1] != '\\' && joined[n - 1] != '/' && p2[0] != '\\' && p2[0] != '/')
            joined[n++] = '\\';
        memcpy(joined + n, p2, l2 * sizeof(WCHAR));
        n += l2;
    }
    joined[n] = 0;
    WCHAR *tmp = malloc((n + 4) * sizeof(WCHAR));
    if (!tmp) {
        free(joined);
        return E_OUTOFMEMORY;
    }
    size_t cn = canonicalize(joined, tmp, n + 3);
    free(joined);
    HRESULT hr = S_OK;
    if (cn >= 260 && !(flags & 1 /* PATHCCH_ALLOW_LONG_PATHS */))
        hr = HR_WIN32(ERR_FILENAME_EXCED_RANGE);
    else if (cn + 1 > cch)
        hr = STRSAFE_E_INSUFFICIENT_BUFFER;
    else
        memcpy(out, tmp, (cn + 1) * sizeof(WCHAR));
    if (hr != S_OK)
        out[0] = 0;
    free(tmp);
    return hr;
}

/* ---- named file mappings (page-file backed) ----
 * A named mapping is a file in /dev/shm. Every holder keeps flock(LOCK_SH) on it, so an exclusive
 * try-lock succeeding means no one holds the mapping any more: the file is stale and is reset. */
static char *shm_path(const WCHAR *name)
{
    char *u = aw_w2u(name, -1);
    if (!u)
        return NULL;
    char *p = u;
    if (!strncasecmp(p, "Global\\", 7))
        p += 7;
    else if (!strncasecmp(p, "Local\\", 6))
        p += 6;
    char path[512];
    int n = snprintf(path, sizeof path, "/dev/shm/anywin-map-%u-", (unsigned)getuid());
    for (; *p && n < (int)sizeof path - 1; p++)
        path[n++] = (*p == '\\' || *p == '/' || *p == ':') ? '_' : *p;
    path[n] = 0;
    free(u);
    return strdup(path);
}

static HANDLE mapping_handle(int fd, uint64_t size)
{
    aw_object *o = aw_object_new(H_MAPPING);
    aw_obj_set_fd(o, fd);
    *aw_obj_ext(o) = (void *)(uintptr_t)size;
    HANDLE h = aw_handle_alloc(H_MAPPING, o);
    if (!h) {
        close(fd);
        free(o);
        return NULL;
    }
    return h;
}

/* CreateFileMappingW with a name and no file; NULL with last error set on failure */
HANDLE aw_named_mapping_create(uint64_t size, const WCHAR *name)
{
    char *path = shm_path(name);
    if (!path || !size)
        return free(path), (HANDLE)(uintptr_t)fail(ERR_INVALID_PARAMETER);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    free(path);
    if (fd < 0)
        return (HANDLE)(uintptr_t)fail(aw_errno_to_win(errno));
    DWORD err = 0;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) { /* nobody else holds it: fresh object */
        if (ftruncate(fd, 0) != 0 || ftruncate(fd, (off_t)size) != 0) {
            err = aw_errno_to_win(errno);
        }
        flock(fd, LOCK_SH);
    } else if (errno == EWOULDBLOCK) { /* alive: this is another handle to the existing mapping */
        flock(fd, LOCK_SH);
        struct stat st;
        fstat(fd, &st);
        size = (uint64_t)st.st_size;
        err = ERR_ALREADY_EXISTS;
    } else {
        err = aw_errno_to_win(errno);
        close(fd);
        return (HANDLE)(uintptr_t)fail(err);
    }
    if (err && err != ERR_ALREADY_EXISTS) {
        close(fd);
        return (HANDLE)(uintptr_t)fail(err);
    }
    HANDLE h = mapping_handle(fd, size);
    aw_set_last_error(h ? err : ERR_NOT_ENOUGH_MEMORY);
    return h;
}

API(kernel32, HANDLE, OpenFileMappingW, (DWORD access, BOOL inherit, const WCHAR *name))
{
    (void)access;
    (void)inherit;
    if (!name || !*name)
        return (HANDLE)(uintptr_t)fail(ERR_INVALID_PARAMETER);
    char *path = shm_path(name);
    if (!path)
        return (HANDLE)(uintptr_t)fail(ERR_INVALID_PARAMETER);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    free(path);
    if (fd < 0)
        return (HANDLE)(uintptr_t)fail(path_err(errno));
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) { /* no holder: the file is left over from a closed mapping */
        flock(fd, LOCK_UN);
        close(fd);
        return (HANDLE)(uintptr_t)fail(ERR_FILE_NOT_FOUND);
    }
    flock(fd, LOCK_SH);
    struct stat st;
    fstat(fd, &st);
    HANDLE h = mapping_handle(fd, (uint64_t)st.st_size);
    if (!h)
        return (HANDLE)(uintptr_t)fail(ERR_NOT_ENOUGH_MEMORY);
    return h;
}

API(kernel32, HANDLE, OpenFileMappingA, (DWORD access, BOOL inherit, const char *name))
{
    WCHAR *w = name ? aw_u2w(name, -1) : NULL;
    HANDLE h = __aw_kernel32_OpenFileMappingW(access, inherit, w); /* NULL name: ERROR_INVALID_PARAMETER */
    free(w);
    return h;
}
