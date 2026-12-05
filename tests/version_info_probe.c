/* version.dll: GetFileVersionInfoSize / GetFileVersionInfo / VerQueryValue (A and W) on the
 * program's own exe, on the DLL it links with (both read from the program's image), on a plug-in
 * DLL on disk that is not linked in, and on files without version information. Built for x86 and
 * x64 (tests/version_info.sh). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

__declspec(dllimport) int __stdcall verdll_answer(void);

static void check_file(const char *path, int major, int minor, const char *desc_key, const char *desc)
{
    DWORD handle = 1;
    DWORD sz = GetFileVersionInfoSizeA(path, &handle);
    CHK(sz > 0 && handle == 0, "%s: GetFileVersionInfoSizeA %lu", path, (unsigned long)sz);
    if (!sz)
        return;
    BYTE *buf = malloc(sz);
    CHK(GetFileVersionInfoA(path, 0, sz, buf), "%s: GetFileVersionInfoA", path);
    VS_FIXEDFILEINFO *ff = NULL;
    UINT len = 0;
    CHK(VerQueryValueA(buf, "\\", (void **)&ff, &len) && ff && len == sizeof *ff, "%s: root block (len %u)", path, len);
    if (ff) {
        CHK(ff->dwSignature == 0xFEEF04BD, "%s: VS_FIXEDFILEINFO signature", path);
        CHK(HIWORD(ff->dwFileVersionMS) == major && LOWORD(ff->dwFileVersionMS) == minor,
            "%s: file version %u.%u.%u.%u", path, HIWORD(ff->dwFileVersionMS), LOWORD(ff->dwFileVersionMS),
            HIWORD(ff->dwFileVersionLS), LOWORD(ff->dwFileVersionLS));
    }
    char key[128];
    char *s = NULL;
    snprintf(key, sizeof key, "\\StringFileInfo\\040904b0\\%s", desc_key);
    CHK(VerQueryValueA(buf, key, (void **)&s, &len) && s && !strcmp(s, desc), "%s: %s '%s'", path, desc_key, s ? s : "(null)");
    WORD *tr = NULL;
    CHK(VerQueryValueA(buf, "\\VarFileInfo\\Translation", (void **)&tr, &len) && len == 4 && tr[0] == 0x409 && tr[1] == 1200, "%s: Translation", path);
    free(buf);
}

int main(void)
{
    CHK(verdll_answer() == 42, "the linked DLL works");
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    check_file(exe, 1, 2, "CompanyName", "anywin test");

    /* wide calls on the same file */
    WCHAR wexe[MAX_PATH];
    GetModuleFileNameW(NULL, wexe, MAX_PATH);
    DWORD sz = GetFileVersionInfoSizeW(wexe, NULL);
    BYTE *buf = malloc(sz ? sz : 1);
    CHK(sz && GetFileVersionInfoW(wexe, 0, sz, buf), "GetFileVersionInfoW");
    WCHAR *ws = NULL;
    UINT len = 0;
    CHK(VerQueryValueW(buf, L"\\StringFileInfo\\040904B0\\fileversion", (void **)&ws, &len) && ws && !wcscmp(ws, L"1.2.3.4") && len == 8,
        "VerQueryValueW, keys compared without case (len %u)", len);
    CHK(VerQueryValueW(buf, L"\\StringFileInfo\\040904b0\\ProductName", (void **)&ws, &len) && !wcscmp(ws, L"version probe"), "ProductName");
    void *p = NULL;
    SetLastError(0);
    CHK(!VerQueryValueW(buf, L"\\StringFileInfo\\040904b0\\Missing", &p, &len), "missing key fails");
    VS_FIXEDFILEINFO *ff = NULL;
    CHK(VerQueryValueW(buf, L"", (void **)&ff, &len) && ff && ff->dwSignature == 0xFEEF04BD, "empty path is the root");
    free(buf);

    /* the DLL linked with the program, by full path and by bare name */
    HMODULE dll = GetModuleHandleA("version_info_dll.dll");
    char dpath[MAX_PATH] = "";
    CHK(dll && GetModuleFileNameA(dll, dpath, sizeof dpath), "linked DLL path '%s'", dpath);
    check_file(dpath, 5, 6, "FileDescription", "linked dll");
    check_file("version_info_dll.dll", 5, 6, "FileDescription", "linked dll");

    /* a DLL on disk that the program does not link with */
    check_file("plugin.dll", 9, 6, "FileDescription", "plugin dll");

    DWORD h = 7;
    SetLastError(0);
    CHK(GetFileVersionInfoSizeA("no-such-file.dll", &h) == 0 && h == 0 && GetLastError() == ERROR_FILE_NOT_FOUND, "missing file (err %lu)", GetLastError());
    SetLastError(0);
    CHK(GetFileVersionInfoSizeA("plain.txt", NULL) == 0 && GetLastError() != 0, "not a PE file (err %lu)", GetLastError());
    printf("version_info: %d failures\n", fails);
    return fails != 0;
}
