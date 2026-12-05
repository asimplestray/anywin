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
    printf("done fails=%d\n", fails);
    return fails != 0;
}
