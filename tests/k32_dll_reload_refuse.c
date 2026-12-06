/* DLL for tests/k32_dll_reload.sh: while K32_RELOAD_REFUSE is set, its DllMain does what a
 * self-unpacking DLL's stub does before it gives up (overwrites its initialised data, changes a byte
 * of its own PE header through VirtualProtect and leaves that page writable) and returns FALSE. */
#include <windows.h>
__declspec(dllexport) int refuse_data = 1234;
static int attaches;
static BYTE header_byte;
__declspec(dllexport) int refuse_attaches(void) { return attaches; }
__declspec(dllexport) int refuse_header_byte(void) { return header_byte; }
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *reserved)
{
    (void)reserved;
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;
    attaches++;
    header_byte = ((BYTE *)h)[2];
    if (!GetEnvironmentVariableA("K32_RELOAD_REFUSE", NULL, 0))
        return TRUE;
    refuse_data = 99;
    DWORD old;
    if (VirtualProtect(h, 4096, PAGE_READWRITE, &old))
        ((BYTE *)h)[2] ^= 0xFF;
    return FALSE;
}
