/* kernel32 overlapped named pipes: ConnectNamedPipe with an OVERLAPPED (pending, already connected),
 * CancelIoEx of a pending connect, DisconnectNamedPipe and a second connect, and the completion
 * of a pending connect through an I/O completion port. Built and run by tests/k32_pipe_overlapped.sh;
 * prints "done fails=N". */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define ERR_OPERATION_ABORTED 995
#define ERR_IO_PENDING 997
#define ERR_PIPE_CONNECTED 535
#define WAIT_MS 5000

static int fails;
static int seq;

static void check(int ok, const char *what)
{
    if (ok) {
        printf("ok %s\n", what);
    } else {
        printf("FAIL %s (error %lu)\n", what, (unsigned long)GetLastError());
        fails++;
    }
}

/* a pipe name no other test or earlier run uses */
static void pipe_name(char *buf, size_t cap)
{
    snprintf(buf, cap, "\\\\.\\pipe\\aw_ovtest_%lu_%d", (unsigned long)GetCurrentProcessId(), ++seq);
}

static HANDLE overlapped_server(const char *name)
{
    return CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT, 1,
                            4096, 4096, 0, NULL);
}

/* the client writes msg, the server reads it with an overlapped ReadFile on the connected instance */
static void exchange(const char *tag, HANDLE srv, HANDLE cli)
{
    static const char msg[] = "overlapped-connect";
    char buf[64];
    char what[128];
    DWORD wn = 0, got = 0;
    OVERLAPPED rov;
    memset(buf, 0, sizeof buf);
    memset(&rov, 0, sizeof rov);
    rov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    snprintf(what, sizeof what, "%s: client writes the message", tag);
    check(WriteFile(cli, msg, sizeof msg, &wn, NULL) && wn == sizeof msg, what);
    BOOL rr = ReadFile(srv, buf, sizeof buf, &got, &rov);
    if (!rr && GetLastError() == ERR_IO_PENDING)
        rr = GetOverlappedResult(srv, &rov, &got, TRUE);
    snprintf(what, sizeof what, "%s: server reads the client's bytes", tag);
    check(rr && got == sizeof msg && memcmp(buf, msg, sizeof msg) == 0, what);
    CloseHandle(rov.hEvent);
}

/* 1: pending ConnectNamedPipe, then the client connects: the event is signaled and the connect
 * completes with no error */
static void case_pending_then_client(void)
{
    char name[96];
    pipe_name(name, sizeof name);
    HANDLE srv = overlapped_server(name);
    check(srv != INVALID_HANDLE_VALUE, "1: CreateNamedPipeA(FILE_FLAG_OVERLAPPED)");
    if (srv == INVALID_HANDLE_VALUE)
        return;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetLastError(0);
    BOOL r = ConnectNamedPipe(srv, &ov);
    check(!r && GetLastError() == ERR_IO_PENDING, "1: ConnectNamedPipe with no client: FALSE, ERROR_IO_PENDING");
    HANDLE cli = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(cli != INVALID_HANDLE_VALUE, "1: client CreateFileA connects");
    check(WaitForSingleObject(ov.hEvent, WAIT_MS) == WAIT_OBJECT_0, "1: connect event signaled within 5 s");
    DWORD n = 99;
    check(GetOverlappedResult(srv, &ov, &n, FALSE) && n == 0, "1: GetOverlappedResult succeeds after the connect");
    if (cli != INVALID_HANDLE_VALUE)
        exchange("1", srv, cli);
    if (cli != INVALID_HANDLE_VALUE)
        CloseHandle(cli);
    DisconnectNamedPipe(srv);
    CloseHandle(ov.hEvent);
    CloseHandle(srv);
}

/* 2: the client is already connected when ConnectNamedPipe is called with an OVERLAPPED */
static void case_client_first(void)
{
    char name[96];
    pipe_name(name, sizeof name);
    HANDLE srv = overlapped_server(name);
    check(srv != INVALID_HANDLE_VALUE, "2: CreateNamedPipeA(FILE_FLAG_OVERLAPPED) for a client that connects first");
    if (srv == INVALID_HANDLE_VALUE)
        return;
    HANDLE cli = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(cli != INVALID_HANDLE_VALUE, "2: client CreateFileA connects first");
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetLastError(0);
    BOOL r = ConnectNamedPipe(srv, &ov);
    check(!r && GetLastError() == ERR_PIPE_CONNECTED, "2: ConnectNamedPipe, client waiting: ERROR_PIPE_CONNECTED (535)");
    if (cli != INVALID_HANDLE_VALUE)
        exchange("2", srv, cli);
    if (cli != INVALID_HANDLE_VALUE)
        CloseHandle(cli);
    DisconnectNamedPipe(srv);
    CloseHandle(ov.hEvent);
    CloseHandle(srv);
}

/* 3: a pending connect cancelled with CancelIoEx completes with ERROR_OPERATION_ABORTED */
static void case_cancel(void)
{
    char name[96];
    pipe_name(name, sizeof name);
    HANDLE srv = overlapped_server(name);
    check(srv != INVALID_HANDLE_VALUE, "3: CreateNamedPipeA(FILE_FLAG_OVERLAPPED) for a cancelled connect");
    if (srv == INVALID_HANDLE_VALUE)
        return;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetLastError(0);
    BOOL r = ConnectNamedPipe(srv, &ov);
    check(!r && GetLastError() == ERR_IO_PENDING, "3: ConnectNamedPipe pending before the cancel");
    check(CancelIoEx(srv, &ov), "3: CancelIoEx of the pending connect");
    DWORD n = 0;
    SetLastError(0);
    r = GetOverlappedResult(srv, &ov, &n, TRUE);
    check(!r && GetLastError() == ERROR_OPERATION_ABORTED, "3: GetOverlappedResult after cancel: ERROR_OPERATION_ABORTED (995)");
    CloseHandle(ov.hEvent);
    CloseHandle(srv);
}

/* 4: after a connection is disconnected, the instance accepts a new overlapped connect */
static void case_reconnect(void)
{
    char name[96];
    pipe_name(name, sizeof name);
    HANDLE srv = overlapped_server(name);
    check(srv != INVALID_HANDLE_VALUE, "4: CreateNamedPipeA(FILE_FLAG_OVERLAPPED) for reconnect");
    if (srv == INVALID_HANDLE_VALUE)
        return;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetLastError(0);
    BOOL r = ConnectNamedPipe(srv, &ov);
    check(!r && GetLastError() == ERR_IO_PENDING, "4: first ConnectNamedPipe pending");
    HANDLE cli = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(cli != INVALID_HANDLE_VALUE && WaitForSingleObject(ov.hEvent, WAIT_MS) == WAIT_OBJECT_0,
          "4: first client connects, connect completes");
    if (cli != INVALID_HANDLE_VALUE)
        exchange("4 first", srv, cli);
    if (cli != INVALID_HANDLE_VALUE)
        CloseHandle(cli);
    check(DisconnectNamedPipe(srv), "4: DisconnectNamedPipe after the first connection");

    OVERLAPPED ov2;
    memset(&ov2, 0, sizeof ov2);
    ov2.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    SetLastError(0);
    r = ConnectNamedPipe(srv, &ov2);
    check(!r && GetLastError() == ERR_IO_PENDING, "4: second ConnectNamedPipe pending after disconnect");
    HANDLE cli2 = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(cli2 != INVALID_HANDLE_VALUE && WaitForSingleObject(ov2.hEvent, WAIT_MS) == WAIT_OBJECT_0,
          "4: second client connects, connect completes");
    DWORD n = 99;
    check(GetOverlappedResult(srv, &ov2, &n, FALSE), "4: GetOverlappedResult after the second connect");
    if (cli2 != INVALID_HANDLE_VALUE)
        exchange("4 second", srv, cli2);
    if (cli2 != INVALID_HANDLE_VALUE)
        CloseHandle(cli2);
    DisconnectNamedPipe(srv);
    CloseHandle(ov.hEvent);
    CloseHandle(ov2.hEvent);
    CloseHandle(srv);
}

/* 5: a pending connect on a handle associated with a completion port is completed as a packet
 * carrying the OVERLAPPED */
static void case_iocp(void)
{
    static const ULONG_PTR key = 0x5151;
    char name[96];
    pipe_name(name, sizeof name);
    HANDLE srv = overlapped_server(name);
    check(srv != INVALID_HANDLE_VALUE, "5: CreateNamedPipeA(FILE_FLAG_OVERLAPPED) for the completion port");
    if (srv == INVALID_HANDLE_VALUE)
        return;
    HANDLE port = CreateIoCompletionPort(srv, NULL, key, 0);
    check(port != NULL, "5: CreateIoCompletionPort associates the pipe");
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    SetLastError(0);
    BOOL r = ConnectNamedPipe(srv, &ov);
    check(!r && GetLastError() == ERR_IO_PENDING, "5: ConnectNamedPipe pending on the port");
    HANDLE cli = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    check(cli != INVALID_HANDLE_VALUE, "5: client CreateFileA connects");
    DWORD bytes = 99;
    ULONG_PTR got_key = 0;
    OVERLAPPED *got_ov = NULL;
    BOOL g = port ? GetQueuedCompletionStatus(port, &bytes, &got_key, &got_ov, WAIT_MS) : FALSE;
    check(g && got_ov == &ov, "5: GetQueuedCompletionStatus returns the connect's OVERLAPPED within 5 s");
    check(g && got_key == key, "5: the packet carries the completion key");
    check(GetOverlappedResult(srv, &ov, &bytes, FALSE) && bytes == 0, "5: GetOverlappedResult succeeds after the packet");
    if (cli != INVALID_HANDLE_VALUE)
        CloseHandle(cli);
    DisconnectNamedPipe(srv);
    if (port)
        CloseHandle(port);
    CloseHandle(srv);
}

int main(void)
{
    case_pending_then_client();
    case_client_first();
    case_cancel();
    case_reconnect();
    case_iocp();
    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
