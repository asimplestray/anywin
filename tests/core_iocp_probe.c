/* Probe for the completion-port / thread-pool / process-statistics APIs added with the Win32 DLL
 * gap closing: CreateIoCompletionPort, PostQueuedCompletionStatus, GetQueuedCompletionStatus (with
 * packet and timeout), GetQueuedCompletionStatusEx (batch, timeout and rejected arguments),
 * QueueUserWorkItem, CreateWaitableTimerA, CancelSynchronousIo,
 * SetFileCompletionNotificationModes, CreateFile2/ReOpenFile, GetProcessId, GetProcessIoCounters,
 * K32GetProcessMemoryInfo, K32GetModuleBaseNameW, SetPriorityClass, job objects, Toolhelp process
 * snapshots and the named-pipe state/endpoint calls. Work dir: argv[1] as a Windows path. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>

static int fails;
#define CHECK(c, msg)                                                                                      \
    do {                                                                                                   \
        if (c)                                                                                             \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (err %lu)\n", msg, (unsigned long)GetLastError());                             \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

typedef HANDLE(WINAPI *CREATE_FILE2_FN)(LPCWSTR, DWORD, DWORD, DWORD, const void *);
typedef HANDLE(WINAPI *REOPEN_FN)(HANDLE, DWORD, DWORD, DWORD);
typedef DWORD(WINAPI *GETPROCBASENAME_FN)(HANDLE, HMODULE, LPWSTR, DWORD);
typedef BOOL(WINAPI *GETPROCMEM_FN)(HANDLE, void *, DWORD);
typedef BOOL(WINAPI *PROC32F_FN)(HANDLE, PROCESSENTRY32 *);
typedef BOOL(WINAPI *PROC32N_FN)(HANDLE, PROCESSENTRY32 *);

static volatile LONG worker_ran;
static DWORD WINAPI worker(void *arg)
{
    __atomic_store_n((LONG *)arg, 1, __ATOMIC_SEQ_CST);
    return 0;
}

int main(int argc, char **argv)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    (void)out;
    if (argc < 2) {
        printf("usage: probe WORKDIR\n");
        return 2;
    }
    char winwork[1024];
    snprintf(winwork, sizeof winwork, "%s", argv[1]);

    /* completion port: packet, blocking receive, timeout */
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    CHECK(port != NULL, "CreateIoCompletionPort");
    CHECK(PostQueuedCompletionStatus(port, 123, 0xABCD, (void *)(uintptr_t)0x1234), "PostQueuedCompletionStatus");
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED *ov = NULL;
    CHECK(GetQueuedCompletionStatus(port, &bytes, &key, &ov, 0) && bytes == 123 && key == 0xABCD &&
              ov == (void *)(uintptr_t)0x1234,
          "GetQueuedCompletionStatus packet");
    SetLastError(0);
    CHECK(!GetQueuedCompletionStatus(port, &bytes, &key, &ov, 50) && ov == NULL && GetLastError() == WAIT_TIMEOUT,
          "GetQueuedCompletionStatus timeout");

    /* the batch form: drains several packets at once, in order, and reports how many */
    CHECK(PostQueuedCompletionStatus(port, 1, 0x11, NULL) && PostQueuedCompletionStatus(port, 2, 0x22, NULL) &&
              PostQueuedCompletionStatus(port, 3, 0x33, NULL),
          "PostQueuedCompletionStatus x3");
    OVERLAPPED_ENTRY entries[2];
    ULONG removed = 0;
    CHECK(GetQueuedCompletionStatusEx(port, entries, 2, &removed, 0, FALSE) && removed == 2 &&
              entries[0].lpCompletionKey == 0x11 && entries[0].dwNumberOfBytesTransferred == 1 &&
              entries[1].lpCompletionKey == 0x22 && entries[1].dwNumberOfBytesTransferred == 2 &&
              entries[0].lpOverlapped == NULL,
          "GetQueuedCompletionStatusEx batch");
    CHECK(GetQueuedCompletionStatus(port, &bytes, &key, &ov, 0) && bytes == 3 && key == 0x33,
          "third packet left for the single form");
    SetLastError(0);
    CHECK(!GetQueuedCompletionStatusEx(port, entries, 2, &removed, 50, FALSE) && removed == 0 &&
              GetLastError() == WAIT_TIMEOUT,
          "GetQueuedCompletionStatusEx timeout");
    SetLastError(0);
    CHECK(!GetQueuedCompletionStatusEx(port, NULL, 2, &removed, 0, FALSE) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "GetQueuedCompletionStatusEx rejects no entries");

    /* thread-pool work item runs on its own thread */
    worker_ran = 0;
    CHECK(QueueUserWorkItem(worker, (void *)&worker_ran, 0), "QueueUserWorkItem");
    int ran = 0;
    for (int i = 0; i < 500 && !(ran = __atomic_load_n(&worker_ran, __ATOMIC_SEQ_CST)); i++)
        Sleep(10);
    CHECK(ran != 0, "work item ran");

    /* waitable timer, A form */
    HANDLE timer = CreateWaitableTimerA(NULL, FALSE, "anywin-iocp-test");
    CHECK(timer != NULL, "CreateWaitableTimerA");
    LARGE_INTEGER due;
    due.QuadPart = -1000000; /* 100 ms relative */
    CHECK(SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE), "SetWaitableTimer");
    CHECK(WaitForSingleObject(timer, 5000) == WAIT_OBJECT_0, "waitable timer fired");
    CloseHandle(timer);

    CHECK(!CancelSynchronousIo(GetCurrentThread()) && GetLastError() == ERROR_NOT_FOUND, "CancelSynchronousIo");

    /* CreateFile2 / ReOpenFile through their exports */
    CREATE_FILE2_FN create_file2 =
        (CREATE_FILE2_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "CreateFile2");
    REOPEN_FN reopen = (REOPEN_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "ReOpenFile");
    CHECK(create_file2 && reopen, "CreateFile2/ReOpenFile exported");
    if (create_file2 && reopen) {
        WCHAR path[1200];
        swprintf(path, 1200, L"%hs\\iocp-file.txt", winwork);
        struct {
            DWORD cbSize, attrs, flags, qos;
            void *sa;
            HANDLE tmpl;
        } params = {sizeof params, 0, 0, 0, NULL, NULL};
        HANDLE f = create_file2(path, GENERIC_WRITE, 0, CREATE_ALWAYS, &params);
        CHECK(f != INVALID_HANDLE_VALUE, "CreateFile2 create");
        DWORD wrote = 0;
        CHECK(WriteFile(f, "abc", 3, &wrote, NULL) && wrote == 3, "CreateFile2 write");
        CHECK(SetFileCompletionNotificationModes(f, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS), "SetFileCompletionNotificationModes");
        CloseHandle(f);
        HANDLE r = reopen(INVALID_HANDLE_VALUE, GENERIC_READ, 0, 0); /* invalid handle must fail */
        CHECK(r == INVALID_HANDLE_VALUE, "ReOpenFile rejects a non-file");
        f = create_file2(path, GENERIC_READ, 0, OPEN_EXISTING, &params);
        CHECK(f != INVALID_HANDLE_VALUE, "CreateFile2 reopen");
        if (f != INVALID_HANDLE_VALUE) {
            char buf[8] = {0};
            DWORD got = 0;
            CHECK(ReadFile(f, buf, 3, &got, NULL) && got == 3 && !memcmp(buf, "abc", 3), "ReOpenFile file content");
            HANDLE r2 = reopen(f, GENERIC_READ, 0, 0);
            CHECK(r2 != INVALID_HANDLE_VALUE, "ReOpenFile");
            CloseHandle(r2);
            CloseHandle(f);
        }
        DeleteFileW(path);
    }

    /* process statistics */
    CHECK(GetProcessId(GetCurrentProcess()) == GetCurrentProcessId(), "GetProcessId");
    IO_COUNTERS io;
    CHECK(GetProcessIoCounters(GetCurrentProcess(), &io), "GetProcessIoCounters");
    GETPROCMEM_FN pmem = (GETPROCMEM_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                               "K32GetProcessMemoryInfo");
    CHECK(pmem != NULL, "K32GetProcessMemoryInfo exported");
    if (pmem) {
        char buf[128];
        memset(buf, 0, sizeof buf);
        CHECK(pmem(GetCurrentProcess(), buf, sizeof(PROCESS_MEMORY_COUNTERS_EX)), "K32GetProcessMemoryInfo");
        PROCESS_MEMORY_COUNTERS_EX *p = (PROCESS_MEMORY_COUNTERS_EX *)buf;
        CHECK(p->WorkingSetSize > 0, "process working set nonzero");
    }
    GETPROCBASENAME_FN base = (GETPROCBASENAME_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                                         "K32GetModuleBaseNameW");
    CHECK(base != NULL, "K32GetModuleBaseNameW exported");
    if (base) {
        WCHAR name[300];
        DWORD n = base(GetCurrentProcess(), GetModuleHandleW(NULL), name, 300);
        CHECK(n > 0 && name[0], "K32GetModuleBaseNameW");
    }
    CHECK(SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS), "SetPriorityClass");
    CHECK(GetPriorityClass(GetCurrentProcess()) == NORMAL_PRIORITY_CLASS, "GetPriorityClass reads it back");

    /* job objects */
    HANDLE job = CreateJobObjectW(NULL, NULL);
    CHECK(job != NULL, "CreateJobObjectW");
    CHECK(AssignProcessToJobObject(job, GetCurrentProcess()), "AssignProcessToJobObject");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;
    memset(&jl, 0, sizeof jl);
    CHECK(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof jl), "SetInformationJobObject");
    CloseHandle(job);

    /* Toolhelp process snapshot: the bare (ANSI) entry points and the W pair */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    CHECK(snap != INVALID_HANDLE_VALUE, "CreateToolhelp32Snapshot process");
    PROC32F_FN pf = (PROC32F_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "Process32First");
    PROC32N_FN pn = (PROC32N_FN)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "Process32Next");
    CHECK(pf && pn, "Process32First/Next exported");
    if (pf && pn && snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe;
        memset(&pe, 0, sizeof pe);
        pe.dwSize = sizeof pe;
        int found = 0, count = 0;
        if (pf(snap, &pe))
            do {
                count++;
                if (pe.th32ProcessID == GetCurrentProcessId())
                    found = 1;
            } while (pn(snap, &pe));
        CHECK(count > 0 && found, "Process32First/Next lists this process");
        CHECK(GetLastError() == ERROR_NO_MORE_FILES, "Process32Next ends with ERROR_NO_MORE_FILES");
        PROCESSENTRY32W pw;
        memset(&pw, 0, sizeof pw);
        pw.dwSize = sizeof pw;
        int wfound = 0;
        if (Process32FirstW(snap, &pw))
            do {
                if (pw.th32ProcessID == GetCurrentProcessId())
                    wfound = 1;
            } while (Process32NextW(snap, &pw));
        CHECK(wfound, "Process32FirstW/NextW lists this process");
        CloseHandle(snap);
    }

    /* named pipe state and endpoint queries (anonymous pipe: no peer in this process) */
    HANDLE rd, wr;
    CHECK(CreatePipe(&rd, &wr, NULL, 0), "CreatePipe");
    DWORD state = 0, cur = 0, coll = 0, to = 0;
    CHECK(GetNamedPipeHandleStateA(wr, &state, &cur, &coll, &to, NULL, 0), "GetNamedPipeHandleStateA");
    DWORD peer = 0;
    SetLastError(0);
    BOOL peer_ok = GetNamedPipeClientProcessId(wr, &peer);
    CHECK(!peer_ok || peer == GetCurrentProcessId(), "GetNamedPipeClientProcessId");
    SetLastError(0);
    peer_ok = GetNamedPipeServerProcessId(wr, &peer);
    CHECK(!peer_ok || peer == GetCurrentProcessId(), "GetNamedPipeServerProcessId");
    CloseHandle(rd);
    CloseHandle(wr);

    /* console calls on a redirected standard handle fail cleanly */
    WCHAR title[64];
    DWORD t = GetConsoleTitleW(title, 64);
    CHECK(t == 0, "GetConsoleTitleW without a console");
    SetLastError(0);
    CHECK(!WriteConsoleInputW(GetStdHandle(STD_INPUT_HANDLE), NULL, 0, &t), "WriteConsoleInputW without a console");
    CHECK(GetLastError() == ERROR_INVALID_HANDLE, "WriteConsoleInputW error");

    printf("iocp_probe: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
}
