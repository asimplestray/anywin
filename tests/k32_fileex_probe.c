/* ReadFileEx / WriteFileEx: completion routines run as user APCs only in an alertable wait. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (c) printf("ok %s\n", #c); else { printf("FAIL %s (line %d, err %lu)\n", #c, __LINE__, GetLastError()); fails++; } } while (0)

static int calls;
static DWORD last_err, last_bytes;
static OVERLAPPED *last_ov;
static void CALLBACK done(DWORD err, DWORD bytes, LPOVERLAPPED ov)
{
    calls++;
    last_err = err;
    last_bytes = bytes;
    last_ov = ov;
}

int main(int argc, char **argv)
{
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\fileex.tmp", argc > 1 ? argv[1] : ".");
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED, NULL);
    CHECK(h != INVALID_HANDLE_VALUE);

    /* write at offset 0 and at offset 10 */
    OVERLAPPED w1 = {0}, w2 = {0};
    char a[] = "0123456789", b[] = "ABCDE";
    w2.Offset = 10;
    CHECK(WriteFileEx(h, a, 10, &w1, done));
    CHECK(WriteFileEx(h, b, 5, &w2, done));
    CHECK(calls == 0);                 /* not before an alertable wait */
    CHECK(GetFileSize(h, NULL) == 15); /* the data is in the file, though */
    DWORD r = SleepEx(0, FALSE);       /* non-alertable: nothing runs */
    CHECK(r == 0 && calls == 0);
    r = SleepEx(0, TRUE);
    CHECK(r == WAIT_IO_COMPLETION);
    CHECK(calls == 2);
    CHECK(last_ov == &w2 && last_err == 0 && last_bytes == 5);
    CHECK(w1.InternalHigh == 10 && w1.Internal == 0 && w2.InternalHigh == 5);

    /* read back from an offset */
    char buf[32] = {0};
    OVERLAPPED r1 = {0};
    r1.Offset = 8;
    calls = 0;
    CHECK(ReadFileEx(h, buf, 7, &r1, done));
    CHECK(calls == 0);
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    r = WaitForSingleObjectEx(ev, 1000, TRUE);
    CHECK(r == WAIT_IO_COMPLETION);
    CHECK(calls == 1 && last_err == 0 && last_bytes == 7 && last_ov == &r1);
    CHECK(memcmp(buf, "89ABCDE", 7) == 0);
    CHECK(r1.InternalHigh == 7);

    /* WaitForMultipleObjectsEx and MsgWaitForMultipleObjectsEx alertable */
    calls = 0;
    memset(buf, 0, sizeof buf);
    OVERLAPPED r2 = {0};
    CHECK(ReadFileEx(h, buf, 3, &r2, done));
    r = WaitForMultipleObjectsEx(1, &ev, FALSE, 1000, TRUE);
    CHECK(r == WAIT_IO_COMPLETION && calls == 1 && memcmp(buf, "012", 3) == 0);
    calls = 0;
    CHECK(ReadFileEx(h, buf, 3, &r2, done));
    r = MsgWaitForMultipleObjectsEx(1, &ev, 1000, QS_ALLINPUT, MWMO_ALERTABLE);
    CHECK(r == WAIT_IO_COMPLETION && calls == 1);
    calls = 0;
    CHECK(ReadFileEx(h, buf, 3, &r2, done));
    r = MsgWaitForMultipleObjectsEx(1, &ev, 50, QS_ALLINPUT, 0); /* not alertable: times out, no routine */
    CHECK(r == WAIT_TIMEOUT && calls == 0);
    r = SleepEx(0, TRUE);
    CHECK(r == WAIT_IO_COMPLETION && calls == 1);

    /* a read that starts at the end of the file fails at once */
    OVERLAPPED r3 = {0};
    r3.Offset = 15;
    calls = 0;
    SetLastError(0);
    CHECK(!ReadFileEx(h, buf, 4, &r3, done));
    CHECK(GetLastError() == ERROR_HANDLE_EOF);
    CHECK(SleepEx(0, TRUE) == 0 && calls == 0);
    /* a read across the end returns the bytes that are there */
    OVERLAPPED r4 = {0};
    r4.Offset = 12;
    CHECK(ReadFileEx(h, buf, 10, &r4, done));
    CHECK(SleepEx(0, TRUE) == WAIT_IO_COMPLETION && calls == 1 && last_bytes == 3 && last_err == 0);

    /* bad arguments */
    SetLastError(0);
    CHECK(!ReadFileEx(h, buf, 1, NULL, done) && GetLastError() == ERROR_INVALID_PARAMETER);
    CHECK(!WriteFileEx(h, buf, 1, &r4, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
    CHECK(!ReadFileEx((HANDLE)0x1234, buf, 1, &r4, done) && GetLastError() == ERROR_INVALID_HANDLE);

    CloseHandle(ev);
    CloseHandle(h);
    DeleteFileA(path);

    /* a pipe: the read stays pending until data arrives, the call does not block */
    HANDLE rd, wr;
    CHECK(CreatePipe(&rd, &wr, NULL, 0));
    OVERLAPPED pr = {0};
    char pbuf[16] = {0};
    calls = 0;
    CHECK(ReadFileEx(rd, pbuf, sizeof pbuf, &pr, done));
    CHECK(pr.Internal == STATUS_PENDING);
    CHECK(SleepEx(30, TRUE) == 0 && calls == 0);
    DWORD wrote;
    CHECK(WriteFile(wr, "hello", 5, &wrote, NULL));
    CHECK(SleepEx(2000, TRUE) == WAIT_IO_COMPLETION);
    CHECK(calls == 1 && last_bytes == 5 && memcmp(pbuf, "hello", 5) == 0 && pr.InternalHigh == 5);
    CloseHandle(rd);
    CloseHandle(wr);

    printf("fileex_probe: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
