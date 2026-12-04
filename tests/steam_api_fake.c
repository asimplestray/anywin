/* A stand-in for Valve's steam_api64.dll, used by tests/steam_api.sh. Built with MinGW and embedded
 * by the relinker like the real one that a game ships.
 *
 * It finds the Steam client the way Valve's DLL does on Windows: the registry key
 * HKCU\Software\Valve\Steam\ActiveProcess holds the client's path (SteamClientDll64) and the pid
 * of the running Steam process, which must be alive; then LoadLibraryEx() of that path and
 * GetProcAddress() of the client's exports. Everything after that (the interface calls through
 * MSVC vtables, callbacks, call results) is the game's business: tests/steam_api_probe.c.
 *
 * Build: x86_64-w64-mingw32-gcc -shared -o steam_api64.dll tests/steam_api_fake.c */
#include <windows.h>
#include <stdio.h>

static HMODULE client;

/* 1 when the client was loaded; else 0 and the reason in why */
__declspec(dllexport) int SteamFake_Init(char *why, int len)
{
    HKEY k;
    char path[MAX_PATH];
    DWORD type, pid = 0, cb = sizeof path, pcb = sizeof pid;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &k)) {
        snprintf(why, len, "no ActiveProcess key");
        return 0;
    }
    LONG rpath = RegQueryValueExA(k, "SteamClientDll64", NULL, &type, (BYTE *)path, &cb);
    LONG rpid = RegQueryValueExA(k, "pid", NULL, &type, (BYTE *)&pid, &pcb);
    RegCloseKey(k);
    if (rpath) {
        snprintf(why, len, "no SteamClientDll64");
        return 0;
    }
    if (rpid || !pid) {
        snprintf(why, len, "Steam is not running (pid %lu)", (unsigned long)pid);
        return 0;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD code = 0;
    if (!h || !GetExitCodeProcess(h, &code) || code != STILL_ACTIVE) {
        snprintf(why, len, "Steam is not running (pid %lu is gone)", (unsigned long)pid);
        if (h)
            CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    client = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!client) {
        snprintf(why, len, "cannot load %s (error %lu)", path, (unsigned long)GetLastError());
        return 0;
    }
    snprintf(why, len, "%s", path);
    return 1;
}

__declspec(dllexport) void *SteamFake_Proc(const char *name)
{
    return client ? (void *)GetProcAddress(client, name) : NULL;
}
