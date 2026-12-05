/* A program for tests/preflight.sh: it draws with Direct3D 9 (imported), loads the Steam API and
 * XInput by name, the way games do. preflight must ask for DXVK's d3d9.dll and for --steam. It is
 * only read, never run. */
#include <windows.h>
#include <d3d9.h>

int main(void)
{
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    HMODULE steam = LoadLibraryA("steam_api64.dll");
    HMODULE pad = LoadLibraryA("xinput1_4.dll");
    return d3d && steam && pad ? 0 : 1;
}
