/* Win32 contract counterexample: CreateFile's dwShareMode.
 *
 * Microsoft's CreateFileW documentation, dwShareMode: "If this parameter is zero and CreateFile
 * succeeds, the file or device cannot be shared and cannot be opened again until the handle to the
 * file or device is closed." A conflicting second open must fail with ERROR_SHARING_VIOLATION.
 *
 * The first handle below is opened with dwShareMode = 0. The second asks for read access, which is
 * a sharing violation on Windows. anywin's CreateFileA/W ignore dwShareMode (runtime/file.c has
 * "(void)share;"), so the second open incorrectly succeeds.
 *
 * Built without a CRT (-nostdlib -e entry) so the PE imports only kernel32 functions. Prints one
 * PASS/FAIL line and exits 0 on Windows, 1 under anywin. Run from a writable directory. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void put(const char *s)
{
    DWORD n = 0, written;
    while (s[n])
        n++;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, n, &written, NULL);
}

void entry(void)
{
    const WCHAR *name = L"anywin-share-contract.tmp";

    HANDLE first = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
    if (first == INVALID_HANDLE_VALUE) {
        put("FAIL: could not create the test file\n");
        ExitProcess(2);
    }

    SetLastError(0);
    HANDLE second = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD error = GetLastError();

    if (second != INVALID_HANDLE_VALUE)
        CloseHandle(second);
    CloseHandle(first);
    DeleteFileW(name);

    if (second != INVALID_HANDLE_VALUE) {
        put("FAIL: CreateFileW ignored the first handle's share mode\n");
        ExitProcess(1);
    }
    if (error != ERROR_SHARING_VIOLATION) {
        put("FAIL: second CreateFileW returned the wrong error\n");
        ExitProcess(1);
    }
    put("PASS: share mode 0 denies a second open\n");
    ExitProcess(0);
}
