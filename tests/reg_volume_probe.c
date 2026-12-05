/* Probe for the registry default-value calls (RegOpenKey, RegSetValue, RegQueryValue, the A and W
 * forms), GetDriveType and GetVolumeInformation (A and W). Built with MinGW, for x86 and x86-64.
 * Prints "ok|FAIL <name>" per check and "done fails=N". Run it with a private HOME: the registry
 * lives there. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;

static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "ok" : "FAIL", name);
    if (!ok)
        fails++;
}

int main(void)
{
    HKEY k = NULL, k2 = NULL;
    char buf[256];
    LONG cb;
    LONG rc;

    /* RegOpenKey with a NULL or empty name on a predefined key returns that key */
    rc = RegOpenKeyA(HKEY_CURRENT_USER, NULL, &k);
    check("RegOpenKeyA NULL name is the same predefined key", rc == 0 && k == HKEY_CURRENT_USER);
    rc = RegOpenKeyA(HKEY_CURRENT_USER, "", &k);
    check("RegOpenKeyA empty name is the same predefined key", rc == 0 && k == HKEY_CURRENT_USER);

    /* RegSetValue creates the subkey, stores the default value, ignores cb */
    rc = RegSetValueA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe", REG_SZ, "hello", 999);
    check("RegSetValueA creates the subkey (cb ignored)", rc == 0);

    rc = RegOpenKeyA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe", &k);
    check("RegOpenKeyA finds the subkey", rc == 0 && k != NULL);

    rc = RegQueryValueExA(k, NULL, NULL, NULL, (BYTE *)buf, &(DWORD){sizeof buf});
    check("RegQueryValueExA reads the default value back", rc == 0 && strcmp(buf, "hello") == 0);

    cb = sizeof buf;
    rc = RegQueryValueA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe", buf, &cb);
    check("RegQueryValueA reads the default value of the subkey", rc == 0 && strcmp(buf, "hello") == 0 && cb == 6);

    cb = 0;
    rc = RegQueryValueA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe", NULL, &cb);
    check("RegQueryValueA with NULL data returns the size", rc == 0 && cb == 6);

    cb = 3;
    rc = RegQueryValueA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe", buf, &cb);
    check("RegQueryValueA too small: ERROR_MORE_DATA", rc == ERROR_MORE_DATA && cb == 6);

    /* a RegSetValue with a non-string type is refused */
    DWORD dword = 7;
    rc = RegSetValueA(HKEY_CURRENT_USER, "Software\\anywin_reg_probe_bad", REG_DWORD, (LPCSTR)&dword, 4);
    check("RegSetValueA non-REG_SZ type: ERROR_INVALID_PARAMETER", rc == ERROR_INVALID_PARAMETER);

    /* the wide forms */
    rc = RegOpenKeyW(HKEY_CURRENT_USER, L"Software\\anywin_reg_probe", &k2);
    check("RegOpenKeyW finds the subkey", rc == 0 && k2 != NULL);
    if (k2)
        RegCloseKey(k2);

    rc = RegSetValueW(HKEY_CURRENT_USER, L"Software\\anywin_reg_probe_w", REG_SZ, L"wide value", 0);
    check("RegSetValueW creates the subkey", rc == 0);
    WCHAR wbuf[64];
    cb = sizeof wbuf;
    rc = RegQueryValueW(HKEY_CURRENT_USER, L"Software\\anywin_reg_probe_w", wbuf, &cb);
    check("RegQueryValueW reads the wide value back", rc == 0 && wcscmp(wbuf, L"wide value") == 0);

    /* a missing subkey is not created by a lookup */
    k2 = NULL;
    rc = RegOpenKeyA(HKEY_CURRENT_USER, "Software\\anywin_reg_no_such_key", &k2);
    check("RegOpenKeyA missing subkey: ERROR_FILE_NOT_FOUND", rc == ERROR_FILE_NOT_FOUND && k2 == NULL);

    if (k)
        RegCloseKey(k);

    /* drives: Z: is the Unix root and always a fixed drive */
    check("GetDriveTypeA Z:\\ is DRIVE_FIXED", GetDriveTypeA("Z:\\") == DRIVE_FIXED);
    check("GetDriveTypeW Z:\\ is DRIVE_FIXED", GetDriveTypeW(L"Z:\\") == DRIVE_FIXED);
    check("GetDriveTypeA on a missing drive is DRIVE_NO_ROOT_DIR", GetDriveTypeA("Q:\\") == DRIVE_NO_ROOT_DIR);

    /* volume information of Z: */
    char vol[64] = "unset", fs[64] = "unset";
    DWORD serial = 0, maxc = 0, fl = 0;
    BOOL ok = GetVolumeInformationA("Z:\\", vol, sizeof vol, &serial, &maxc, &fl, fs, sizeof fs);
    printf("info fs=%s serial=%08lx maxcomp=%lu flags=%lx label=\"%s\"\n", fs, (unsigned long)serial,
           (unsigned long)maxc, (unsigned long)fl, vol);
    check("GetVolumeInformationA Z:\\ succeeds", ok);
    check("GetVolumeInformationA maxcomp is 255", maxc == 255);
    check("GetVolumeInformationA serial is the device number", serial != 0);
    check("GetVolumeInformationA fs name is set", fs[0] != 0);
    check("GetVolumeInformationA label is empty", ok && vol[0] == 0);
    check("GetVolumeInformationA names are case preserved", (fl & 0x2) != 0);

    WCHAR wvol[64], wfs[64];
    DWORD wserial = 0;
    ok = GetVolumeInformationW(L"Z:\\", wvol, 64, &wserial, NULL, NULL, wfs, 64);
    check("GetVolumeInformationW Z:\\ succeeds, same serial", ok && wserial == serial);
    char wfsa[64];
    for (int i = 0; i < 64; i++) /* the names are ASCII */
        wfsa[i] = (char)wfs[i];
    check("GetVolumeInformationW fs name matches the A form", strcmp(wfsa, fs) == 0);

    /* a too small file system name buffer */
    ok = GetVolumeInformationA("Z:\\", NULL, 0, NULL, NULL, NULL, fs, 1);
    check("GetVolumeInformationA short fs buffer: ERROR_INSUFFICIENT_BUFFER",
          !ok && GetLastError() == ERROR_INSUFFICIENT_BUFFER);

    /* a drive that does not exist */
    ok = GetVolumeInformationA("Q:\\", vol, sizeof vol, &serial, &maxc, &fl, fs, sizeof fs);
    check("GetVolumeInformationA missing drive: ERROR_PATH_NOT_FOUND",
          !ok && GetLastError() == ERROR_PATH_NOT_FOUND);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
