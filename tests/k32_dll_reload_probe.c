/* A DLL loaded again after its last FreeLibrary starts from its initial data, as a fresh mapping
 * does on Windows: initialised and zero-initialised globals and DllMain's state are reset.
 * Prints "ok/FAIL <name>" and "done fails=N". */
#include <windows.h>
#include <stdio.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

int main(void)
{
    for (int round = 0; round < 3; round++) {
        HMODULE h = LoadLibraryA("k32_dll_reload_lib.dll");
        CHECK("load", h != NULL);
        if (!h)
            break;
        int *data = (int *)GetProcAddress(h, "reload_data");
        int *bss = (int *)GetProcAddress(h, "reload_bss");
        int (*attaches)(void) = (int (*)(void))GetProcAddress(h, "reload_attaches");
        CHECK("exports", data && bss && attaches);
        if (!data || !bss || !attaches)
            break;
        CHECK("initialised data is fresh", *data == 1234);
        CHECK("zero-initialised data is fresh", *bss == 0);
        CHECK("DllMain state is fresh", attaches() == 1);
        HMODULE again = LoadLibraryA("k32_dll_reload_lib.dll"); /* a second reference keeps the state */
        *data = 4321;
        *bss = 77;
        FreeLibrary(again);
        CHECK("still loaded keeps the data", *data == 4321 && attaches() == 1);
        FreeLibrary(h);
    }
    /* a DllMain that refused PROCESS_ATTACH: Windows unmaps the image, so the next load starts from
     * fresh data, a fresh header and the header's own protection */
    SetEnvironmentVariableA("K32_RELOAD_REFUSE", "1");
    SetLastError(0);
    CHECK("refused attach fails the load", LoadLibraryA("k32_dll_reload_refuse.dll") == NULL);
    CHECK("refused attach: ERROR_DLL_INIT_FAILED", GetLastError() == ERROR_DLL_INIT_FAILED);
    SetEnvironmentVariableA("K32_RELOAD_REFUSE", NULL);
    HMODULE r = LoadLibraryA("k32_dll_reload_refuse.dll");
    CHECK("load after a refused attach", r != NULL);
    if (r) {
        int *data = (int *)GetProcAddress(r, "refuse_data");
        int (*attaches)(void) = (int (*)(void))GetProcAddress(r, "refuse_attaches");
        int (*hdr)(void) = (int (*)(void))GetProcAddress(r, "refuse_header_byte");
        CHECK("refuse exports", data && attaches && hdr);
        if (data && attaches && hdr) {
            CHECK("after a refused attach: initialised data is fresh", *data == 1234);
            CHECK("after a refused attach: DllMain state is fresh", attaches() == 1);
            BYTE file_byte = 0;
            HANDLE f = CreateFileA("k32_dll_reload_refuse.dll", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            DWORD got = 0;
            if (f != INVALID_HANDLE_VALUE) {
                SetFilePointer(f, 2, NULL, FILE_BEGIN);
                ReadFile(f, &file_byte, 1, &got, NULL);
                CloseHandle(f);
            }
            CHECK("after a refused attach: the PE header is fresh", got == 1 && hdr() == file_byte &&
                                                                     ((BYTE *)r)[2] == file_byte);
            MEMORY_BASIC_INFORMATION mbi;
            CHECK("after a refused attach: the header page is read-only again",
                  VirtualQuery(r, &mbi, sizeof mbi) && mbi.Protect == PAGE_READONLY);
        }
        FreeLibrary(r);
    }
    printf("done fails=%d\n", fails);
    return fails != 0;
}
