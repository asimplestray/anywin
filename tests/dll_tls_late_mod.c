/* fixture tlslate.dll for tests/dll_tls_late.sh: an initialised native TLS variable (clang
 * -fms-extensions __declspec(thread), a .tls section). The exe loads this DLL after other threads
 * already exist; each of them must get the block with the template value. */
#include <windows.h>

__declspec(thread) int tl_value = 1234;

__declspec(dllexport) int tl_get(void) { return tl_value; }
__declspec(dllexport) void tl_set(int v) { tl_value = v; }
__declspec(dllexport) int *tl_addr(void) { return &tl_value; }
