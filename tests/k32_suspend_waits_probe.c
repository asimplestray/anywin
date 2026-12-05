/* SuspendThread of a thread that is inside the runtime's wait and handle code (runtime/sync.c):
 * a worker polls 64 events at once, signals, waits on, creates and closes events in a tight loop,
 * so a suspend request mostly lands while it holds the runtime's locks; while it is suspended the
 * main thread signals and waits too (as a garbage collector does between SuspendThread and
 * ResumeThread). A suspend request must also find room for its signal frame wherever the worker's
 * stack ends (it is committed as it grows). On Windows the suspended thread holds nothing the
 * suspender needs, so this always completes; a watchdog fails the probe if it stops making progress. Also checks that the suspended worker really is
 * stopped and that GetThreadContext of it succeeds each time.
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static volatile LONG stop, worker_iters, progress;
static HANDLE ev_worker;
static HANDLE many[MAXIMUM_WAIT_OBJECTS]; /* never signaled: a poll of them checks each one */

static DWORD WINAPI worker(void *arg)
{
    (void)arg;
    while (!stop) {
        WaitForMultipleObjects(MAXIMUM_WAIT_OBJECTS, many, FALSE, 0);
        WaitForMultipleObjects(MAXIMUM_WAIT_OBJECTS, many, TRUE, 0);
        SetEvent(ev_worker);
        WaitForSingleObject(ev_worker, 0);
        HANDLE t = CreateEventW(NULL, TRUE, FALSE, NULL);
        SetEvent(t);
        WaitForSingleObject(t, 0);
        CloseHandle(t);
        InterlockedIncrement(&worker_iters);
    }
    return 0;
}

static DWORD WINAPI watchdog(void *arg)
{
    (void)arg;
    LONG last = -1;
    for (;;) {
        Sleep(10000);
        LONG now = progress;
        if (now == last) {
            printf("FAIL no progress after %ld suspensions (deadlock)\n", now);
            fflush(stdout);
            ExitProcess(1);
        }
        last = now;
    }
    return 0;
}

int main(void)
{
    for (int i = 0; i < MAXIMUM_WAIT_OBJECTS; i++)
        many[i] = CreateEventW(NULL, TRUE, FALSE, NULL);
    ev_worker = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE ev_main = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE w = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    while (worker_iters < 100)
        Sleep(1);
    const int rounds = 3000;
    int stopped = 1, ctx_ok = 1;
    for (int i = 0; i < rounds; i++) {
        if (SuspendThread(w) == (DWORD)-1) {
            stopped = 0;
            break;
        }
        LONG before = worker_iters;
        SetEvent(ev_main); /* the runtime's wait lock, while the worker is suspended */
        WaitForSingleObject(ev_main, 0);
        HANDLE t = CreateEventW(NULL, FALSE, TRUE, NULL); /* and its handle table */
        WaitForSingleObject(t, 0);
        CloseHandle(t);
        CONTEXT c;
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (!GetThreadContext(w, &c))
            ctx_ok = 0;
        if (worker_iters != before)
            stopped = 0;
        ResumeThread(w);
        InterlockedIncrement(&progress);
        if (i % 64 == 0)
            Sleep(0);
    }
    check(progress == rounds, "every suspension of a thread inside waits completes");
    check(stopped, "the suspended thread does not run");
    check(ctx_ok, "GetThreadContext of the suspended thread");
    LONG at = worker_iters;
    Sleep(50);
    check(worker_iters > at, "the thread runs again after ResumeThread");
    stop = 1;
    check(WaitForSingleObject(w, 10000) == WAIT_OBJECT_0, "the thread finishes");
    printf("done fails=%d\n", fails);
    return fails != 0;
}
