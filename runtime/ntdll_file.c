/* anywin runtime - ntdll file functions: NtCreateFile, NtOpenFile, NtQueryDirectoryFile and
 * NtQueryInformationFile.
 *
 * .NET's System.IO enumerates directories with NtQueryDirectoryFile on a handle from CreateFileW
 * (FILE_FLAG_BACKUP_SEMANTICS) and opens subdirectories with NtCreateFile relative to it, so these
 * follow what NTFS answers for those calls:
 *   - NtCreateFile/NtOpenFile map the NT disposition and options onto CreateFileW. The name is an NT
 *     path ("\??\C:\dir\file"), or a name relative to ObjectAttributes.RootDirectory. Win32 errors
 *     come back as the NTSTATUS that RtlNtStatusToDosError turns back into them.
 *   - NtQueryDirectoryFile shares GetFileInformationByHandleEx's directory scan (k32_fileinfo.c):
 *     one snapshot per handle, in FindFirstFile order, a FileName mask taken from the call that
 *     starts the scan. STATUS_NO_SUCH_FILE when the first call matches nothing, then
 *     STATUS_NO_MORE_FILES; a first entry whose name does not fit is STATUS_BUFFER_OVERFLOW.
 *     Every call completes synchronously: the event, if any, is signaled; the APC is not queued.
 *   - NtQueryInformationFile answers the classes with a Win32 counterpart, plus FilePosition and
 *     FileMode (handles are reported as synchronous, non-alertable: FILE_SYNCHRONOUS_IO_NONALERT). */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <stddef.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATUS_SUCCESS 0x00000000u
#define STATUS_BUFFER_OVERFLOW 0x80000005u
#define STATUS_NO_MORE_FILES 0x80000006u
#define STATUS_INVALID_INFO_CLASS 0xC0000003u
#define STATUS_INFO_LENGTH_MISMATCH 0xC0000004u
#define STATUS_ACCESS_VIOLATION 0xC0000005u
#define STATUS_INVALID_HANDLE 0xC0000008u
#define STATUS_INVALID_PARAMETER 0xC000000Du
#define STATUS_NO_SUCH_FILE 0xC000000Fu
#define STATUS_NO_MEMORY 0xC0000017u
#define STATUS_ACCESS_DENIED 0xC0000022u
#define STATUS_BUFFER_TOO_SMALL 0xC0000023u
#define STATUS_OBJECT_NAME_INVALID 0xC0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define STATUS_OBJECT_NAME_COLLISION 0xC0000035u
#define STATUS_OBJECT_PATH_NOT_FOUND 0xC000003Au
#define STATUS_SHARING_VIOLATION 0xC0000043u
#define STATUS_DISK_FULL 0xC000007Fu
#define STATUS_FILE_IS_A_DIRECTORY 0xC00000BAu
#define STATUS_NOT_SUPPORTED 0xC00000BBu
#define STATUS_DIRECTORY_NOT_EMPTY 0xC0000101u
#define STATUS_NOT_A_DIRECTORY 0xC0000103u
#define STATUS_UNSUCCESSFUL 0xC0000001u
#define STATUS_OBJECT_PATH_SYNTAX_BAD 0xC000003Bu

/* NT create dispositions and options */
#define FILE_SUPERSEDE 0
#define FILE_OPEN 1
#define FILE_CREATE 2
#define FILE_OPEN_IF 3
#define FILE_OVERWRITE 4
#define FILE_OVERWRITE_IF 5
#define FILE_DIRECTORY_FILE 0x00000001u
#define FILE_WRITE_THROUGH 0x00000002u
#define FILE_SEQUENTIAL_ONLY 0x00000004u
#define FILE_SYNCHRONOUS_IO_ALERT 0x00000010u
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020u
#define FILE_NON_DIRECTORY_FILE 0x00000040u
#define FILE_RANDOM_ACCESS 0x00000800u
#define FILE_DELETE_ON_CLOSE 0x00001000u
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000u
/* IO_STATUS_BLOCK.Information of a create */
#define FILE_SUPERSEDED 0
#define FILE_OPENED 1
#define FILE_CREATED 2
#define FILE_OVERWRITTEN 3

/* Win32 */
#define CREATE_NEW 1
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define TRUNCATE_EXISTING 5
#define FILE_FLAG_WRITE_THROUGH 0x80000000u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define FILE_FLAG_RANDOM_ACCESS 0x10000000u
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000u
#define FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u
#define FILE_ATTRIBUTE_NORMAL 0x80u

typedef struct {
    USHORT Length, MaximumLength;
    WCHAR *Buffer;
} NT_USTR;

typedef struct {
    ULONG Length;
    HANDLE RootDirectory;
    NT_USTR *ObjectName;
    ULONG Attributes;
    void *SecurityDescriptor, *SecurityQualityOfService;
} NT_OBJECT_ATTRIBUTES;
_Static_assert(sizeof(NT_OBJECT_ATTRIBUTES) == (sizeof(void *) == 8 ? 48 : 24), "OBJECT_ATTRIBUTES");

/* IO_STATUS_BLOCK: { union { NTSTATUS Status; PVOID Pointer; }; ULONG_PTR Information; } */
typedef struct {
    ULONG_PTR Status, Information;
} NT_IOSB;

HANDLE WINAPI __aw_kernel32_CreateFileW(const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disp,
                                        DWORD flags, HANDLE tmpl);
BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
BOOL WINAPI __aw_kernel32_GetFileInformationByHandleEx(HANDLE h, DWORD cls, void *buf, DWORD size);
BOOL WINAPI __aw_kernel32_SetFilePointerEx(HANDLE h, int64_t dist, int64_t *pos, DWORD method);
BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);

static void set_iosb(NT_IOSB *iosb, ULONG status, ULONG_PTR info)
{
    if (iosb) {
        iosb->Status = (ULONG_PTR)status;
        iosb->Information = info;
    }
}

/* the NTSTATUS a Win32 error comes from (the inverse of RtlNtStatusToDosError for file calls) */
static ULONG status_of_error(DWORD e)
{
    switch (e) {
    case 0: return STATUS_SUCCESS;
    case 2: return STATUS_OBJECT_NAME_NOT_FOUND;
    case 3: return STATUS_OBJECT_PATH_NOT_FOUND;
    case 5: return STATUS_ACCESS_DENIED;
    case 6: return STATUS_INVALID_HANDLE;
    case 8: case 14: return STATUS_NO_MEMORY;
    case 32: return STATUS_SHARING_VIOLATION;
    case 50: return STATUS_NOT_SUPPORTED;
    case 80: case 183: return STATUS_OBJECT_NAME_COLLISION;
    case 87: return STATUS_INVALID_PARAMETER;
    case 112: return STATUS_DISK_FULL;
    case 122: return STATUS_BUFFER_TOO_SMALL;
    case 123: case 161: return STATUS_OBJECT_NAME_INVALID;
    case 145: return STATUS_DIRECTORY_NOT_EMPTY;
    case 234: return STATUS_BUFFER_OVERFLOW;
    case 267: return STATUS_NOT_A_DIRECTORY;
    case 998: return STATUS_ACCESS_VIOLATION;
    default: return STATUS_UNSUCCESSFUL;
    }
}

/* UNICODE_STRING -> NUL-terminated UTF-16 (malloc'd); an absent or empty string gives "" */
static WCHAR *ustr_dup(const NT_USTR *u)
{
    size_t n = u && u->Buffer ? u->Length / sizeof(WCHAR) : 0;
    WCHAR *w = malloc((n + 1) * sizeof(WCHAR));
    if (!w)
        return NULL;
    if (n)
        memcpy(w, u->Buffer, n * sizeof(WCHAR));
    w[n] = 0;
    return w;
}

/* The Win32 path an NT object name names: "\??\X:\p" and "\DosDevices\X:\p" are "X:\p"; a name
 * relative to a root handle is joined to that directory's path. NULL with *status set on failure. */
static WCHAR *win_path_of(const NT_OBJECT_ATTRIBUTES *oa, ULONG *status)
{
    *status = STATUS_SUCCESS;
    if (!oa || !oa->ObjectName) {
        *status = STATUS_INVALID_PARAMETER;
        return NULL;
    }
    char *name = NULL;
    WCHAR *wn = ustr_dup(oa->ObjectName);
    if (wn)
        name = aw_w2u(wn, -1);
    free(wn);
    if (!name) {
        *status = STATUS_NO_MEMORY;
        return NULL;
    }
    char *path = NULL;
    if (oa->RootDirectory) {
        int fd = aw_handle_fd(oa->RootDirectory);
        char proc[64], dir[4096];
        snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
        ssize_t n = fd >= 0 ? readlink(proc, dir, sizeof dir - 1) : -1;
        if (n <= 0 || dir[0] != '/' || name[0] == '\\') {
            free(name);
            *status = n <= 0 || dir[0] != '/' ? STATUS_INVALID_HANDLE : STATUS_OBJECT_PATH_SYNTAX_BAD;
            return NULL;
        }
        dir[n] = 0;
        char *dw = aw_win_path(dir);
        if (dw && asprintf(&path, "%s%s%s", dw, *dw && dw[strlen(dw) - 1] == '\\' ? "" : "\\", name) < 0)
            path = NULL;
        free(dw);
    } else {
        const char *p = name;
        if (!strncmp(p, "\\??\\", 4))
            p += 4;
        else if (!strncasecmp(p, "\\DosDevices\\", 12))
            p += 12;
        else if (!strncmp(p, "\\\\?\\", 4))
            p += 4;
        if (!((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z' && p[1] == ':')) {
            free(name);
            *status = STATUS_OBJECT_PATH_SYNTAX_BAD;
            return NULL;
        }
        path = strdup(p);
    }
    free(name);
    WCHAR *w = path ? aw_u2w(path, -1) : NULL;
    free(path);
    if (!w)
        *status = STATUS_NO_MEMORY;
    return w;
}

API(ntdll, LONG, NtCreateFile, (HANDLE *out, DWORD access, NT_OBJECT_ATTRIBUTES *oa, NT_IOSB *iosb,
                                int64_t *alloc_size, ULONG attributes, ULONG share, ULONG disposition,
                                ULONG options, void *ea, ULONG ea_len))
{
    (void)alloc_size;
    (void)ea;
    (void)ea_len;
    if (!out)
        return (LONG)STATUS_ACCESS_VIOLATION;
    *out = NULL;
    static const DWORD disp_of[] = {CREATE_ALWAYS, OPEN_EXISTING, CREATE_NEW, OPEN_ALWAYS, TRUNCATE_EXISTING,
                                    CREATE_ALWAYS};
    if (disposition > FILE_OVERWRITE_IF ||
        (options & (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) == (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE))
        return set_iosb(iosb, STATUS_INVALID_PARAMETER, 0), (LONG)STATUS_INVALID_PARAMETER;
    ULONG status;
    WCHAR *path = win_path_of(oa, &status);
    if (!path)
        return set_iosb(iosb, status, 0), (LONG)status;

    char *u = aw_unix_pathW(path);
    struct stat st;
    int existed = u && stat(u, &st) == 0;
    int is_dir = existed && S_ISDIR(st.st_mode);
    free(u);
    if (existed && is_dir && (options & FILE_NON_DIRECTORY_FILE)) {
        free(path);
        return set_iosb(iosb, STATUS_FILE_IS_A_DIRECTORY, 0), (LONG)STATUS_FILE_IS_A_DIRECTORY;
    }
    if (existed && !is_dir && (options & FILE_DIRECTORY_FILE)) {
        free(path);
        return set_iosb(iosb, STATUS_NOT_A_DIRECTORY, 0), (LONG)STATUS_NOT_A_DIRECTORY;
    }
    HANDLE h;
    if (!existed && (options & FILE_DIRECTORY_FILE) && disposition != FILE_OPEN) {
        /* FILE_CREATE / FILE_OPEN_IF of a directory creates it */
        if (disposition != FILE_CREATE && disposition != FILE_OPEN_IF) {
            free(path);
            return set_iosb(iosb, STATUS_INVALID_PARAMETER, 0), (LONG)STATUS_INVALID_PARAMETER;
        }
        char *cu = aw_unix_pathW(path);
        int r = cu ? mkdir(cu, 0777) : -1;
        int e = errno;
        free(cu);
        if (r != 0) {
            free(path);
            status = status_of_error(aw_errno_to_win(e));
            return set_iosb(iosb, status, 0), (LONG)status;
        }
        h = __aw_kernel32_CreateFileW(path, access, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    } else {
        DWORD flags = (attributes ? attributes : FILE_ATTRIBUTE_NORMAL) & 0xFFFFu;
        if (options & (FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT))
            flags |= FILE_FLAG_BACKUP_SEMANTICS;
        if (options & FILE_DELETE_ON_CLOSE)
            flags |= FILE_FLAG_DELETE_ON_CLOSE;
        if (options & FILE_WRITE_THROUGH)
            flags |= FILE_FLAG_WRITE_THROUGH;
        if (options & FILE_RANDOM_ACCESS)
            flags |= FILE_FLAG_RANDOM_ACCESS;
        if (options & FILE_SEQUENTIAL_ONLY)
            flags |= FILE_FLAG_SEQUENTIAL_SCAN;
        if (!(options & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)))
            flags |= FILE_FLAG_OVERLAPPED;
        h = __aw_kernel32_CreateFileW(path, access, share, NULL, disp_of[disposition], flags, NULL);
    }
    DWORD err = aw_get_last_error();
    free(path);
    if (h == INVALID_HANDLE_VALUE || !h) {
        status = status_of_error(err);
        return set_iosb(iosb, status, 0), (LONG)status;
    }
    ULONG_PTR info = !existed                         ? FILE_CREATED
                     : disposition == FILE_SUPERSEDE  ? FILE_SUPERSEDED
                     : disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ? FILE_OVERWRITTEN
                                                      : FILE_OPENED;
    *out = h;
    set_iosb(iosb, STATUS_SUCCESS, info);
    return (LONG)STATUS_SUCCESS;
}

API(ntdll, LONG, NtOpenFile, (HANDLE *out, DWORD access, NT_OBJECT_ATTRIBUTES *oa, NT_IOSB *iosb, ULONG share,
                              ULONG options))
{
    return __aw_ntdll_NtCreateFile(out, access, oa, iosb, NULL, 0, share, FILE_OPEN, options, NULL, 0);
}

API(ntdll, LONG, NtQueryDirectoryFile, (HANDLE h, HANDLE event, void *apc, void *apc_ctx, NT_IOSB *iosb, void *buf,
                                        ULONG len, DWORD cls, BYTE single, NT_USTR *mask, BYTE restart))
{
    (void)apc;
    (void)apc_ctx;
    aw_object *o = aw_handle_get(h, H_FILE);
    if (!o || aw_obj_fd(o) < 0)
        return (LONG)STATUS_INVALID_HANDLE;
    char *m = NULL;
    if (mask && mask->Buffer && mask->Length) {
        WCHAR *w = ustr_dup(mask);
        m = w ? aw_w2u(w, -1) : NULL;
        free(w);
        if (!m)
            return (LONG)STATUS_NO_MEMORY;
    }
    size_t written = 0;
    int r = aw_dir_query(o, cls, buf, len, restart != 0, single != 0, m, &written);
    int e = errno;
    free(m);
    ULONG status;
    switch (r) {
    case AW_DIRQ_OK: status = STATUS_SUCCESS; break;
    case AW_DIRQ_NO_MORE: status = STATUS_NO_MORE_FILES; break;
    case AW_DIRQ_NO_MATCH: status = STATUS_NO_SUCH_FILE; break;
    case AW_DIRQ_PARTIAL: status = STATUS_BUFFER_OVERFLOW; break;
    case AW_DIRQ_SMALL: status = STATUS_INFO_LENGTH_MISMATCH; break;
    case AW_DIRQ_FAULT: status = STATUS_ACCESS_VIOLATION; break;
    case AW_DIRQ_NOT_DIR: status = STATUS_INVALID_PARAMETER; break;
    case AW_DIRQ_BAD_CLASS: status = STATUS_INVALID_INFO_CLASS; break;
    case AW_DIRQ_NOMEM: status = STATUS_NO_MEMORY; break;
    default: status = status_of_error(aw_errno_to_win(e)); break;
    }
    /* errors before the scan (a bad class or buffer) leave the IO_STATUS_BLOCK untouched */
    if (r != AW_DIRQ_SMALL && r != AW_DIRQ_BAD_CLASS && r != AW_DIRQ_FAULT) {
        set_iosb(iosb, status, written);
        if (event)
            __aw_kernel32_SetEvent(event);
    }
    return (LONG)status;
}

/* NT FILE_INFORMATION_CLASS values with a Win32 GetFileInformationByHandleEx class of the same layout */
#define NT_FileBasicInformation 4
#define NT_FileStandardInformation 5
#define NT_FileNameInformation 9
#define NT_FilePositionInformation 14
#define NT_FileModeInformation 16
#define NT_FileAttributeTagInformation 35

API(ntdll, LONG, NtQueryInformationFile, (HANDLE h, NT_IOSB *iosb, void *buf, ULONG len, DWORD cls))
{
    if (aw_handle_fd(h) < 0)
        return (LONG)STATUS_INVALID_HANDLE;
    DWORD w32 = 0;
    ULONG need = 0;
    switch (cls) {
    case NT_FileBasicInformation: w32 = 0 /* FileBasicInfo */, need = 40; break;
    case NT_FileStandardInformation: w32 = 1 /* FileStandardInfo */, need = 24; break;
    case NT_FileNameInformation: w32 = 2 /* FileNameInfo */, need = 8; break;
    case NT_FileAttributeTagInformation: w32 = 9 /* FileAttributeTagInfo */, need = 8; break;
    case NT_FilePositionInformation: need = 8; break;
    case NT_FileModeInformation: need = 4; break;
    default: return (LONG)STATUS_INVALID_INFO_CLASS;
    }
    if (len < need)
        return (LONG)STATUS_INFO_LENGTH_MISMATCH;
    if (!buf)
        return (LONG)STATUS_ACCESS_VIOLATION;
    if (cls == NT_FilePositionInformation) {
        int64_t pos = 0;
        if (!__aw_kernel32_SetFilePointerEx(h, 0, &pos, 1 /* FILE_CURRENT */)) {
            ULONG st = status_of_error(aw_get_last_error());
            return set_iosb(iosb, st, 0), (LONG)st;
        }
        memcpy(buf, &pos, sizeof pos);
        set_iosb(iosb, STATUS_SUCCESS, sizeof pos);
        return (LONG)STATUS_SUCCESS;
    }
    if (cls == NT_FileModeInformation) {
        ULONG mode = FILE_SYNCHRONOUS_IO_NONALERT;
        memcpy(buf, &mode, sizeof mode);
        set_iosb(iosb, STATUS_SUCCESS, sizeof mode);
        return (LONG)STATUS_SUCCESS;
    }
    if (!__aw_kernel32_GetFileInformationByHandleEx(h, w32, buf, len)) {
        ULONG st = status_of_error(aw_get_last_error());
        ULONG_PTR info = st == STATUS_BUFFER_OVERFLOW ? len : 0;
        return set_iosb(iosb, st, info), (LONG)st;
    }
    ULONG_PTR info = cls == NT_FileNameInformation ? 4 + *(DWORD *)buf : need;
    if (info > len)
        info = len;
    set_iosb(iosb, STATUS_SUCCESS, info);
    return (LONG)STATUS_SUCCESS;
}
