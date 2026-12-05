/* shell32: SHFileOperationA/W (FO_COPY, FO_MOVE, FO_RENAME, FO_DELETE on double-NUL lists of
 * files and directory trees, FOF_MULTIDESTFILES, FOF_FILESONLY, wildcards) and ShellExecuteExA/W failures
 * (hInstApp and the last error). SHFILEOPSTRUCTA is packed (30 bytes) on x86. Built for x86 and
 * x64 (tests/shell32_fileop.sh); runs in its own work directory. */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

#ifdef _WIN64
_Static_assert(sizeof(SHFILEOPSTRUCTA) == 56 && sizeof(SHELLEXECUTEINFOA) == 112, "x64 layouts");
#else
_Static_assert(sizeof(SHFILEOPSTRUCTA) == 30 && sizeof(SHELLEXECUTEINFOA) == 60, "x86 layouts");
#endif

static void put(const char *path, const char *text)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    WriteFile(h, text, (DWORD)strlen(text), &n, NULL);
    CloseHandle(h);
}

static int has(const char *path, const char *text)
{
    char buf[64] = "";
    DWORD n = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    ReadFile(h, buf, sizeof buf - 1, &n, NULL);
    CloseHandle(h);
    buf[n] = 0;
    return !strcmp(buf, text);
}

static int exists(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

/* list: entries separated by '|' -> a double-NUL list */
static const char *list(char *buf, const char *entries)
{
    size_t n = strlen(entries);
    memcpy(buf, entries, n + 1);
    buf[n + 1] = 0;
    for (size_t i = 0; i < n; i++)
        if (buf[i] == '|')
            buf[i] = 0;
    return buf;
}

static int op(UINT func, const char *from, const char *to, FILEOP_FLAGS extra)
{
    char f[512], t[512];
    SHFILEOPSTRUCTA o;
    memset(&o, 0, sizeof o);
    o.wFunc = func;
    o.pFrom = list(f, from);
    o.pTo = to ? list(t, to) : NULL;
    o.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_NOCONFIRMMKDIR | extra;
    o.fAnyOperationsAborted = 5;
    int r = SHFileOperationA(&o);
    if (o.fAnyOperationsAborted)
        printf("     (operation aborted flag set)\n");
    return r;
}

int main(void)
{
    CreateDirectoryA("src", NULL);
    put("src\\a.txt", "alpha");
    put("src\\b.txt", "beta");
    CreateDirectoryA("src\\sub", NULL);
    put("src\\sub\\c.txt", "gamma");

    CHK(op(FO_COPY, "src\\a.txt", "copy1.txt", 0) == 0 && has("copy1.txt", "alpha") && has("src\\a.txt", "alpha"), "FO_COPY one file");
    CreateDirectoryA("dst", NULL);
    CHK(op(FO_COPY, "src\\a.txt|src\\b.txt", "dst", 0) == 0 && has("dst\\a.txt", "alpha") && has("dst\\b.txt", "beta"), "FO_COPY two files into a directory");
    CHK(op(FO_COPY, "src\\a.txt|src\\b.txt", "newdir", 0) == 0 && has("newdir\\a.txt", "alpha") && has("newdir\\b.txt", "beta"),
        "FO_COPY two files to a new directory");
    CHK(op(FO_COPY, "src\\a.txt|src\\b.txt", "m1.txt|m2.txt", FOF_MULTIDESTFILES) == 0 && has("m1.txt", "alpha") && has("m2.txt", "beta"),
        "FO_COPY with FOF_MULTIDESTFILES");
    CHK(op(FO_COPY, "src", "tree", 0) == 0 && has("tree\\sub\\c.txt", "gamma") && has("tree\\a.txt", "alpha"), "FO_COPY a directory tree");

    CHK(op(FO_MOVE, "copy1.txt", "dst", 0) == 0 && !exists("copy1.txt") && has("dst\\copy1.txt", "alpha"), "FO_MOVE into a directory");
    CHK(op(FO_MOVE, "m1.txt", "moved.txt", 0) == 0 && !exists("m1.txt") && has("moved.txt", "alpha"), "FO_MOVE to a new name");
    CHK(op(FO_RENAME, "m2.txt", "renamed.txt", 0) == 0 && !exists("m2.txt") && has("renamed.txt", "beta"), "FO_RENAME");
    CHK(op(FO_MOVE, "tree", "dst", 0) == 0 && !exists("tree") && has("dst\\tree\\sub\\c.txt", "gamma"), "FO_MOVE a directory tree");

    CHK(op(FO_DELETE, "moved.txt|renamed.txt", NULL, 0) == 0 && !exists("moved.txt") && !exists("renamed.txt"), "FO_DELETE two files");
    CreateDirectoryA("dst\\keep", NULL);
    CHK(op(FO_DELETE, "dst\\*.*", NULL, FOF_FILESONLY) == 0 && exists("dst\\keep") && exists("dst\\tree") && !exists("dst\\a.txt") && !exists("dst\\copy1.txt"),
        "FO_DELETE of a wildcard with FOF_FILESONLY keeps directories");
    CHK(op(FO_COPY, "src\\*.TXT", "newdir", 0) == 0 && has("newdir\\a.txt", "alpha") && !exists("newdir\\sub"), "FO_COPY of a wildcard (no case)");
    CHK(op(FO_DELETE, "dst", NULL, 0) == 0 && !exists("dst"), "FO_DELETE a directory tree");
    CHK(op(FO_DELETE, "no-such-file.txt", NULL, 0) != 0, "FO_DELETE of a missing file fails");

    /* the wide entry point */
    SHFILEOPSTRUCTW w;
    memset(&w, 0, sizeof w);
    w.wFunc = FO_COPY;
    w.pFrom = L"src\\b.txt\0";
    w.pTo = L"wide.txt\0";
    w.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    CHK(SHFileOperationW(&w) == 0 && has("wide.txt", "beta"), "SHFileOperationW FO_COPY");
    w.wFunc = FO_DELETE;
    w.pFrom = L"wide.txt\0newdir\0src\0";
    w.pTo = NULL;
    CHK(SHFileOperationW(&w) == 0 && !exists("wide.txt") && !exists("newdir") && !exists("src"), "SHFileOperationW FO_DELETE");

    SHELLEXECUTEINFOA sei;
    memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = "open";
    sei.lpFile = "no-such-document.txt";
    sei.nShow = SW_HIDE;
    sei.hProcess = (HANDLE)1;
    SetLastError(0);
    CHK(!ShellExecuteExA(&sei) && GetLastError() == ERROR_FILE_NOT_FOUND, "ShellExecuteExA missing file (err %lu)", GetLastError());
    CHK((INT_PTR)sei.hInstApp == SE_ERR_FNF && sei.hProcess == NULL, "hInstApp SE_ERR_FNF (%ld)", (long)(INT_PTR)sei.hInstApp);
    SHELLEXECUTEINFOW seiw;
    memset(&seiw, 0, sizeof seiw);
    seiw.cbSize = sizeof seiw;
    seiw.fMask = SEE_MASK_FLAG_NO_UI;
    seiw.lpFile = L"no-such-program.exe";
    SetLastError(0);
    CHK(!ShellExecuteExW(&seiw) && GetLastError() == ERROR_FILE_NOT_FOUND && (INT_PTR)seiw.hInstApp == SE_ERR_FNF, "ShellExecuteExW missing program");
    printf("shell32_fileop: %d failures\n", fails);
    return fails != 0;
}
