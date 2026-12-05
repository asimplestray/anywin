/* Windows path normalization in kernel32 (runtime/file.c win_full_path, runtime/util.c aw_unix_path):
 *  - a drive-relative path ("Z:.", "Z:name") is relative to that drive's current directory, which is the
 *    process's current directory on its own drive (the MSVC CRT's _getcwd asks GetFullPathNameA("X:."));
 *  - a path that does not end in a separator loses its trailing spaces and periods, in GetFullPathName and
 *    when a file is opened ("DATA\DEFAULT.IDE " opens DATA\DEFAULT.IDE), unless its last segment is "." or "..".
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    if (!c)
        fails++;
}

static int opens(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    CloseHandle(h);
    return 1;
}

int main(void)
{
    char cwd[MAX_PATH], buf[MAX_PATH], want[MAX_PATH + 32], rel[8];
    check(GetCurrentDirectoryA(sizeof cwd, cwd) > 2 && cwd[1] == ':', "GetCurrentDirectoryA has a drive");
    size_t cl = strlen(cwd);
    const char *sep = cwd[cl - 1] == '\\' ? "" : "\\";

    /* drive-relative paths on the current drive */
    snprintf(rel, sizeof rel, "%c:.", cwd[0]);
    DWORD n = GetFullPathNameA(rel, sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, cwd), "GetFullPathNameA(\"X:.\") is the current directory");
    snprintf(rel, sizeof rel, "%c:sub", cwd[0]);
    snprintf(want, sizeof want, "%s%ssub", cwd, sep);
    n = GetFullPathNameA(rel, sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, want), "GetFullPathNameA(\"X:sub\") is below the current directory");
    /* another drive: its root (no per-drive directory was set) */
    char other = (char)((cwd[0] | 32) == 'q' ? 'R' : 'Q');
    snprintf(rel, sizeof rel, "%c:dir", other);
    snprintf(want, sizeof want, "%c:\\dir", other);
    n = GetFullPathNameA(rel, sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, want), "GetFullPathNameA(\"Q:dir\") is relative to that drive's root");

    /* trailing spaces and periods */
    snprintf(want, sizeof want, "%s%sdata\\file.ide", cwd, sep);
    n = GetFullPathNameA("data\\file.ide  ", sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, want), "GetFullPathNameA drops trailing spaces");
    n = GetFullPathNameA("data\\file.ide. .", sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, want), "GetFullPathNameA drops trailing periods and spaces");
    snprintf(want, sizeof want, "%s%sdata\\", cwd, sep);
    n = GetFullPathNameA("data\\", sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, want), "GetFullPathNameA keeps a trailing separator");
    n = GetFullPathNameA("data\\..", sizeof buf, buf, NULL);
    check(n > 0 && !_stricmp(buf, cwd), "GetFullPathNameA resolves a last segment of \"..\"");

    /* opening */
    CreateDirectoryA("data", NULL);
    HANDLE h = CreateFileA("data\\file.ide", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    check(h != INVALID_HANDLE_VALUE, "create data\\file.ide");
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(h, "x", 1, &w, NULL);
        CloseHandle(h);
    }
    check(opens("data\\file.ide"), "open data\\file.ide");
    check(opens("data\\file.ide "), "open \"data\\file.ide \" (trailing space)");
    check(opens("DATA\\FILE.IDE "), "open \"DATA\\FILE.IDE \" (other case, trailing space)");
    check(opens("data\\file.ide."), "open \"data\\file.ide.\" (trailing period)");
    check(!opens("data\\file.id"), "a different name does not open");
    FILE *f = fopen("data\\file.ide ", "rb");
    check(f != NULL, "fopen with a trailing space");
    if (f)
        fclose(f);
    DeleteFileA("data\\file.ide");
    RemoveDirectoryA("data");
    printf("done fails=%d\n", fails);
    return fails != 0;
}
