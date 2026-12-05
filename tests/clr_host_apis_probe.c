/* APIs a managed runtime host calls at startup: the WER runtime exception module registration
 * (kernel32), ETW provider registration and activity ids (advapi32), and the locale-name NLS
 * queries that build a culture (kernel32). Built for x86-64 and x86 by tests/clr_host_apis.sh.
 * Each check prints "ok <what>" or "FAIL <what>"; the last line is "done fails=N". */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <evntprov.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

HRESULT WINAPI WerRegisterRuntimeExceptionModule(PCWSTR dll, PVOID context);
HRESULT WINAPI WerUnregisterRuntimeExceptionModule(PCWSTR dll, PVOID context);

#define E_INVALIDARG_HR ((HRESULT)0x80070057L)
#define LCTYPE_LOCALE_SNAME 0x0000005C
#define LCTYPE_LOCALE_SPARENT 0x0000006D
#define LCTYPE_IMEASURE 0x0000000D
#define LCTYPE_SLONGDATE 0x00000020
#define LCTYPE_SDAYNAME1 0x0000002A
#define LCTYPE_RETURN_NUMBER 0x20000000
#define LCTYPE_INVALID 0x0000ABCD

static int fails;

static void check(int ok, const char *what)
{
    if (ok) {
        printf("ok %s\n", what);
    } else {
        printf("FAIL %s (error %lu)\n", what, (unsigned long)GetLastError());
        fails++;
    }
}

static int is_zero_guid(const GUID *g)
{
    const unsigned char *b = (const unsigned char *)g;
    for (int i = 0; i < (int)sizeof(GUID); i++)
        if (b[i])
            return 0;
    return 1;
}

static int same_guid(const GUID *a, const GUID *b)
{
    return memcmp(a, b, sizeof(GUID)) == 0;
}

static GUID make_guid(unsigned char seed)
{
    GUID g;
    unsigned char *b = (unsigned char *)&g;
    for (int i = 0; i < (int)sizeof g; i++)
        b[i] = (unsigned char)(seed + i * 3);
    return g;
}

/* a version-4 GUID in memory: byte 7 (Data3 high byte) has the version in its high nibble,
 * byte 8 has the variant in its high two bits */
static int is_v4_guid(const GUID *g)
{
    const unsigned char *b = (const unsigned char *)g;
    return (b[7] & 0xF0) == 0x40 && (b[8] & 0xC0) == 0x80;
}

static GUID thread_seen;

static DWORD WINAPI read_activity_thread(LPVOID arg)
{
    (void)arg;
    GUID g;
    memset(&g, 0xab, sizeof g);
    EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_ID, &g);
    thread_seen = g;
    return 0;
}

static void wer_checks(void)
{
    check(WerRegisterRuntimeExceptionModule(L"x.dll", NULL) == S_OK,
          "WerRegisterRuntimeExceptionModule(\"x.dll\") == S_OK");
    check(WerRegisterRuntimeExceptionModule(L"", NULL) == E_INVALIDARG_HR,
          "WerRegisterRuntimeExceptionModule(\"\") == E_INVALIDARG");
    check(WerUnregisterRuntimeExceptionModule(L"x.dll", NULL) == S_OK,
          "WerUnregisterRuntimeExceptionModule(\"x.dll\") == S_OK");
    check(WerUnregisterRuntimeExceptionModule(L"", NULL) == E_INVALIDARG_HR,
          "WerUnregisterRuntimeExceptionModule(\"\") == E_INVALIDARG");
}

static void etw_checks(void)
{
    GUID prov = make_guid(0x11);
    GUID prov2 = make_guid(0x22);
    REGHANDLE h1 = 0, h2 = 0;
    ULONG r = EventRegister(&prov, NULL, NULL, &h1);
    check(r == 0 && h1 != 0, "EventRegister: status 0 and a nonzero handle");
    r = EventRegister(&prov2, NULL, NULL, &h2);
    check(r == 0 && h2 != 0 && h2 != h1, "EventRegister: a second provider gets another handle");

    EVENT_DESCRIPTOR ed;
    memset(&ed, 0, sizeof ed);
    ed.Level = 4;
    check(EventEnabled(h1, &ed) == FALSE, "EventEnabled: FALSE (no session listens)");
    check(EventProviderEnabled(h1, 5, 0xFFFF) == FALSE, "EventProviderEnabled: FALSE");
    check(EventWrite(h1, &ed, 0, NULL) == 0, "EventWrite: status 0");
    check(EventWriteTransfer(h1, &ed, NULL, NULL, 0, NULL) == 0, "EventWriteTransfer: status 0");
    check(EventWriteString(h1, 4, 0, L"clr host event") == 0, "EventWriteString: status 0");
    check(EventUnregister(h1) == 0, "EventUnregister: status 0");
    check(EventUnregister(h2) == 0, "EventUnregister: second provider status 0");
    r = EventRegister(&prov, NULL, NULL, NULL);
    check(r == ERROR_INVALID_PARAMETER, "EventRegister with a NULL handle pointer: 87");

    /* activity ids, per thread */
    GUID id, created, set = make_guid(0x40), old;
    memset(&id, 0, sizeof id);
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_CREATE_ID, &id);
    check(r == 0 && !is_zero_guid(&id) && is_v4_guid(&id), "EventActivityIdControl CREATE_ID: version-4 GUID");
    created = id;
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_CREATE_ID, &id);
    check(r == 0 && !same_guid(&id, &created), "EventActivityIdControl CREATE_ID: a new GUID each call");

    id = set;
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_SET_ID, &id);
    check(r == 0, "EventActivityIdControl SET_ID: status 0");
    memset(&id, 0, sizeof id);
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_ID, &id);
    check(r == 0 && same_guid(&id, &set), "EventActivityIdControl SET_ID then GET_ID round-trips");

    GUID other = make_guid(0x70);
    old = id;
    id = other;
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_SET_ID, &id);
    check(r == 0 && same_guid(&id, &set), "EventActivityIdControl GET_SET_ID returns the old id");
    memset(&id, 0, sizeof id);
    EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_ID, &id);
    check(same_guid(&id, &other), "EventActivityIdControl GET_SET_ID sets the new id");

    id = make_guid(0x90);
    EventActivityIdControl(EVENT_ACTIVITY_CTRL_SET_ID, &id);
    old = id;
    GUID fresh;
    memset(&fresh, 0, sizeof fresh);
    r = EventActivityIdControl(EVENT_ACTIVITY_CTRL_CREATE_SET_ID, &fresh);
    check(r == 0 && same_guid(&fresh, &old), "EventActivityIdControl CREATE_SET_ID returns the old id");
    memset(&id, 0, sizeof id);
    EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_ID, &id);
    check(!same_guid(&id, &old) && is_v4_guid(&id), "EventActivityIdControl CREATE_SET_ID sets a version-4 id");

    /* a new thread has its own id: zero, not the id this thread set */
    HANDLE t = CreateThread(NULL, 0, read_activity_thread, NULL, 0, NULL);
    if (t) {
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    check(t != NULL && is_zero_guid(&thread_seen), "activity id is per thread: a new thread sees a zero GUID");
}

static void locale_checks(void)
{
    WCHAR buf[85];
    int n;

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_LOCALE_SNAME, buf, 85);
    check(n == 6 && wcscmp(buf, L"en-US") == 0, "GetLocaleInfoEx(en-US, LOCALE_SNAME) == \"en-US\"");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_LOCALE_SPARENT, buf, 85);
    check(n == 3 && wcscmp(buf, L"en") == 0, "GetLocaleInfoEx(en-US, LOCALE_SPARENT) == \"en\"");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"en", LCTYPE_LOCALE_SNAME, buf, 85);
    check(n == 3 && wcscmp(buf, L"en") == 0, "GetLocaleInfoEx(en, LOCALE_SNAME) == \"en\"");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"", LCTYPE_LOCALE_SNAME, buf, 85);
    check(n >= 1, "GetLocaleInfoEx(\"\" invariant, LOCALE_SNAME) succeeds");

    DWORD measure = 0xffffffff;
    SetLastError(0);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_IMEASURE | LCTYPE_RETURN_NUMBER, (LPWSTR)&measure, 2);
    check(n == 2 && measure == 1, "GetLocaleInfoEx(en-US, LOCALE_IMEASURE|RETURN_NUMBER) == 1 in a DWORD");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_SLONGDATE, buf, 85);
    check(wcscmp(buf, L"dddd, MMMM d, yyyy") == 0, "GetLocaleInfoEx(en-US, LOCALE_SLONGDATE)");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_SDAYNAME1, buf, 85);
    check(wcscmp(buf, L"Monday") == 0, "GetLocaleInfoEx(en-US, LOCALE_SDAYNAME1) == \"Monday\"");

    SetLastError(0);
    n = GetLocaleInfoEx(L"xx-YY", LCTYPE_LOCALE_SNAME, buf, 85);
    check(n == 0 && GetLastError() == ERROR_INVALID_PARAMETER, "GetLocaleInfoEx(xx-YY) fails with 87");

    SetLastError(0);
    check(LocaleNameToLCID(L"en-US", 0) == 0x0409, "LocaleNameToLCID(en-US) == 0x409");

    memset(buf, 0, sizeof buf);
    n = LCIDToLocaleName(0x0409, buf, 85, 0);
    check(n == 6 && wcscmp(buf, L"en-US") == 0, "LCIDToLocaleName(0x409) == \"en-US\"");

    check(IsValidLocaleName(L"en-US") == TRUE, "IsValidLocaleName(en-US) TRUE");
    check(IsValidLocaleName(L"zz-ZZ") == FALSE, "IsValidLocaleName(zz-ZZ) FALSE");

    memset(buf, 0, sizeof buf);
    n = GetLocaleInfoW(LOCALE_USER_DEFAULT, LCTYPE_LOCALE_SNAME, buf, 85);
    check(n == 6 && wcscmp(buf, L"en-US") == 0, "GetLocaleInfoW(LOCALE_USER_DEFAULT, LOCALE_SNAME) == \"en-US\"");

    SetLastError(0);
    n = GetLocaleInfoEx(L"en-US", LCTYPE_INVALID, buf, 85);
    check(n == 0 && GetLastError() == ERROR_INVALID_FLAGS, "GetLocaleInfoEx with an invalid LCTYPE: ERROR_INVALID_FLAGS (1004)");
}

int main(void)
{
    wer_checks();
    etw_checks();
    locale_checks();
    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
