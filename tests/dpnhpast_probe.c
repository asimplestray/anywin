/* The DirectPlay NAT Helper module (runtime/dpnhpast.c): it exists, as on every Windows since DirectX 8.1
 * (the DirectX SDK's GetDXVersion loads it as the 8.1 marker), and has no NAT helper: LoadLibrary,
 * GetProcAddress and FreeLibrary succeed, DirectPlayNATHelpCreate fails with DPNHERR_GENERIC and the COM
 * class is not available.
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>

typedef HRESULT(WINAPI *create_fn)(const GUID *, void **);
typedef HRESULT(WINAPI *gco_fn)(const GUID *, const GUID *, void **);
typedef HRESULT(WINAPI *unload_fn)(void);

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    if (!c)
        fails++;
}

int main(void)
{
    static const GUID iid = {0x154940b6, 0x2278, 0x4a2f, {0x91, 0x01, 0x9b, 0xa9, 0xf4, 0x31, 0xf6, 0x03}};
    HMODULE m = LoadLibraryA("dpnhpast.dll");
    check(m != NULL, "LoadLibrary(\"dpnhpast.dll\")");
    HMODULE m2 = LoadLibraryA("DPNHPAST");
    check(m2 == m, "LoadLibrary by another spelling gives the same module");
    create_fn create = m ? (create_fn)GetProcAddress(m, "DirectPlayNATHelpCreate") : NULL;
    gco_fn gco = m ? (gco_fn)GetProcAddress(m, "DllGetClassObject") : NULL;
    unload_fn unload = m ? (unload_fn)GetProcAddress(m, "DllCanUnloadNow") : NULL;
    check(create && gco && unload, "GetProcAddress finds the exports");
    if (create) {
        void *p = (void *)1;
        check(create(&iid, &p) == E_FAIL && p == NULL, "DirectPlayNATHelpCreate fails with DPNHERR_GENERIC");
        check(create(&iid, NULL) == E_POINTER, "DirectPlayNATHelpCreate(NULL) is E_POINTER");
    }
    if (gco) {
        void *p = (void *)1;
        check(gco(&iid, &IID_IClassFactory, &p) == CLASS_E_CLASSNOTAVAILABLE && p == NULL,
              "DllGetClassObject: CLASS_E_CLASSNOTAVAILABLE");
    }
    if (unload)
        check(unload() == S_OK, "DllCanUnloadNow: S_OK");
    check(m2 && FreeLibrary(m2), "FreeLibrary");
    check(m && FreeLibrary(m), "FreeLibrary again");
    printf("done fails=%d\n", fails);
    return fails != 0;
}
