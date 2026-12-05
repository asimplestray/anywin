/* DLL for tests/k32_dll_reload.sh: initialised data, zero-initialised data and a DllMain counter. */
#include <windows.h>
__declspec(dllexport) int reload_data = 1234;
__declspec(dllexport) int reload_bss;
static int attaches;
__declspec(dllexport) int reload_attaches(void) { return attaches; }
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *reserved)
{
    (void)h, (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        attaches++;
    return TRUE;
}
