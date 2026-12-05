/* ntdll file functions (runtime/ntdll_file.c, the directory scan of runtime/k32_fileinfo.c):
 *  - NtQueryDirectoryFile on a CreateFileW directory handle: the FileFullDirectory, FileDirectory,
 *    FileNames and FileIdBothDirectory layouts, NextEntryOffset chains, the IO_STATUS_BLOCK,
 *    STATUS_NO_MORE_FILES after the last entry, a FileName mask kept from the call that starts the
 *    scan, RestartScan, ReturnSingleEntry, STATUS_NO_SUCH_FILE when the first call matches nothing,
 *    STATUS_INFO_LENGTH_MISMATCH and STATUS_INVALID_INFO_CLASS;
 *  - NtCreateFile / NtOpenFile relative to a directory handle and by NT path ("\??\X:\..."), with
 *    the IO_STATUS_BLOCK Information (FILE_OPENED, FILE_CREATED) and the failure statuses
 *    (name not found, collision, not a directory, a directory opened as a file);
 *  - RtlNtStatusToDosError of those statuses;
 *  - NtQueryInformationFile: FileStandardInformation, FilePositionInformation, FileModeInformation.
 * .NET enumerates directories this way. Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG, BOOLEAN,
                                    PUNICODE_STRING, BOOLEAN);
ULONG NTAPI RtlNtStatusToDosError(NTSTATUS);

#define ST_NO_MORE_FILES ((NTSTATUS)0x80000006)
#define ST_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004)
#define ST_INVALID_INFO_CLASS ((NTSTATUS)0xC0000003)
#define ST_NO_SUCH_FILE ((NTSTATUS)0xC000000F)
#define ST_NAME_NOT_FOUND ((NTSTATUS)0xC0000034)
#define ST_NAME_COLLISION ((NTSTATUS)0xC0000035)
#define ST_NOT_A_DIRECTORY ((NTSTATUS)0xC0000103)
#define ST_FILE_IS_A_DIRECTORY ((NTSTATUS)0xC00000BA)
#define C_FileDirectory 1
#define C_FileFullDirectory 2
#define C_FileNames 12
#define C_FileIdBothDirectory 37
#define O_FILE_OPEN 1
#define O_FILE_CREATE 2
#define O_DIRECTORY_FILE 0x1
#define O_SYNC_NONALERT 0x20
#define O_NON_DIRECTORY_FILE 0x40

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static ULONG name_off(ULONG cls)
{
    switch (cls) {
    case C_FileDirectory: return 64;
    case C_FileFullDirectory: return 68;
    case C_FileNames: return 12;
    default: return 104; /* FileIdBothDirectory */
    }
}

/* the names in a buffer of entries of class cls, joined with '|'; *eof_a gets a.txt's EndOfFile and
 * *sub_dir whether "sub" has FILE_ATTRIBUTE_DIRECTORY (classes with the common head) */
static int list_names(const BYTE *buf, ULONG cls, char *out, size_t cap, LONGLONG *eof_a, int *sub_dir)
{
    int n = 0;
    out[0] = 0;
    for (const BYTE *e = buf;; e += *(const ULONG *)e) {
        ULONG len = *(const ULONG *)(e + (cls == C_FileNames ? 8 : 60));
        const WCHAR *w = (const WCHAR *)(e + name_off(cls));
        char name[260];
        int k = 0;
        for (ULONG i = 0; i < len / 2 && k < 259; i++)
            name[k++] = (char)w[i];
        name[k] = 0;
        if (cls != C_FileNames) {
            if (!strcmp(name, "a.txt") && eof_a)
                *eof_a = *(const LONGLONG *)(e + 40);
            if (!strcmp(name, "sub") && sub_dir)
                *sub_dir = (*(const ULONG *)(e + 56) & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }
        if (strlen(out) + strlen(name) + 2 < cap) {
            if (n)
                strcat(out, "|");
            strcat(out, name);
        }
        n++;
        if (!*(const ULONG *)e)
            break;
    }
    return n;
}

static HANDLE open_dir(const WCHAR *p)
{
    return CreateFileW(p, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static void ustr(UNICODE_STRING *u, const WCHAR *s)
{
    u->Buffer = (WCHAR *)s;
    u->Length = u->MaximumLength = (USHORT)(wcslen(s) * sizeof(WCHAR));
}

static NTSTATUS nt_create(HANDLE *h, HANDLE root, const WCHAR *name, ACCESS_MASK access, ULONG disp, ULONG opts,
                          IO_STATUS_BLOCK *io)
{
    UNICODE_STRING u;
    OBJECT_ATTRIBUTES oa;
    ustr(&u, name);
    InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE, root, NULL);
    return NtCreateFile(h, access, &oa, io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, disp,
                        opts, NULL, 0);
}

int main(void)
{
    static BYTE buf[8192];
    char names[512];
    IO_STATUS_BLOCK io;
    NTSTATUS st;
    CreateDirectoryW(L"d", NULL);
    CreateDirectoryW(L"d\\sub", NULL);
    HANDLE f = CreateFileW(L"d\\a.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD wr;
    WriteFile(f, "hello", 5, &wr, NULL);
    CloseHandle(f);
    f = CreateFileW(L"d\\b.dat", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    CloseHandle(f);

    /* ---- NtQueryDirectoryFile ---- */
    HANDLE d = open_dir(L"d");
    check(d != INVALID_HANDLE_VALUE, "open directory");
    memset(&io, 0xcc, sizeof io);
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, NULL, FALSE);
    check(st == 0 && io.Status == 0 && io.Information > 0 && io.Information <= sizeof buf, "full: status and iosb");
    LONGLONG eof_a = -1;
    int sub_dir = 0;
    int n = list_names(buf, C_FileFullDirectory, names, sizeof names, &eof_a, &sub_dir);
    printf("  names: %s\n", names);
    check(n == 5 && strstr(names, ".|..") == names && strstr(names, "a.txt") && strstr(names, "b.dat") &&
              strstr(names, "sub"),
          "full: every entry, . and .. first");
    check(eof_a == 5, "full: EndOfFile");
    check(sub_dir, "full: directory attribute");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, NULL, FALSE);
    check(st == ST_NO_MORE_FILES && io.Status == (ULONG_PTR)ST_NO_MORE_FILES, "full: then STATUS_NO_MORE_FILES");
    check(RtlNtStatusToDosError(st) == ERROR_NO_MORE_FILES, "STATUS_NO_MORE_FILES -> ERROR_NO_MORE_FILES");

    UNICODE_STRING mask;
    ustr(&mask, L"*.TXT");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, &mask, TRUE);
    n = st == 0 ? list_names(buf, C_FileFullDirectory, names, sizeof names, NULL, NULL) : 0;
    check(st == 0 && n == 1 && !strcmp(names, "a.txt"), "restart with a mask (case-insensitive)");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, NULL, FALSE);
    check(st == ST_NO_MORE_FILES, "mask kept for the scan");

    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, TRUE, NULL, TRUE);
    check(st == 0 && *(ULONG *)buf == 0 && io.Information == 68 + *(ULONG *)(buf + 60), "ReturnSingleEntry");

    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileNames, FALSE, NULL, TRUE);
    n = st == 0 ? list_names(buf, C_FileNames, names, sizeof names, NULL, NULL) : 0;
    check(st == 0 && n == 5 && strstr(names, "b.dat"), "FileNamesInformation");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileDirectory, FALSE, NULL, TRUE);
    n = st == 0 ? list_names(buf, C_FileDirectory, names, sizeof names, &eof_a, NULL) : 0;
    check(st == 0 && n == 5 && strstr(names, "a.txt"), "FileDirectoryInformation");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileIdBothDirectory, FALSE, NULL, TRUE);
    n = st == 0 ? list_names(buf, C_FileIdBothDirectory, names, sizeof names, NULL, NULL) : 0;
    check(st == 0 && n == 5 && strstr(names, "sub"), "FileIdBothDirectoryInformation");

    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, 16, C_FileFullDirectory, FALSE, NULL, TRUE);
    check(st == ST_INFO_LENGTH_MISMATCH, "buffer below the fixed part");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, 99, FALSE, NULL, TRUE);
    check(st == ST_INVALID_INFO_CLASS, "unknown class");
    CloseHandle(d);

    d = open_dir(L"d");
    ustr(&mask, L"zzz*");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, &mask, FALSE);
    check(st == ST_NO_SUCH_FILE, "first call matching nothing: STATUS_NO_SUCH_FILE");
    st = NtQueryDirectoryFile(d, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, NULL, FALSE);
    check(st == ST_NO_MORE_FILES, "then STATUS_NO_MORE_FILES");

    /* ---- NtCreateFile / NtOpenFile ---- */
    HANDLE s = NULL;
    st = nt_create(&s, d, L"sub", FILE_LIST_DIRECTORY | SYNCHRONIZE, O_FILE_OPEN, O_DIRECTORY_FILE | O_SYNC_NONALERT,
                   &io);
    check(st == 0 && s && io.Information == 1 /* FILE_OPENED */, "relative open of a subdirectory");
    if (st == 0) {
        st = NtQueryDirectoryFile(s, NULL, NULL, NULL, &io, buf, sizeof buf, C_FileFullDirectory, FALSE, NULL,
                                  FALSE);
        n = st == 0 ? list_names(buf, C_FileFullDirectory, names, sizeof names, NULL, NULL) : 0;
        check(st == 0 && n == 2 && !strcmp(names, ".|.."), "empty subdirectory lists . and ..");
        CloseHandle(s);
    }
    st = nt_create(&s, d, L"a.txt", FILE_LIST_DIRECTORY | SYNCHRONIZE, O_FILE_OPEN,
                   O_DIRECTORY_FILE | O_SYNC_NONALERT, &io);
    check(st == ST_NOT_A_DIRECTORY && RtlNtStatusToDosError(st) == ERROR_DIRECTORY, "a file as a directory");
    st = nt_create(&s, d, L"sub", GENERIC_READ, O_FILE_OPEN, O_NON_DIRECTORY_FILE | O_SYNC_NONALERT, &io);
    check(st == ST_FILE_IS_A_DIRECTORY && RtlNtStatusToDosError(st) == ERROR_ACCESS_DENIED, "a directory as a file");
    st = nt_create(&s, d, L"missing", GENERIC_READ, O_FILE_OPEN, O_SYNC_NONALERT, &io);
    check(st == ST_NAME_NOT_FOUND && RtlNtStatusToDosError(st) == ERROR_FILE_NOT_FOUND, "missing name");

    WCHAR full[MAX_PATH], nt[MAX_PATH + 8];
    GetFullPathNameW(L"d\\new.txt", MAX_PATH, full, NULL);
    swprintf(nt, MAX_PATH + 8, L"\\??\\%ls", full);
    st = nt_create(&s, NULL, nt, GENERIC_WRITE | SYNCHRONIZE, O_FILE_CREATE, O_NON_DIRECTORY_FILE | O_SYNC_NONALERT,
                   &io);
    check(st == 0 && io.Information == 2 /* FILE_CREATED */, "create by NT path");
    if (st == 0) {
        check(WriteFile(s, "abc", 3, &wr, NULL) && wr == 3, "write to the created file");
        CloseHandle(s);
    }
    check(GetFileAttributesW(L"d\\new.txt") != INVALID_FILE_ATTRIBUTES, "created file exists");
    st = nt_create(&s, NULL, nt, GENERIC_WRITE, O_FILE_CREATE, O_SYNC_NONALERT, &io);
    check(st == ST_NAME_COLLISION && RtlNtStatusToDosError(st) == ERROR_ALREADY_EXISTS, "create of an existing name");

    UNICODE_STRING u;
    OBJECT_ATTRIBUTES oa;
    ustr(&u, L"a.txt");
    InitializeObjectAttributes(&oa, &u, 0, d, NULL);
    st = NtOpenFile(&s, GENERIC_READ | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ, O_SYNC_NONALERT | O_NON_DIRECTORY_FILE);
    check(st == 0 && io.Information == 1, "NtOpenFile relative");

    /* ---- NtQueryInformationFile ---- */
    if (st == 0) {
        FILE_STANDARD_INFORMATION si;
        st = NtQueryInformationFile(s, &io, &si, sizeof si, FileStandardInformation);
        check(st == 0 && si.EndOfFile.QuadPart == 5 && !si.Directory && io.Information == sizeof si,
              "FileStandardInformation");
        SetFilePointer(s, 3, NULL, FILE_BEGIN);
        LARGE_INTEGER pos = {0};
        st = NtQueryInformationFile(s, &io, &pos, sizeof pos, (FILE_INFORMATION_CLASS)14 /* FilePosition */);
        check(st == 0 && pos.QuadPart == 3, "FilePositionInformation");
        ULONG mode = 0;
        st = NtQueryInformationFile(s, &io, &mode, sizeof mode, (FILE_INFORMATION_CLASS)16 /* FileMode */);
        check(st == 0 && (mode & O_SYNC_NONALERT), "FileModeInformation");
        st = NtQueryInformationFile(s, &io, &mode, 2, (FILE_INFORMATION_CLASS)16);
        check(st == ST_INFO_LENGTH_MISMATCH, "FileModeInformation, short buffer");
        st = NtQueryInformationFile(s, &io, buf, sizeof buf, (FILE_INFORMATION_CLASS)200);
        check(st == ST_INVALID_INFO_CLASS, "unknown information class");
        CloseHandle(s);
    }
    CloseHandle(d);
    printf("done fails=%d\n", fails);
    return fails != 0;
}
