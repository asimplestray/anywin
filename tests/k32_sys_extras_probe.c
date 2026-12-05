/* kernel32 functions a .NET runtime and its class library call (runtime/sync.c, runtime/kernel32.c,
 * runtime/kernel32_ext.c, runtime/k32_locale.c, runtime/k32_misc.c, runtime/seh.c):
 *  - GetThreadIOPendingFlag: FALSE for a thread, ERROR_INVALID_HANDLE for a non-thread handle;
 *  - QueryUnbiasedInterruptTime / QueryInterruptTime: 100-ns units, advancing with Sleep;
 *  - OpenSemaphoreW/A find a named semaphore (and share its count), ERROR_FILE_NOT_FOUND otherwise;
 *  - GetCPInfoExW: the code page, its name, CP_ACP resolved; an unknown page fails;
 *  - SetConsoleCP / SetConsoleOutputCP change what GetConsoleCP / GetConsoleOutputCP report;
 *  - TzSpecificLocalTimeToSystemTime is the inverse of SystemTimeToTzSpecificLocalTime;
 *  - RaiseException hands its handlers a context whose EFlags (and on x64 MxCsr) are the caller's
 *    real ones, not what the stack held: a handler that resumes the context loads them;
 *  - TerminateProcess on a handle OpenProcess gave for the own pid ends the process with its code
 *    (the last check: "done" is printed first, and the exit code carries the failures).
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN64
#include <xmmintrin.h>
#endif

typedef VOID(WINAPI *QIT)(PULONGLONG); /* QueryInterruptTime: api-ms-win-core-realtime-l1-1-1 */

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static DWORD seen_flags;
static DWORD seen_mxcsr;
static LONG WINAPI vectored(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != 0xE0001234)
        return EXCEPTION_CONTINUE_SEARCH;
    seen_flags = ep->ContextRecord->EFlags;
#ifdef _WIN64
    seen_mxcsr = ep->ContextRecord->MxCsr;
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* leaves all-ones on the stack below the caller, where RaiseException builds its context */
static __attribute__((noinline)) void dirty_stack(void)
{
    volatile unsigned char junk[16384];
    memset((void *)junk, 0xff, sizeof junk);
}

int main(void)
{
    /* ---- GetThreadIOPendingFlag ---- */
    BOOL pending = 7;
    check(GetThreadIOPendingFlag(GetCurrentThread(), &pending) && pending == FALSE, "GetThreadIOPendingFlag");
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    SetLastError(0);
    check(!GetThreadIOPendingFlag(ev, &pending) && GetLastError() == ERROR_INVALID_HANDLE,
          "GetThreadIOPendingFlag of an event");
    CloseHandle(ev);

    /* ---- interrupt time ---- */
    ULONGLONG a = 0, b = 0, c = 0;
    check(QueryUnbiasedInterruptTime(&a) && a > 0, "QueryUnbiasedInterruptTime");
    Sleep(30);
    QueryUnbiasedInterruptTime(&b);
    check(b - a >= 250000 && b - a < 50000000, "unbiased time advances in 100-ns units");
    HMODULE rt = LoadLibraryA("api-ms-win-core-realtime-l1-1-1.dll");
    QIT qit = rt ? (QIT)(void *)GetProcAddress(rt, "QueryInterruptTime") : NULL;
    if (qit)
        qit(&c);
    check(qit && c + 10000000 >= b, "QueryInterruptTime is not behind the unbiased time");

    /* ---- OpenSemaphore ---- */
    HANDLE s = CreateSemaphoreW(NULL, 0, 4, L"aw_probe_sem");
    HANDLE o = OpenSemaphoreW(SEMAPHORE_ALL_ACCESS, FALSE, L"aw_probe_sem");
    check(s && o, "OpenSemaphoreW finds a named semaphore");
    if (o) {
        ReleaseSemaphore(o, 1, NULL);
        check(WaitForSingleObject(s, 0) == WAIT_OBJECT_0, "the opened handle shares the count");
        CloseHandle(o);
    }
    HANDLE oa = OpenSemaphoreA(SYNCHRONIZE, FALSE, "aw_probe_sem");
    check(oa != NULL, "OpenSemaphoreA");
    if (oa)
        CloseHandle(oa);
    CloseHandle(s);
    SetLastError(0);
    check(!OpenSemaphoreW(SYNCHRONIZE, FALSE, L"aw_probe_none") && GetLastError() == ERROR_FILE_NOT_FOUND,
          "OpenSemaphoreW of a missing name");

    /* ---- code pages ---- */
    CPINFOEXW cpi;
    memset(&cpi, 0, sizeof cpi);
    check(GetCPInfoExW(65001, 0, &cpi) && cpi.CodePage == 65001 && cpi.MaxCharSize == 4 && wcsstr(cpi.CodePageName, L"65001") &&
              wcsstr(cpi.CodePageName, L"UTF-8"),
          "GetCPInfoExW(65001)");
    check(GetCPInfoExW(CP_ACP, 0, &cpi) && cpi.CodePage == GetACP(), "GetCPInfoExW(CP_ACP)");
    check(!GetCPInfoExW(12345, 0, &cpi), "GetCPInfoExW of an unknown page");
    check(SetConsoleOutputCP(65001) && GetConsoleOutputCP() == 65001, "SetConsoleOutputCP");
    check(SetConsoleCP(1252) && GetConsoleCP() == 1252, "SetConsoleCP");
    check(!SetConsoleOutputCP(12345) && GetConsoleOutputCP() == 65001, "SetConsoleOutputCP of an unknown page");

    /* ---- time zones ---- */
    SYSTEMTIME utc = {2024, 7, 0, 15, 12, 34, 56, 789}, local, back;
    check(SystemTimeToTzSpecificLocalTime(NULL, &utc, &local) && TzSpecificLocalTimeToSystemTime(NULL, &local, &back) &&
              back.wYear == 2024 && back.wMonth == 7 && back.wDay == 15 && back.wHour == 12 && back.wMinute == 34 &&
              back.wSecond == 56 && back.wMilliseconds == 789,
          "TzSpecificLocalTimeToSystemTime inverts the process zone");
    TIME_ZONE_INFORMATION tz;
    memset(&tz, 0, sizeof tz);
    tz.Bias = -120; /* UTC+2 */
    SYSTEMTIME l2 = {2024, 1, 0, 1, 1, 0, 0, 0};
    check(TzSpecificLocalTimeToSystemTime(&tz, &l2, &back) && back.wYear == 2023 && back.wMonth == 12 &&
              back.wDay == 31 && back.wHour == 23,
          "TzSpecificLocalTimeToSystemTime with a given bias");

    /* ---- the context RaiseException dispatches ---- */
    PVOID vh = AddVectoredExceptionHandler(1, vectored);
    dirty_stack();
    RaiseException(0xE0001234, 0, 0, NULL);
    printf("  EFlags %#lx MxCsr %#lx\n", (unsigned long)seen_flags, (unsigned long)seen_mxcsr);
    check((seen_flags & 0x2) && !(seen_flags & 0x100) && !(seen_flags & 0x400) && !(seen_flags & 0x40000),
          "RaiseException context: EFlags are the caller's (no TF, DF, AC)");
#ifdef _WIN64
    check(seen_mxcsr == _mm_getcsr(), "RaiseException context: MxCsr");
#endif
    RemoveVectoredExceptionHandler(vh);

    /* ---- TerminateProcess through a handle to the own pid ---- */
    HANDLE self = OpenProcess(PROCESS_TERMINATE, FALSE, GetCurrentProcessId());
    check(self != NULL, "OpenProcess of the own pid");
    printf("done fails=%d\n", fails);
    fflush(stdout);
    TerminateProcess(self, (UINT)fails);
    printf("FAIL TerminateProcess returned (error %lu)\n", GetLastError());
    return 1;
}
