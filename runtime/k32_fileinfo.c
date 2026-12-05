/* anywin runtime - kernel32 GetFileInformationByHandleEx / SetFileInformationByHandle.
 *
 * Every FILE_INFO_BY_HANDLE_CLASS is answered, with the structures laid out as Win32 lays them out
 * on x86-64 and on x86 (LONGLONG is 8-aligned on both, see aw.h; FILE_RENAME_INFO holds a HANDLE),
 * and with the last errors Windows gives:
 *   - a class out of range, a query of a set-only class or a set of a query-only class:
 *     ERROR_INVALID_PARAMETER;
 *   - a buffer smaller than the class's fixed structure: ERROR_BAD_LENGTH;
 *   - a name (FileNameInfo, FileNormalizedNameInfo, FileStreamInfo, the first directory entry) that
 *     does not fit: ERROR_MORE_DATA, with the fixed part and as much of the name as fits written;
 *   - FileStreamInfo of a directory (no data stream): ERROR_HANDLE_EOF;
 *   - a directory class on a handle that is not a directory: ERROR_INVALID_PARAMETER, and
 *     ERROR_NO_MORE_FILES once its entries are exhausted.
 *
 * Directory classes (FileIdBothDirectoryInfo, FileFullDirectoryInfo, FileIdExtdDirectoryInfo and
 * their Restart forms) take a snapshot of the directory, in the order FindFirstFile uses, on the
 * first call (or a Restart call) and hand out as many entries as fit in each call; an entry that
 * does not fit is kept for the next call. The scan position belongs to the handle and is released
 * when the handle is closed.
 *
 * Linux keeps no creation time: CreationTime is the status change time, as in
 * GetFileInformationByHandle and FindFirstFile, and setting it (or ChangeTime) is accepted and
 * ignored. Only FILE_ATTRIBUTE_READONLY has a Unix counterpart (the write bits of a file). A
 * delete disposition, as FILE_FLAG_DELETE_ON_CLOSE, removes the name when this handle is closed. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <linux/falloc.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/stat.h>
#include <unistd.h>

#define ERR_INVALID_FUNCTION 1
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_NOT_SAME_DEVICE 17
#define ERR_NO_MORE_FILES 18
#define ERR_BAD_LENGTH 24
#define ERR_HANDLE_EOF 38
#define ERR_NOT_SUPPORTED 50
#define ERR_INVALID_PARAMETER 87
#define ERR_DIR_NOT_EMPTY 145
#define ERR_ALREADY_EXISTS 183
#define ERR_MORE_DATA 234
#define ERR_NOACCESS 998

#define FILE_ATTRIBUTE_READONLY 0x1
#define FILE_ATTRIBUTE_DIRECTORY 0x10

#define FT_EPOCH_SECS 11644473600ull

/* FILE_INFO_BY_HANDLE_CLASS */
enum {
    FileBasicInfo,
    FileStandardInfo,
    FileNameInfo,
    FileRenameInfo,
    FileDispositionInfo,
    FileAllocationInfo,
    FileEndOfFileInfo,
    FileStreamInfo,
    FileCompressionInfo,
    FileAttributeTagInfo,
    FileIdBothDirectoryInfo,
    FileIdBothDirectoryRestartInfo,
    FileIoPriorityHintInfo,
    FileRemoteProtocolInfo,
    FileFullDirectoryInfo,
    FileFullDirectoryRestartInfo,
    FileStorageInfo,
    FileAlignmentInfo,
    FileIdInfo,
    FileIdExtdDirectoryInfo,
    FileIdExtdDirectoryRestartInfo,
    FileDispositionInfoEx,
    FileRenameInfoEx,
    FileCaseSensitiveInfo,
    FileNormalizedNameInfo,
    MaximumFileInfoByHandleClass
};

/* ---- the Win32 structures (same layout on x86-64 and x86 unless a HANDLE is involved) ---- */
typedef struct {
    LONGLONG CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
    DWORD FileAttributes;
} FILE_BASIC_INFO_;

typedef struct {
    LONGLONG AllocationSize, EndOfFile;
    DWORD NumberOfLinks;
    BYTE DeletePending, Directory;
} FILE_STANDARD_INFO_;

typedef struct {
    DWORD FileNameLength;
    WCHAR FileName[1];
} FILE_NAME_INFO_;

typedef struct {
    union {
        BYTE ReplaceIfExists; /* FileRenameInfo */
        DWORD Flags;          /* FileRenameInfoEx */
    } u;
    HANDLE RootDirectory;
    DWORD FileNameLength;
    WCHAR FileName[1];
} FILE_RENAME_INFO_;

typedef struct {
    DWORD NextEntryOffset, StreamNameLength;
    LONGLONG StreamSize, StreamAllocationSize;
    WCHAR StreamName[1];
} FILE_STREAM_INFO_;

typedef struct {
    LONGLONG CompressedFileSize;
    WORD CompressionFormat;
    BYTE CompressionUnitShift, ChunkShift, ClusterShift, Reserved[3];
} FILE_COMPRESSION_INFO_;

typedef struct {
    DWORD FileAttributes, ReparseTag;
} FILE_ATTRIBUTE_TAG_INFO_;

typedef struct {
    DWORD LogicalBytesPerSector, PhysicalBytesPerSectorForAtomicity, PhysicalBytesPerSectorForPerformance,
        FileSystemEffectivePhysicalBytesPerSectorForAtomicity, Flags, ByteOffsetForSectorAlignment,
        ByteOffsetForPartitionAlignment;
} FILE_STORAGE_INFO_;

typedef struct {
    ULONGLONG VolumeSerialNumber;
    BYTE FileId[16];
} FILE_ID_INFO_;

/* the fields every directory entry starts with (68 bytes: inlined, a struct of them would be padded) */
#define DIR_ENTRY_HEAD_FIELDS                                                                              \
    DWORD NextEntryOffset, FileIndex;                                                                      \
    LONGLONG CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize;           \
    DWORD FileAttributes, FileNameLength, EaSize

typedef struct {
    DIR_ENTRY_HEAD_FIELDS;
} DIR_ENTRY_HEAD; /* only for the head fields; its sizeof is not that of any entry */

typedef struct {
    DIR_ENTRY_HEAD_FIELDS;
    WCHAR FileName[1];
} FILE_FULL_DIR_INFO_;

typedef struct {
    DIR_ENTRY_HEAD_FIELDS;
    BYTE ShortNameLength;
    WCHAR ShortName[12];
    LONGLONG FileId;
    WCHAR FileName[1];
} FILE_ID_BOTH_DIR_INFO_;

typedef struct {
    DIR_ENTRY_HEAD_FIELDS;
    DWORD ReparsePointTag;
    BYTE FileId[16];
    WCHAR FileName[1];
} FILE_ID_EXTD_DIR_INFO_;

_Static_assert(sizeof(FILE_BASIC_INFO_) == 40, "FILE_BASIC_INFO");
_Static_assert(sizeof(FILE_STANDARD_INFO_) == 24, "FILE_STANDARD_INFO");
_Static_assert(sizeof(FILE_NAME_INFO_) == 8, "FILE_NAME_INFO");
_Static_assert(sizeof(FILE_RENAME_INFO_) == (sizeof(void *) == 8 ? 24 : 16), "FILE_RENAME_INFO");
_Static_assert(offsetof(FILE_RENAME_INFO_, FileName) == (sizeof(void *) == 8 ? 20 : 12), "FILE_RENAME_INFO");
_Static_assert(sizeof(FILE_STREAM_INFO_) == 32 && offsetof(FILE_STREAM_INFO_, StreamName) == 24, "FILE_STREAM_INFO");
_Static_assert(sizeof(FILE_COMPRESSION_INFO_) == 16, "FILE_COMPRESSION_INFO");
_Static_assert(sizeof(FILE_STORAGE_INFO_) == 28, "FILE_STORAGE_INFO");
_Static_assert(sizeof(FILE_ID_INFO_) == 24, "FILE_ID_INFO");
_Static_assert(offsetof(FILE_FULL_DIR_INFO_, FileName) == 68 && sizeof(FILE_FULL_DIR_INFO_) == 72, "FILE_FULL_DIR_INFO");
_Static_assert(offsetof(FILE_ID_BOTH_DIR_INFO_, FileId) == 96 && offsetof(FILE_ID_BOTH_DIR_INFO_, FileName) == 104 &&
                   sizeof(FILE_ID_BOTH_DIR_INFO_) == 112,
               "FILE_ID_BOTH_DIR_INFO");
_Static_assert(offsetof(FILE_ID_EXTD_DIR_INFO_, FileId) == 72 && offsetof(FILE_ID_EXTD_DIR_INFO_, FileName) == 88 &&
                   sizeof(FILE_ID_EXTD_DIR_INFO_) == 96,
               "FILE_ID_EXTD_DIR_INFO");

/* ---- helpers ---------------------------------------------------------------- */
static BOOL fail(DWORD err)
{
    aw_set_last_error(err);
    return FALSE;
}

static LONGLONG ft_of(struct timespec ts)
{
    return (LONGLONG)(((uint64_t)ts.tv_sec + FT_EPOCH_SECS) * 10000000ull + (uint64_t)ts.tv_nsec / 100u);
}

static struct timespec ts_of(LONGLONG t)
{
    struct timespec ts;
    ts.tv_sec = (time_t)((uint64_t)t / 10000000ull) - (time_t)FT_EPOCH_SECS;
    ts.tv_nsec = (long)(((uint64_t)t % 10000000ull) * 100u);
    return ts;
}

/* the cluster-rounded allocation NTFS reports; directories report none */
static LONGLONG alloc_of(const struct stat *st)
{
    if (S_ISDIR(st->st_mode))
        return 0;
    return (LONGLONG)(((uint64_t)st->st_blocks * 512 + 4095) / 4096 * 4096);
}

static const char *base_name(const char *path)
{
    const char *s = path ? strrchr(path, '/') : NULL;
    return s ? s + 1 : path;
}

/* the handle's current Unix path (it follows renames by other processes), malloc'd */
static char *fd_path(aw_object *o)
{
    char proc[64], target[4096];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", aw_obj_fd(o));
    ssize_t n = readlink(proc, target, sizeof target - 1);
    if (n > 0 && target[0] == '/') {
        target[n] = 0;
        char *sfx = strstr(target, " (deleted)");
        if (sfx && sfx[10] == 0)
            *sfx = 0;
        return strdup(target);
    }
    char **p = aw_obj_path(o);
    return *p ? strdup(*p) : NULL;
}

static int fd_writable(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fl >= 0 && (fl & O_ACCMODE) != O_RDONLY;
}

/* copies a UTF-8 name as UTF-16 into dst (cap bytes); returns its full length in bytes */
static DWORD put_name(const char *name, WCHAR *dst, DWORD cap)
{
    WCHAR *w = aw_u2w(name, -1);
    if (!w)
        return 0;
    DWORD bytes = (DWORD)(aw_wcslen(w) * sizeof(WCHAR));
    memcpy(dst, w, (bytes < cap ? bytes : cap) & ~1u);
    free(w);
    return bytes;
}

/* ---- directory scans ---------------------------------------------------------- */
extern char **aw_dir_list(const char *dir, size_t *count); /* msvcrt2.c: NTFS order, "." and ".." included */

static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dir_scan {
    struct dir_scan *next;
    aw_object *obj;
    char **names;
    size_t n, pos;
} *scans;

static void scan_free_names(struct dir_scan *s)
{
    for (size_t i = 0; i < s->n; i++)
        free(s->names[i]);
    free(s->names);
    s->names = NULL;
    s->n = s->pos = 0;
}

/* CloseHandle of a file handle: drops its directory scan (declared in k32.h) */
void aw_dirscan_release(aw_object *o)
{
    /* most handles never scan: no lock on that path (a scan of o was made before o's close) */
    if (!__atomic_load_n(&scans, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&scan_lock);
    for (struct dir_scan **pp = &scans; *pp; pp = &(*pp)->next)
        if ((*pp)->obj == o) {
            struct dir_scan *s = *pp;
            *pp = s->next;
            scan_free_names(s);
            free(s);
            break;
        }
    pthread_mutex_unlock(&scan_lock);
}

/* Directory entry layouts, by NT FILE_INFORMATION_CLASS (the Win32 directory classes are three of
 * them): where the name starts and the size of the fixed structure. Every class but FileNames
 * starts with the 68-byte head, FileDirectoryInformation without its EaSize. */
#define NT_FileDirectoryInformation 1
#define NT_FileFullDirectoryInformation 2
#define NT_FileBothDirectoryInformation 3
#define NT_FileNamesInformation 12
#define NT_FileIdBothDirectoryInformation 37
#define NT_FileIdFullDirectoryInformation 38
#define NT_FileIdExtdDirectoryInformation 60

static int dir_layout(DWORD ntcls, size_t *name_off, size_t *min)
{
    switch (ntcls) {
    case NT_FileDirectoryInformation: *name_off = 64, *min = 72; return 1;
    case NT_FileFullDirectoryInformation: *name_off = offsetof(FILE_FULL_DIR_INFO_, FileName), *min = sizeof(FILE_FULL_DIR_INFO_); return 1;
    case NT_FileBothDirectoryInformation: *name_off = 94, *min = 96; return 1;
    case NT_FileNamesInformation: *name_off = 12, *min = 16; return 1;
    case NT_FileIdBothDirectoryInformation: *name_off = offsetof(FILE_ID_BOTH_DIR_INFO_, FileName), *min = sizeof(FILE_ID_BOTH_DIR_INFO_); return 1;
    case NT_FileIdFullDirectoryInformation: *name_off = 80, *min = 88; return 1;
    case NT_FileIdExtdDirectoryInformation: *name_off = offsetof(FILE_ID_EXTD_DIR_INFO_, FileName), *min = sizeof(FILE_ID_EXTD_DIR_INFO_); return 1;
    }
    return 0;
}

/* fills one entry of NT class ntcls at e (room bytes); returns the entry's full size, or 0 when the
 * fixed part fits but the name does not (the fixed part and the part of the name that fits are
 * written; *need is the size the entry wants) */
static size_t fill_entry(DWORD ntcls, int dirfd, const char *name, BYTE *e, size_t room, size_t *need)
{
    size_t name_off, min;
    dir_layout(ntcls, &name_off, &min);
    struct stat st;
    int have = fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
    memset(e, 0, name_off);
    DWORD bytes = put_name(name, (WCHAR *)(e + name_off), (DWORD)(room - name_off));
    *need = name_off + bytes;
    if (ntcls == NT_FileNamesInformation) {
        memcpy(e + 8, &bytes, sizeof bytes); /* NextEntryOffset, FileIndex, FileNameLength, FileName */
        return *need <= room ? *need : 0;
    }
    DIR_ENTRY_HEAD *h = (DIR_ENTRY_HEAD *)e;
    if (have) {
        h->CreationTime = ft_of(st.st_ctim);
        h->LastAccessTime = ft_of(st.st_atim);
        h->LastWriteTime = ft_of(st.st_mtim);
        h->ChangeTime = ft_of(st.st_ctim);
        h->EndOfFile = S_ISDIR(st.st_mode) ? 0 : (LONGLONG)st.st_size;
        h->AllocationSize = alloc_of(&st);
        h->FileAttributes = aw_stat_attrs(&st, name);
    } else {
        h->FileAttributes = 0x80; /* FILE_ATTRIBUTE_NORMAL: removed since the snapshot */
    }
    h->FileNameLength = bytes;
    uint64_t ino = have ? (uint64_t)st.st_ino : 0;
    if (ntcls == NT_FileIdBothDirectoryInformation)
        ((FILE_ID_BOTH_DIR_INFO_ *)e)->FileId = (LONGLONG)ino;
    else if (ntcls == NT_FileIdFullDirectoryInformation)
        memcpy(e + 72, &ino, sizeof ino);
    else if (ntcls == NT_FileIdExtdDirectoryInformation)
        memcpy(((FILE_ID_EXTD_DIR_INFO_ *)e)->FileId, &ino, sizeof ino);
    return *need <= room ? *need : 0;
}

/* Windows wildcard (UTF-8) -> fnmatch pattern; "*.*" and "" match everything, '[' is literal */
static char *mask_pattern(const char *mask)
{
    char *fp = malloc(strlen(mask) * 3 + 2);
    if (!fp)
        return NULL;
    size_t o = 0;
    if (!*mask || !strcmp(mask, "*.*"))
        fp[o++] = '*';
    else
        for (const char *p = mask; *p; p++) {
            if (*p == '[')
                o += (size_t)sprintf(fp + o, "[[]");
            else
                fp[o++] = *p;
        }
    fp[o] = 0;
    return fp;
}

/* The directory scan of handle o, shared by GetFileInformationByHandleEx's directory classes and
 * NtQueryDirectoryFile (declared in k32.h): fills buf with as many entries of NT class ntcls as fit
 * (only one when single), taking a new snapshot on the first call or when restart is set. mask
 * (UTF-8 Windows wildcard, NULL: every name) is kept from the call that takes the snapshot, as
 * NTFS keeps the first call's FileName. *written is the bytes used. */
int aw_dir_query(aw_object *o, DWORD ntcls, BYTE *buf, size_t size, int restart, int single, const char *mask,
                 size_t *written)
{
    *written = 0;
    size_t name_off, min;
    if (!dir_layout(ntcls, &name_off, &min))
        return AW_DIRQ_BAD_CLASS;
    int fd = aw_obj_fd(o);
    struct stat st;
    if (fstat(fd, &st) != 0)
        return AW_DIRQ_ERRNO;
    if (!S_ISDIR(st.st_mode))
        return AW_DIRQ_NOT_DIR;
    if (size < min)
        return AW_DIRQ_SMALL;
    if (!buf)
        return AW_DIRQ_FAULT;

    pthread_mutex_lock(&scan_lock);
    struct dir_scan *s = scans;
    while (s && s->obj != o)
        s = s->next;
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) {
            pthread_mutex_unlock(&scan_lock);
            return AW_DIRQ_NOMEM;
        }
        s->obj = o;
        s->next = scans;
        __atomic_store_n(&scans, s, __ATOMIC_RELEASE);
        restart = 1;
    }
    int first = 0;
    if (restart) {
        scan_free_names(s);
        char dir[64];
        snprintf(dir, sizeof dir, "/proc/self/fd/%d", fd);
        s->names = aw_dir_list(dir, &s->n);
        if (!s->names) {
            int e = errno;
            s->n = 0;
            pthread_mutex_unlock(&scan_lock);
            errno = e;
            return AW_DIRQ_ERRNO;
        }
        if (mask) { /* keep only the matching names */
            char *pat = mask_pattern(mask);
            size_t k = 0;
            for (size_t i = 0; i < s->n; i++) {
                if (pat && fnmatch(pat, s->names[i], FNM_CASEFOLD | FNM_NOESCAPE) == 0)
                    s->names[k++] = s->names[i];
                else
                    free(s->names[i]);
            }
            s->n = k;
            free(pat);
        }
        first = 1;
    }
    int r = AW_DIRQ_OK;
    size_t off = 0, prev = (size_t)-1, last = 0;
    while (s->pos < s->n) {
        size_t need, got = fill_entry(ntcls, fd, s->names[s->pos], buf + off, size - off, &need);
        if (!got) {
            if (prev == (size_t)-1) { /* not even the first entry: it stays for a larger buffer */
                r = AW_DIRQ_PARTIAL;
                off = size;
            }
            break;
        }
        if (prev != (size_t)-1)
            *(DWORD *)(buf + prev) = (DWORD)(off - prev); /* NextEntryOffset */
        prev = off;
        last = got;
        s->pos++;
        off += (got + 7) & ~(size_t)7;
        if (single || off + min > size)
            break;
    }
    if (r == AW_DIRQ_OK && prev == (size_t)-1)
        r = first && s->n == 0 ? AW_DIRQ_NO_MATCH : AW_DIRQ_NO_MORE;
    else if (r == AW_DIRQ_OK)
        off = prev + last; /* the last entry is not padded */
    pthread_mutex_unlock(&scan_lock);
    *written = off;
    return r;
}

static BOOL query_directory(aw_object *o, DWORD cls, BYTE *buf, DWORD size)
{
    int restart = cls == FileIdBothDirectoryRestartInfo || cls == FileFullDirectoryRestartInfo ||
                  cls == FileIdExtdDirectoryRestartInfo;
    if (restart)
        cls--; /* each Restart class follows its class */
    DWORD ntcls = cls == FileFullDirectoryInfo     ? NT_FileFullDirectoryInformation
                  : cls == FileIdBothDirectoryInfo ? NT_FileIdBothDirectoryInformation
                                                   : NT_FileIdExtdDirectoryInformation;
    size_t written;
    switch (aw_dir_query(o, ntcls, buf, size, restart, 0, NULL, &written)) {
    case AW_DIRQ_OK: return TRUE;
    case AW_DIRQ_ERRNO: return fail(aw_errno_to_win(errno));
    case AW_DIRQ_NOT_DIR: return fail(ERR_INVALID_PARAMETER);
    case AW_DIRQ_SMALL: return fail(ERR_BAD_LENGTH);
    case AW_DIRQ_FAULT: return fail(ERR_NOACCESS);
    case AW_DIRQ_NOMEM: return fail(ERR_NOT_ENOUGH_MEMORY);
    case AW_DIRQ_PARTIAL: return fail(ERR_MORE_DATA);
    default: return fail(ERR_NO_MORE_FILES);
    }
}

/* ---- GetFileInformationByHandleEx ------------------------------------------------ */
static BOOL query_name(aw_object *o, BYTE *buf, DWORD size)
{
    if (size < sizeof(FILE_NAME_INFO_))
        return fail(ERR_BAD_LENGTH);
    if (!buf)
        return fail(ERR_NOACCESS);
    char *u = fd_path(o);
    if (!u)
        return fail(ERR_INVALID_HANDLE);
    char *w = aw_win_path(u); /* "X:\dir\file": the name is reported without the drive */
    free(u);
    FILE_NAME_INFO_ *ni = (FILE_NAME_INFO_ *)buf;
    DWORD cap = size - (DWORD)offsetof(FILE_NAME_INFO_, FileName);
    ni->FileNameLength = put_name(w[0] && w[1] == ':' ? w + 2 : w, ni->FileName, cap);
    free(w);
    if (ni->FileNameLength > cap)
        return fail(ERR_MORE_DATA);
    return TRUE;
}

#define NEED(type)                                                                                         \
    do {                                                                                                   \
        if (size < sizeof(type))                                                                           \
            return fail(ERR_BAD_LENGTH);                                                                   \
        if (!buf)                                                                                          \
            return fail(ERR_NOACCESS);                                                                     \
    } while (0)

API(kernel32, BOOL, GetFileInformationByHandleEx, (HANDLE h, DWORD cls, void *buf, DWORD size))
{
    aw_object *o = aw_handle_get(h, H_FILE);
    int fd = o ? aw_obj_fd(o) : -1;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE);
    switch (cls) {
    case FileIdBothDirectoryInfo:
    case FileIdBothDirectoryRestartInfo:
    case FileFullDirectoryInfo:
    case FileFullDirectoryRestartInfo:
    case FileIdExtdDirectoryInfo:
    case FileIdExtdDirectoryRestartInfo:
        return query_directory(o, cls, buf, size);
    case FileNameInfo:
    case FileNormalizedNameInfo:
        return query_name(o, buf, size);
    case FileBasicInfo:
    case FileStandardInfo:
    case FileStreamInfo:
    case FileCompressionInfo:
    case FileAttributeTagInfo:
    case FileStorageInfo:
    case FileAlignmentInfo:
    case FileIdInfo:
    case FileCaseSensitiveInfo:
        break;
    case FileRemoteProtocolInfo: /* only handles on network shares have a protocol */
    default:                     /* the set-only classes, and classes out of range */
        return fail(ERR_INVALID_PARAMETER);
    }

    struct stat st;
    if (fstat(fd, &st) != 0)
        return fail(aw_errno_to_win(errno));
    int dir = S_ISDIR(st.st_mode);
    switch (cls) {
    case FileBasicInfo: {
        NEED(FILE_BASIC_INFO_);
        FILE_BASIC_INFO_ *bi = buf;
        char *u = fd_path(o);
        memset(bi, 0, sizeof *bi);
        bi->CreationTime = ft_of(st.st_ctim);
        bi->LastAccessTime = ft_of(st.st_atim);
        bi->LastWriteTime = ft_of(st.st_mtim);
        bi->ChangeTime = ft_of(st.st_ctim);
        bi->FileAttributes = aw_stat_attrs(&st, base_name(u));
        free(u);
        return TRUE;
    }
    case FileStandardInfo: {
        NEED(FILE_STANDARD_INFO_);
        FILE_STANDARD_INFO_ *si = buf;
        memset(si, 0, sizeof *si);
        si->AllocationSize = alloc_of(&st);
        si->EndOfFile = dir ? 0 : (LONGLONG)st.st_size;
        si->NumberOfLinks = dir ? 1 : (DWORD)st.st_nlink;
        si->DeletePending = *aw_obj_delete_on_close(o) ? 1 : 0;
        si->Directory = dir ? 1 : 0;
        return TRUE;
    }
    case FileStreamInfo: {
        NEED(FILE_STREAM_INFO_);
        if (dir) /* a directory has no unnamed data stream */
            return fail(ERR_HANDLE_EOF);
        FILE_STREAM_INFO_ *fi = buf;
        DWORD cap = size - (DWORD)offsetof(FILE_STREAM_INFO_, StreamName);
        fi->NextEntryOffset = 0;
        fi->StreamSize = (LONGLONG)st.st_size;
        fi->StreamAllocationSize = alloc_of(&st);
        fi->StreamNameLength = put_name("::$DATA", fi->StreamName, cap);
        if (fi->StreamNameLength > cap)
            return fail(ERR_MORE_DATA);
        return TRUE;
    }
    case FileCompressionInfo: {
        NEED(FILE_COMPRESSION_INFO_);
        FILE_COMPRESSION_INFO_ *ci = buf;
        memset(ci, 0, sizeof *ci); /* COMPRESSION_FORMAT_NONE */
        ci->CompressedFileSize = dir ? 0 : (LONGLONG)st.st_size;
        return TRUE;
    }
    case FileAttributeTagInfo: {
        NEED(FILE_ATTRIBUTE_TAG_INFO_);
        FILE_ATTRIBUTE_TAG_INFO_ *ti = buf;
        char *u = fd_path(o);
        ti->FileAttributes = aw_stat_attrs(&st, base_name(u));
        ti->ReparseTag = 0;
        free(u);
        return TRUE;
    }
    case FileStorageInfo: {
        NEED(FILE_STORAGE_INFO_);
        FILE_STORAGE_INFO_ *si = buf;
        DWORD phys = st.st_blksize >= 512 && st.st_blksize <= 65536 ? (DWORD)st.st_blksize : 4096;
        si->LogicalBytesPerSector = 512;
        si->PhysicalBytesPerSectorForAtomicity = phys;
        si->PhysicalBytesPerSectorForPerformance = phys;
        si->FileSystemEffectivePhysicalBytesPerSectorForAtomicity = phys;
        si->Flags = 0x3; /* STORAGE_INFO_FLAGS_ALIGNED_DEVICE | STORAGE_INFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE */
        si->ByteOffsetForSectorAlignment = 0;
        si->ByteOffsetForPartitionAlignment = 0;
        return TRUE;
    }
    case FileAlignmentInfo:
        if (size < sizeof(DWORD))
            return fail(ERR_BAD_LENGTH);
        if (!buf)
            return fail(ERR_NOACCESS);
        *(DWORD *)buf = 0; /* FILE_BYTE_ALIGNMENT */
        return TRUE;
    case FileIdInfo: {
        NEED(FILE_ID_INFO_);
        FILE_ID_INFO_ *ii = buf;
        uint64_t ino = (uint64_t)st.st_ino;
        memset(ii, 0, sizeof *ii);
        ii->VolumeSerialNumber = (DWORD)st.st_dev; /* the serial GetFileInformationByHandle reports */
        memcpy(ii->FileId, &ino, sizeof ino);
        return TRUE;
    }
    case FileCaseSensitiveInfo:
        if (size < sizeof(DWORD))
            return fail(ERR_BAD_LENGTH);
        if (!buf)
            return fail(ERR_NOACCESS);
        *(DWORD *)buf = 0; /* names are matched without regard to case (aw_unix_path) */
        return TRUE;
    }
    return fail(ERR_INVALID_PARAMETER);
}

/* ---- SetFileInformationByHandle ----------------------------------------------------- */
#define FILE_DISPOSITION_FLAG_DELETE 0x1
#define FILE_DISPOSITION_FLAG_POSIX_SEMANTICS 0x2
#define FILE_DISPOSITION_FLAG_FORCE_IMAGE_SECTION_CHECK 0x4
#define FILE_DISPOSITION_FLAG_ON_CLOSE 0x8
#define FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE 0x10
#define FILE_RENAME_FLAG_REPLACE_IF_EXISTS 0x1
#define FILE_RENAME_FLAG_POSIX_SEMANTICS 0x2
#define FILE_RENAME_FLAG_SUPPRESS_PIN_STATE_INHERITANCE 0x4

static BOOL set_basic(int fd, const FILE_BASIC_INFO_ *bi)
{
    /* 0 leaves a time alone, -1 and -2 suspend and resume its automatic update (not kept) */
    const LONGLONG *t[4] = {&bi->CreationTime, &bi->LastAccessTime, &bi->LastWriteTime, &bi->ChangeTime};
    for (int i = 0; i < 4; i++)
        if (*t[i] < -2)
            return fail(ERR_INVALID_PARAMETER);
    struct stat st;
    if (fstat(fd, &st) != 0)
        return fail(aw_errno_to_win(errno));
    DWORD a = bi->FileAttributes;
    if (a && (a & FILE_ATTRIBUTE_DIRECTORY) && !S_ISDIR(st.st_mode))
        return fail(ERR_INVALID_PARAMETER);
    struct timespec ts[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    if (bi->LastAccessTime > 0)
        ts[0] = ts_of(bi->LastAccessTime);
    if (bi->LastWriteTime > 0)
        ts[1] = ts_of(bi->LastWriteTime);
    if ((ts[0].tv_nsec != UTIME_OMIT || ts[1].tv_nsec != UTIME_OMIT) && futimens(fd, ts) != 0)
        return fail(aw_errno_to_win(errno));
    /* READONLY maps to the write bits of a file; a directory keeps them (Windows does not keep a
     * read-only directory from being written either) */
    if (a && !S_ISDIR(st.st_mode)) {
        mode_t m = st.st_mode & 07777;
        mode_t nm = (a & FILE_ATTRIBUTE_READONLY) ? (m & ~(mode_t)0222) : (m | S_IWUSR);
        if (nm != m && fchmod(fd, nm) != 0)
            return fail(aw_errno_to_win(errno));
    }
    return TRUE;
}

static BOOL set_disposition(aw_object *o, int fd, DWORD flags)
{
    if (flags & ~(DWORD)(FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                         FILE_DISPOSITION_FLAG_FORCE_IMAGE_SECTION_CHECK | FILE_DISPOSITION_FLAG_ON_CLOSE |
                         FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE))
        return fail(ERR_INVALID_PARAMETER);
    char **path = aw_obj_path(o);
    if (!*path)
        return fail(ERR_INVALID_PARAMETER); /* not a file or directory opened by name */
    if (flags & FILE_DISPOSITION_FLAG_DELETE) {
        struct stat st;
        if (fstat(fd, &st) != 0)
            return fail(aw_errno_to_win(errno));
        if (!(st.st_mode & S_IWUSR) && !(flags & FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE))
            return fail(ERR_ACCESS_DENIED); /* STATUS_CANNOT_DELETE: the file is read-only */
        if (S_ISDIR(st.st_mode)) {
            char dir[64];
            size_t n = 0;
            snprintf(dir, sizeof dir, "/proc/self/fd/%d", fd);
            char **names = aw_dir_list(dir, &n);
            size_t real = 0;
            for (size_t i = 0; i < n; i++) {
                if (strcmp(names[i], ".") && strcmp(names[i], ".."))
                    real++;
                free(names[i]);
            }
            free(names);
            if (real)
                return fail(ERR_DIR_NOT_EMPTY);
        }
    }
    *aw_obj_delete_on_close(o) = (flags & FILE_DISPOSITION_FLAG_DELETE) ? 1 : 0;
    return TRUE;
}

static BOOL set_rename(aw_object *o, int fd, const FILE_RENAME_INFO_ *ri, DWORD size, int ex)
{
    if (size < sizeof *ri)
        return fail(ERR_BAD_LENGTH);
    DWORD len = ri->FileNameLength;
    if (!len || (len & 1) || len > size - offsetof(FILE_RENAME_INFO_, FileName))
        return fail(ERR_INVALID_PARAMETER);
    DWORD flags;
    if (ex) {
        flags = ri->u.Flags;
        if (flags & ~(DWORD)(FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS |
                             FILE_RENAME_FLAG_SUPPRESS_PIN_STATE_INHERITANCE))
            return fail(ERR_INVALID_PARAMETER);
    } else {
        flags = ri->u.ReplaceIfExists ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS : 0; /* a BOOLEAN: one byte */
    }
    char *src = fd_path(o);
    if (!src)
        return fail(ERR_INVALID_PARAMETER);
    char *name = aw_w2u(ri->FileName, (int)(len / sizeof(WCHAR)));
    const char *nm = name;
    if (!strncmp(nm, "\\??\\", 4) || !strncmp(nm, "\\\\?\\", 4))
        nm += 4;

    /* the Windows form of the target: relative to RootDirectory, to the file's own directory for a
     * bare name, otherwise a path of its own */
    char *base_dir = NULL;
    if (ri->RootDirectory) {
        aw_object *ro = aw_handle_get(ri->RootDirectory, H_FILE);
        if (!ro || aw_obj_fd(ro) < 0) {
            free(src);
            free(name);
            return fail(ERR_INVALID_HANDLE);
        }
        base_dir = fd_path(ro);
    } else if (!strpbrk(nm, "\\/") && !(nm[0] && nm[1] == ':')) {
        base_dir = strdup(src);
        char *s = strrchr(base_dir, '/');
        if (s)
            s[s == base_dir ? 1 : 0] = 0;
    }
    char *winpath = NULL;
    if (base_dir) {
        char *wd = aw_win_path(base_dir);
        size_t l = strlen(wd);
        if (asprintf(&winpath, "%s%s%s", wd, l && wd[l - 1] == '\\' ? "" : "\\", nm) < 0)
            winpath = NULL;
        free(wd);
        free(base_dir);
    } else {
        winpath = strdup(nm);
    }
    char *dst = winpath ? aw_unix_path(winpath) : NULL;
    free(winpath);
    BOOL ok = FALSE;
    struct stat ss, ds;
    if (!dst || fstat(fd, &ss) != 0) {
        fail(ERR_INVALID_PARAMETER);
        goto out;
    }
    if (lstat(dst, &ds) == 0) {
        if (ds.st_dev == ss.st_dev && ds.st_ino == ss.st_ino) {
            /* the file itself, maybe in another case: rename to the spelling that was asked for */
            const char *want = strrchr(nm, '\\');
            const char *want2 = strrchr(nm, '/');
            want = want2 && (!want || want2 > want) ? want2 : want;
            want = want ? want + 1 : (nm[0] && nm[1] == ':' ? nm + 2 : nm);
            char *slash = strrchr(dst, '/');
            char *cased = NULL;
            if (slash && asprintf(&cased, "%.*s/%s", (int)(slash - dst), dst, want) >= 0) {
                free(dst);
                dst = cased;
            }
        } else if (!(flags & FILE_RENAME_FLAG_REPLACE_IF_EXISTS)) {
            fail(ERR_ALREADY_EXISTS);
            goto out;
        } else if (S_ISDIR(ds.st_mode)) {
            fail(ERR_ACCESS_DENIED); /* a directory is never replaced */
            goto out;
        }
    }
    if (strcmp(src, dst) && rename(src, dst) != 0) {
        fail(errno == EXDEV ? ERR_NOT_SAME_DEVICE : aw_errno_to_win(errno));
        goto out;
    }
    char **path = aw_obj_path(o);
    char *old = *path;
    *path = dst; /* a delete disposition now removes the new name */
    dst = NULL;
    free(old);
    ok = TRUE;
out:
    free(dst);
    free(src);
    free(name);
    return ok;
}

API(kernel32, BOOL, SetFileInformationByHandle, (HANDLE h, DWORD cls, void *buf, DWORD size))
{
    aw_object *o = aw_handle_get(h, H_FILE);
    int fd = o ? aw_obj_fd(o) : -1;
    if (fd < 0)
        return fail(ERR_INVALID_HANDLE);
    switch (cls) {
    case FileBasicInfo:
        NEED(FILE_BASIC_INFO_);
        return set_basic(fd, buf);
    case FileRenameInfo:
    case FileRenameInfoEx:
        if (!buf)
            return fail(size < sizeof(FILE_RENAME_INFO_) ? ERR_BAD_LENGTH : ERR_NOACCESS);
        return set_rename(o, fd, buf, size, cls == FileRenameInfoEx);
    case FileDispositionInfo:
        NEED(BYTE);
        return set_disposition(o, fd, *(BYTE *)buf ? FILE_DISPOSITION_FLAG_DELETE : 0);
    case FileDispositionInfoEx:
        NEED(DWORD);
        return set_disposition(o, fd, *(DWORD *)buf);
    case FileAllocationInfo:
    case FileEndOfFileInfo: {
        NEED(LONGLONG);
        LONGLONG v;
        memcpy(&v, buf, sizeof v);
        struct stat st;
        if (v < 0)
            return fail(ERR_INVALID_PARAMETER);
        if (fstat(fd, &st) != 0)
            return fail(aw_errno_to_win(errno));
        if (!S_ISREG(st.st_mode))
            return fail(S_ISDIR(st.st_mode) ? ERR_INVALID_PARAMETER : ERR_INVALID_FUNCTION);
        if (!fd_writable(fd))
            return fail(ERR_ACCESS_DENIED);
        if (cls == FileEndOfFileInfo || v < (LONGLONG)st.st_size) {
            /* an allocation below the end of file truncates it */
            if (ftruncate(fd, (off_t)v) != 0)
                return fail(aw_errno_to_win(errno));
        } else if (v > (LONGLONG)st.st_size && fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, (off_t)v) != 0 &&
                   errno != EOPNOTSUPP && errno != ENOSYS) {
            return fail(aw_errno_to_win(errno)); /* a file system without preallocation is not an error */
        }
        return TRUE;
    }
    case FileIoPriorityHintInfo:
        NEED(DWORD);
        if (*(DWORD *)buf >= 3) /* IoPriorityHintVeryLow, Low, Normal */
            return fail(ERR_INVALID_PARAMETER);
        return TRUE; /* a hint: the Linux I/O scheduler priority is per thread, not per handle */
    case FileCaseSensitiveInfo: {
        NEED(DWORD);
        struct stat st;
        if (fstat(fd, &st) != 0)
            return fail(aw_errno_to_win(errno));
        DWORD f = *(DWORD *)buf;
        if (!S_ISDIR(st.st_mode) || (f & ~1u))
            return fail(ERR_INVALID_PARAMETER);
        if (f) /* FILE_CS_FLAG_CASE_SENSITIVE_DIR: names stay matched without regard to case */
            return fail(ERR_NOT_SUPPORTED);
        return TRUE;
    }
    default: /* the query-only classes, and classes out of range */
        return fail(ERR_INVALID_PARAMETER);
    }
}
