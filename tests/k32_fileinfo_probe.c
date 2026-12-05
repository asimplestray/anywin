/* SetDefaultDllDirectories, GetFileInformationByHandleEx and SetFileInformationByHandle: every
 * information class, the structure layouts of the SDK (x86-64 and x86) and the last errors Windows
 * gives. Runs in an empty working directory (tests/probe_both.sh). */
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* newer than the MinGW SDK gate */
#define FI_CaseSensitive ((FILE_INFO_BY_HANDLE_CLASS)23)
#define FI_NormalizedName ((FILE_INFO_BY_HANDLE_CLASS)24)
#define FI_Maximum ((FILE_INFO_BY_HANDLE_CLASS)25)

static int fails;
#define CHECK(c)                                                                                            \
    do {                                                                                                    \
        if (c)                                                                                              \
            printf("ok %s\n", #c);                                                                          \
        else {                                                                                              \
            printf("FAIL %s (line %d, err %lu)\n", #c, __LINE__, GetLastError());                           \
            fails++;                                                                                        \
        }                                                                                                   \
    } while (0)
/* the call fails with exactly this last error */
#define CHECK_ERR(call, err)                                                                                \
    do {                                                                                                    \
        SetLastError(0xdeadbeef);                                                                           \
        BOOL r_ = (call);                                                                                   \
        DWORD e_ = GetLastError();                                                                          \
        if (!r_ && e_ == (DWORD)(err))                                                                      \
            printf("ok %s -> %s\n", #call, #err);                                                           \
        else {                                                                                              \
            printf("FAIL %s: ret %d err %lu, want %s (line %d)\n", #call, r_, e_, #err, __LINE__);         \
            fails++;                                                                                        \
        }                                                                                                   \
    } while (0)

static __attribute__((aligned(8))) BYTE big[8192];

static HANDLE open_rw(const char *name, DWORD disp)
{
    return CreateFileA(name, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
}

static HANDLE open_dir(const char *name)
{
    return CreateFileA(name, GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static void make_file(const char *name, const char *data)
{
    HANDLE h = open_rw(name, CREATE_ALWAYS);
    DWORD n = 0;
    WriteFile(h, data, (DWORD)strlen(data), &n, NULL);
    CloseHandle(h);
}

static int exists(const char *name)
{
    return GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES;
}

/* builds a FILE_RENAME_INFO for name in big; returns its size */
static DWORD rename_info(const WCHAR *name, DWORD flags_or_replace, HANDLE root)
{
    FILE_RENAME_INFO *ri = (FILE_RENAME_INFO *)big;
    memset(big, 0, sizeof big);
    ri->Flags = flags_or_replace;
    ri->RootDirectory = root;
    ri->FileNameLength = (DWORD)(wcslen(name) * sizeof(WCHAR));
    memcpy(ri->FileName, name, ri->FileNameLength + sizeof(WCHAR));
    return (DWORD)(offsetof(FILE_RENAME_INFO, FileName) + ri->FileNameLength + sizeof(WCHAR));
}

static int name_ends(const WCHAR *tail)
{
    FILE_NAME_INFO *ni = (FILE_NAME_INFO *)big;
    size_t n = ni->FileNameLength / sizeof(WCHAR), t = wcslen(tail);
    return n >= t && !memcmp(ni->FileName + n - t, tail, t * sizeof(WCHAR));
}

static void test_dll_directories(void)
{
    CHECK_ERR(SetDefaultDllDirectories(0), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR),
              ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetDefaultDllDirectories(0x00010000), ERROR_INVALID_PARAMETER);
    CHECK(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
    CHECK(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_USER_DIRS |
                                   LOAD_LIBRARY_SEARCH_SYSTEM32));
    CHECK(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32));
    CHECK(LoadLibraryW(L"kernel32.dll") != NULL);
    CHECK(SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
}

static void test_query_file(void)
{
    make_file("fi_a.txt", "0123456789");
    HANDLE h = open_rw("fi_a.txt", OPEN_EXISTING);
    CHECK(h != INVALID_HANDLE_VALUE);
    BY_HANDLE_FILE_INFORMATION bhi;
    CHECK(GetFileInformationByHandle(h, &bhi));

    CHECK_ERR(GetFileInformationByHandleEx(INVALID_HANDLE_VALUE, FileBasicInfo, big, sizeof big), ERROR_INVALID_HANDLE);
    CHECK_ERR(GetFileInformationByHandleEx(h, FI_Maximum, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileRenameInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileDispositionInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileEndOfFileInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileRemoteProtocolInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileIdBothDirectoryInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileFullDirectoryRestartInfo, big, sizeof big), ERROR_INVALID_PARAMETER);

    /* FileBasicInfo */
    CHECK(sizeof(FILE_BASIC_INFO) == 40);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileBasicInfo, big, sizeof(FILE_BASIC_INFO) - 1), ERROR_BAD_LENGTH);
    FILE_BASIC_INFO bi;
    CHECK(GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof bi));
    CHECK(bi.LastWriteTime.LowPart == bhi.ftLastWriteTime.dwLowDateTime &&
          bi.LastWriteTime.HighPart == (LONG)bhi.ftLastWriteTime.dwHighDateTime);
    CHECK(bi.FileAttributes == bhi.dwFileAttributes && !(bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY));

    /* FileStandardInfo */
    FILE_STANDARD_INFO si;
    CHECK(sizeof si == 24);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si - 1), ERROR_BAD_LENGTH);
    CHECK(GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si));
    CHECK(si.EndOfFile.QuadPart == 10 && si.NumberOfLinks == 1 && !si.Directory && !si.DeletePending);
    CHECK(si.AllocationSize.QuadPart >= 0 && si.AllocationSize.QuadPart % 4096 == 0);

    /* FileNameInfo: the path without its drive, not terminated; ERROR_MORE_DATA when it does not fit */
    FILE_NAME_INFO *ni = (FILE_NAME_INFO *)big;
    CHECK_ERR(GetFileInformationByHandleEx(h, FileNameInfo, big, 4), ERROR_BAD_LENGTH);
    CHECK(GetFileInformationByHandleEx(h, FileNameInfo, big, sizeof big));
    CHECK(ni->FileName[0] == L'\\' && name_ends(L"\\fi_a.txt"));
    WCHAR final[MAX_PATH];
    DWORD fl = GetFinalPathNameByHandleW(h, final, MAX_PATH, VOLUME_NAME_NONE);
    CHECK(fl * sizeof(WCHAR) == ni->FileNameLength && !memcmp(final, ni->FileName, ni->FileNameLength));
    DWORD full = ni->FileNameLength;
    memset(big, 0xcc, 64);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileNameInfo, big, 12), ERROR_MORE_DATA);
    CHECK(ni->FileNameLength == full && ni->FileName[0] == L'\\' && big[12] == 0xcc);
    CHECK(GetFileInformationByHandleEx(h, FI_NormalizedName, big, sizeof big) && name_ends(L"\\fi_a.txt"));

    /* FileStreamInfo: the unnamed data stream */
    FILE_STREAM_INFO *st = (FILE_STREAM_INFO *)big;
    CHECK(offsetof(FILE_STREAM_INFO, StreamName) == 24);
    CHECK_ERR(GetFileInformationByHandleEx(h, FileStreamInfo, big, 16), ERROR_BAD_LENGTH);
    CHECK(GetFileInformationByHandleEx(h, FileStreamInfo, big, sizeof big));
    CHECK(st->NextEntryOffset == 0 && st->StreamSize.QuadPart == 10 && st->StreamNameLength == 14 &&
          !memcmp(st->StreamName, L"::$DATA", 14));
    CHECK_ERR(GetFileInformationByHandleEx(h, FileStreamInfo, big, 32), ERROR_MORE_DATA);

    FILE_COMPRESSION_INFO ci;
    CHECK(GetFileInformationByHandleEx(h, FileCompressionInfo, &ci, sizeof ci));
    CHECK(ci.CompressedFileSize.QuadPart == 10 && ci.CompressionFormat == COMPRESSION_FORMAT_NONE);
    FILE_ATTRIBUTE_TAG_INFO ti;
    CHECK(GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti));
    CHECK(ti.FileAttributes == bhi.dwFileAttributes && ti.ReparseTag == 0);
    FILE_STORAGE_INFO sti;
    CHECK_ERR(GetFileInformationByHandleEx(h, FileStorageInfo, &sti, sizeof sti - 1), ERROR_BAD_LENGTH);
    CHECK(GetFileInformationByHandleEx(h, FileStorageInfo, &sti, sizeof sti));
    CHECK(sti.LogicalBytesPerSector == 512 && sti.PhysicalBytesPerSectorForPerformance >= 512);
    FILE_ALIGNMENT_INFO ai = {0xffffffff};
    CHECK(GetFileInformationByHandleEx(h, FileAlignmentInfo, &ai, sizeof ai) && ai.AlignmentRequirement == 0);

    /* FileIdInfo agrees with GetFileInformationByHandle */
    FILE_ID_INFO ii;
    CHECK(sizeof ii == 24);
    CHECK(GetFileInformationByHandleEx(h, FileIdInfo, &ii, sizeof ii));
    ULONGLONG id64;
    memcpy(&id64, ii.FileId.Identifier, 8);
    CHECK(ii.VolumeSerialNumber == bhi.dwVolumeSerialNumber);
    CHECK(id64 == (((ULONGLONG)bhi.nFileIndexHigh << 32) | bhi.nFileIndexLow));

    FILE_CASE_SENSITIVE_INFO csi = {0xffffffff};
    CHECK(GetFileInformationByHandleEx(h, FI_CaseSensitive, &csi, sizeof csi) && csi.Flags == 0);
    CloseHandle(h);
}

static void test_set_file(void)
{
    make_file("fi_s.txt", "abcdefghij");
    HANDLE h = open_rw("fi_s.txt", OPEN_EXISTING);
    CHECK(h != INVALID_HANDLE_VALUE);
    CHECK_ERR(SetFileInformationByHandle(INVALID_HANDLE_VALUE, FileEndOfFileInfo, big, 8), ERROR_INVALID_HANDLE);
    CHECK_ERR(SetFileInformationByHandle(h, FI_Maximum, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetFileInformationByHandle(h, FileStandardInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetFileInformationByHandle(h, FileNameInfo, big, sizeof big), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetFileInformationByHandle(h, FileIdInfo, big, sizeof big), ERROR_INVALID_PARAMETER);

    /* end of file and allocation */
    FILE_END_OF_FILE_INFO eof = {{.QuadPart = 100}};
    CHECK_ERR(SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof - 1), ERROR_BAD_LENGTH);
    CHECK(SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof) && GetFileSize(h, NULL) == 100);
    eof.EndOfFile.QuadPart = 5;
    CHECK(SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof) && GetFileSize(h, NULL) == 5);
    eof.EndOfFile.QuadPart = -1;
    CHECK_ERR(SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof), ERROR_INVALID_PARAMETER);
    FILE_ALLOCATION_INFO al = {{.QuadPart = 65536}};
    CHECK(SetFileInformationByHandle(h, FileAllocationInfo, &al, sizeof al) && GetFileSize(h, NULL) == 5);
    al.AllocationSize.QuadPart = 2; /* below the end of file: truncates */
    CHECK(SetFileInformationByHandle(h, FileAllocationInfo, &al, sizeof al) && GetFileSize(h, NULL) == 2);
    HANDLE ro = CreateFileA("fi_s.txt", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, 0, NULL);
    eof.EndOfFile.QuadPart = 50;
    CHECK_ERR(SetFileInformationByHandle(ro, FileEndOfFileInfo, &eof, sizeof eof), ERROR_ACCESS_DENIED);
    CloseHandle(ro);

    /* FileBasicInfo: times (0 keeps), attributes (0 keeps, NORMAL clears) */
    FILE_BASIC_INFO bi;
    memset(&bi, 0, sizeof bi);
    bi.LastWriteTime.QuadPart = 132223104000000000LL; /* 2020-01-01 */
    bi.LastAccessTime.QuadPart = 132223104001234500LL;
    CHECK_ERR(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi - 1), ERROR_BAD_LENGTH);
    CHECK(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi));
    FILE_BASIC_INFO got;
    CHECK(GetFileInformationByHandleEx(h, FileBasicInfo, &got, sizeof got));
    CHECK(got.LastWriteTime.QuadPart == bi.LastWriteTime.QuadPart);
    CHECK(got.LastAccessTime.QuadPart == bi.LastAccessTime.QuadPart);
    memset(&bi, 0, sizeof bi);
    bi.FileAttributes = FILE_ATTRIBUTE_READONLY;
    CHECK(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi));
    CHECK(GetFileAttributesA("fi_s.txt") & FILE_ATTRIBUTE_READONLY);
    CHECK(GetFileInformationByHandleEx(h, FileBasicInfo, &got, sizeof got));
    CHECK(got.LastWriteTime.QuadPart == 132223104000000000LL); /* 0 left the times alone */
    /* a read-only file is not deleted unless the readonly attribute is ignored */
    BYTE del = TRUE;
    CHECK_ERR(SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del), ERROR_ACCESS_DENIED);
    FILE_DISPOSITION_INFO_EX dx = {FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE};
    CHECK(SetFileInformationByHandle(h, FileDispositionInfoEx, &dx, sizeof dx));
    dx.Flags = 0;
    CHECK(SetFileInformationByHandle(h, FileDispositionInfoEx, &dx, sizeof dx));
    bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    CHECK(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi));
    CHECK(!(GetFileAttributesA("fi_s.txt") & FILE_ATTRIBUTE_READONLY));
    bi.FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
    CHECK_ERR(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi), ERROR_INVALID_PARAMETER);
    bi.FileAttributes = 0;
    bi.CreationTime.QuadPart = -3;
    CHECK_ERR(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi), ERROR_INVALID_PARAMETER);
    bi.CreationTime.QuadPart = -1; /* suspends updates: accepted */
    CHECK(SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi));

    FILE_IO_PRIORITY_HINT_INFO ph = {IoPriorityHintLow};
    CHECK(SetFileInformationByHandle(h, FileIoPriorityHintInfo, &ph, sizeof ph));
    ph.PriorityHint = MaximumIoPriorityHintType;
    CHECK_ERR(SetFileInformationByHandle(h, FileIoPriorityHintInfo, &ph, sizeof ph), ERROR_INVALID_PARAMETER);
    FILE_CASE_SENSITIVE_INFO cs = {0};
    CHECK_ERR(SetFileInformationByHandle(h, FI_CaseSensitive, &cs, sizeof cs), ERROR_INVALID_PARAMETER);

    /* disposition: pending until the handle closes, and it can be taken back */
    FILE_STANDARD_INFO si;
    del = TRUE;
    CHECK(SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del));
    CHECK(GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) && si.DeletePending);
    del = FALSE;
    CHECK(SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del));
    CHECK(GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) && !si.DeletePending);
    dx.Flags = 0x80;
    CHECK_ERR(SetFileInformationByHandle(h, FileDispositionInfoEx, &dx, sizeof dx), ERROR_INVALID_PARAMETER);
    CHECK_ERR(SetFileInformationByHandle(h, FileDispositionInfoEx, &dx, 2), ERROR_BAD_LENGTH);
    CloseHandle(h);
    CHECK(exists("fi_s.txt"));
    h = open_rw("fi_s.txt", OPEN_EXISTING);
    del = TRUE;
    CHECK(SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del));
    CHECK(exists("fi_s.txt"));
    CloseHandle(h);
    CHECK(!exists("fi_s.txt"));
}

static void test_rename(void)
{
    CreateDirectoryA("fi_rdir", NULL);
    make_file("fi_r1.txt", "one");
    make_file("fi_r2.txt", "two");
    HANDLE h = open_rw("fi_r1.txt", OPEN_EXISTING);
    DWORD n;

    /* a bare name renames in the file's own directory */
    n = rename_info(L"fi_r3.txt", 0, NULL);
    CHECK(SetFileInformationByHandle(h, FileRenameInfo, big, n));
    CHECK(!exists("fi_r1.txt") && exists("fi_r3.txt"));
    CHECK(GetFileInformationByHandleEx(h, FileNameInfo, big, sizeof big) && name_ends(L"\\fi_r3.txt"));

    /* an existing target: ERROR_ALREADY_EXISTS unless ReplaceIfExists (one byte: the rest is ignored) */
    n = rename_info(L"fi_r2.txt", 0xabcdef00, NULL);
    CHECK_ERR(SetFileInformationByHandle(h, FileRenameInfo, big, n), ERROR_ALREADY_EXISTS);
    n = rename_info(L"fi_r2.txt", 0xabcdef01, NULL);
    CHECK(SetFileInformationByHandle(h, FileRenameInfo, big, n));
    CHECK(!exists("fi_r3.txt") && exists("fi_r2.txt"));
    char buf[8] = {0};
    DWORD got = 0;
    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    CHECK(ReadFile(h, buf, sizeof buf, &got, NULL) && got == 3 && !strcmp(buf, "one"));

    /* a full path, through FileRenameInfoEx and its flags */
    WCHAR cwd[MAX_PATH], target[MAX_PATH + 32];
    GetCurrentDirectoryW(MAX_PATH, cwd);
    swprintf(target, MAX_PATH + 32, L"%ls\\fi_rdir\\moved.txt", cwd);
    n = rename_info(target, 0x10, NULL);
    CHECK_ERR(SetFileInformationByHandle(h, FileRenameInfoEx, big, n), ERROR_INVALID_PARAMETER);
    n = rename_info(target, FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS, NULL);
    CHECK(SetFileInformationByHandle(h, FileRenameInfoEx, big, n));
    CHECK(!exists("fi_r2.txt") && exists("fi_rdir\\moved.txt"));

    /* relative to RootDirectory */
    HANDLE dir = open_dir("fi_rdir");
    CHECK(dir != INVALID_HANDLE_VALUE);
    n = rename_info(L"rooted.txt", 0, dir);
    CHECK(SetFileInformationByHandle(h, FileRenameInfo, big, n));
    CHECK(exists("fi_rdir\\rooted.txt") && !exists("fi_rdir\\moved.txt"));

    /* a change of case only */
    n = rename_info(L"Rooted.TXT", 0, NULL);
    CHECK(SetFileInformationByHandle(h, FileRenameInfo, big, n));
    WIN32_FIND_DATAA fd;
    HANDLE fh = FindFirstFileA("fi_rdir\\rooted.txt", &fd);
    CHECK(fh != INVALID_HANDLE_VALUE && !strcmp(fd.cFileName, "Rooted.TXT"));
    if (fh != INVALID_HANDLE_VALUE)
        FindClose(fh);

    /* sizes and lengths */
    n = rename_info(L"x.txt", 0, NULL);
    CHECK_ERR(SetFileInformationByHandle(h, FileRenameInfo, big, sizeof(FILE_RENAME_INFO) - 1), ERROR_BAD_LENGTH);
    ((FILE_RENAME_INFO *)big)->FileNameLength = 3;
    CHECK_ERR(SetFileInformationByHandle(h, FileRenameInfo, big, n), ERROR_INVALID_PARAMETER);
    ((FILE_RENAME_INFO *)big)->FileNameLength = 4096;
    CHECK_ERR(SetFileInformationByHandle(h, FileRenameInfo, big, n), ERROR_INVALID_PARAMETER);

    /* the disposition follows the new name */
    BYTE del = TRUE;
    CHECK(SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof del));
    CloseHandle(h);
    CHECK(!exists("fi_rdir\\Rooted.TXT"));
    CloseHandle(dir);
}

/* walks one buffer of directory entries; returns how many there were and the name of each */
static int walk(FILE_INFO_BY_HANDLE_CLASS cls, BYTE *b, char names[][64], int max)
{
    int k = 0;
    for (BYTE *e = b; k < max;) {
        const WCHAR *nm;
        DWORD len, next;
        if (cls == FileIdBothDirectoryInfo) {
            FILE_ID_BOTH_DIR_INFO *d = (FILE_ID_BOTH_DIR_INFO *)e;
            nm = d->FileName, len = d->FileNameLength, next = d->NextEntryOffset;
        } else if (cls == FileFullDirectoryInfo) {
            FILE_FULL_DIR_INFO *d = (FILE_FULL_DIR_INFO *)e;
            nm = d->FileName, len = d->FileNameLength, next = d->NextEntryOffset;
        } else {
            FILE_ID_EXTD_DIR_INFO *d = (FILE_ID_EXTD_DIR_INFO *)e;
            nm = d->FileName, len = d->FileNameLength, next = d->NextEntryOffset;
        }
        int c = WideCharToMultiByte(CP_UTF8, 0, nm, (int)(len / 2), names[k], 63, NULL, NULL);
        names[k++][c] = 0;
        if (!next)
            break;
        if (next % 8)
            return -1; /* entries are 8-aligned */
        e += next;
    }
    return k;
}

static void test_directory(void)
{
    CreateDirectoryA("fi_dir", NULL);
    CreateDirectoryA("fi_dir\\sub", NULL);
    make_file("fi_dir\\one.txt", "1");
    make_file("fi_dir\\two.txt", "22");
    HANDLE d = open_dir("fi_dir");
    CHECK(d != INVALID_HANDLE_VALUE);
    char names[16][64];

    CHECK(offsetof(FILE_ID_BOTH_DIR_INFO, FileId) == 96 && offsetof(FILE_ID_BOTH_DIR_INFO, FileName) == 104);
    CHECK(offsetof(FILE_FULL_DIR_INFO, FileName) == 68 && offsetof(FILE_ID_EXTD_DIR_INFO, FileName) == 88);

    /* everything in one buffer, then ERROR_NO_MORE_FILES; the Restart class starts over */
    CHECK(GetFileInformationByHandleEx(d, FileIdBothDirectoryInfo, big, sizeof big));
    int k = walk(FileIdBothDirectoryInfo, big, names, 16);
    CHECK(k == 5 && !strcmp(names[0], ".") && !strcmp(names[1], "..") && !strcmp(names[2], "one.txt") &&
          !strcmp(names[3], "sub") && !strcmp(names[4], "two.txt"));
    {
        FILE_ID_BOTH_DIR_INFO *e = (FILE_ID_BOTH_DIR_INFO *)big;
        e = (FILE_ID_BOTH_DIR_INFO *)((BYTE *)e + e->NextEntryOffset);
        e = (FILE_ID_BOTH_DIR_INFO *)((BYTE *)e + e->NextEntryOffset); /* one.txt */
        HANDLE f = CreateFileA("fi_dir\\one.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        BY_HANDLE_FILE_INFORMATION bhi;
        GetFileInformationByHandle(f, &bhi);
        CloseHandle(f);
        CHECK(e->EndOfFile.QuadPart == 1 && !(e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY));
        CHECK(e->FileId.QuadPart == (LONGLONG)(((ULONGLONG)bhi.nFileIndexHigh << 32) | bhi.nFileIndexLow));
        CHECK(e->LastWriteTime.LowPart == bhi.ftLastWriteTime.dwLowDateTime);
        e = (FILE_ID_BOTH_DIR_INFO *)((BYTE *)e + e->NextEntryOffset); /* sub */
        CHECK((e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && e->EndOfFile.QuadPart == 0);
    }
    CHECK_ERR(GetFileInformationByHandleEx(d, FileIdBothDirectoryInfo, big, sizeof big), ERROR_NO_MORE_FILES);
    CHECK(GetFileInformationByHandleEx(d, FileIdBothDirectoryRestartInfo, big, sizeof big));
    CHECK(walk(FileIdBothDirectoryInfo, big, names, 16) == 5);

    /* a small buffer: one entry per call, none lost */
    CHECK_ERR(GetFileInformationByHandleEx(d, FileFullDirectoryRestartInfo, big, sizeof(FILE_FULL_DIR_INFO) - 1),
              ERROR_BAD_LENGTH);
    CHECK(GetFileInformationByHandleEx(d, FileFullDirectoryRestartInfo, big, 96));
    int total = walk(FileFullDirectoryInfo, big, names, 16), calls = 1;
    while (GetFileInformationByHandleEx(d, FileFullDirectoryInfo, big, 96)) {
        total += walk(FileFullDirectoryInfo, big, names, 16);
        calls++;
    }
    CHECK(GetLastError() == ERROR_NO_MORE_FILES);
    CHECK(total == 5 && calls == 5);

    /* an entry whose name does not fit: ERROR_MORE_DATA, kept for the next call */
    FILE_ID_EXTD_DIR_INFO *x = (FILE_ID_EXTD_DIR_INFO *)big;
    CHECK(GetFileInformationByHandleEx(d, FileIdExtdDirectoryRestartInfo, big, sizeof(FILE_ID_EXTD_DIR_INFO)));
    CHECK(GetFileInformationByHandleEx(d, FileIdExtdDirectoryInfo, big, sizeof(FILE_ID_EXTD_DIR_INFO)));
    CHECK(x->FileNameLength == 4 && x->FileName[0] == L'.' && x->FileName[1] == L'.');
    CHECK_ERR(GetFileInformationByHandleEx(d, FileIdExtdDirectoryInfo, big, sizeof(FILE_ID_EXTD_DIR_INFO)),
              ERROR_MORE_DATA);
    CHECK(x->FileNameLength == 14);
    CHECK(GetFileInformationByHandleEx(d, FileIdExtdDirectoryInfo, big, sizeof big));
    k = walk(FileIdExtdDirectoryInfo, big, names, 16);
    CHECK(k == 3 && !strcmp(names[0], "one.txt") && !strcmp(names[2], "two.txt"));

    /* a directory as a file */
    FILE_STANDARD_INFO si;
    CHECK(GetFileInformationByHandleEx(d, FileStandardInfo, &si, sizeof si) && si.Directory && si.EndOfFile.QuadPart == 0);
    FILE_BASIC_INFO bi;
    CHECK(GetFileInformationByHandleEx(d, FileBasicInfo, &bi, sizeof bi) && (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY));
    CHECK_ERR(GetFileInformationByHandleEx(d, FileStreamInfo, big, sizeof big), ERROR_HANDLE_EOF);
    CHECK(GetFileInformationByHandleEx(d, FileNameInfo, big, sizeof big) && name_ends(L"\\fi_dir"));
    FILE_END_OF_FILE_INFO eof = {{.QuadPart = 0}};
    CHECK_ERR(SetFileInformationByHandle(d, FileEndOfFileInfo, &eof, sizeof eof), ERROR_INVALID_PARAMETER);
    FILE_CASE_SENSITIVE_INFO cs = {0};
    CHECK(SetFileInformationByHandle(d, FI_CaseSensitive, &cs, sizeof cs));
    cs.Flags = FILE_CS_FLAG_CASE_SENSITIVE_DIR;
    CHECK_ERR(SetFileInformationByHandle(d, FI_CaseSensitive, &cs, sizeof cs), ERROR_NOT_SUPPORTED);
    cs.Flags = 2;
    CHECK_ERR(SetFileInformationByHandle(d, FI_CaseSensitive, &cs, sizeof cs), ERROR_INVALID_PARAMETER);

    /* deleting directories: a non-empty one refuses, an empty one goes when its handle closes */
    BYTE del = TRUE;
    CHECK_ERR(SetFileInformationByHandle(d, FileDispositionInfo, &del, sizeof del), ERROR_DIR_NOT_EMPTY);
    CloseHandle(d);
    HANDLE sub = open_dir("fi_dir\\sub");
    CHECK(SetFileInformationByHandle(sub, FileDispositionInfo, &del, sizeof del));
    CHECK(exists("fi_dir\\sub"));
    CloseHandle(sub);
    CHECK(!exists("fi_dir\\sub"));

    /* a scan of an empty directory still has . and .. ; a closed handle drops its scan */
    CreateDirectoryA("fi_empty", NULL);
    HANDLE e = open_dir("fi_empty");
    CHECK(GetFileInformationByHandleEx(e, FileFullDirectoryInfo, big, sizeof big) &&
          walk(FileFullDirectoryInfo, big, names, 16) == 2);
    CloseHandle(e);
    e = open_dir("fi_empty");
    CHECK(GetFileInformationByHandleEx(e, FileFullDirectoryInfo, big, sizeof big) &&
          walk(FileFullDirectoryInfo, big, names, 16) == 2);
    CloseHandle(e);
}

int main(void)
{
    test_dll_directories();
    test_query_file();
    test_set_file();
    test_rename();
    test_directory();
    printf("done fails=%d\n", fails);
    return fails != 0;
}
