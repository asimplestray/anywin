/* exe for tests/dll_tls_late.sh: tlslate.dll is loaded with LoadLibrary after a worker thread
 * already exists (it waits on an event), then a thread created after the load is started. Every
 * thread must read the DLL's initialised TLS value (1234), writes stay per thread, and each thread
 * has its own block. Prints one "name: ..." line per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>

typedef int (*get_fn)(void);
typedef void (*set_fn)(int);
typedef int *(*addr_fn)(void);

static get_fn tl_get;
static set_fn tl_set;
static addr_fn tl_addr;
static HANDLE go_event;
static volatile LONG worker_ready;
static int worker_read, worker_read2, worker_addr_ok;
static int *worker_addr;
static int fails;

static void report(const char *what, int ok)
{
    printf("%s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok)
        fails++;
}

/* waits for the event, then reads the value, writes its own and reads it back */
static DWORD WINAPI early_worker(LPVOID arg)
{
    (void)arg;
    InterlockedExchange(&worker_ready, 1);
    WaitForSingleObject(go_event, INFINITE);
    worker_read = tl_get();
    worker_addr = tl_addr();
    tl_set(5000);
    worker_read2 = tl_get();
    return 0;
}

static DWORD WINAPI late_worker(LPVOID arg)
{
    (void)arg;
    int *a = tl_addr();
    worker_read = tl_get();
    tl_set(77);
    worker_addr_ok = a != NULL && a != worker_addr && tl_get() == 77;
    return 0;
}

int main(void)
{
    go_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE early = CreateThread(NULL, 0, early_worker, NULL, 0, NULL);
    while (!InterlockedCompareExchange(&worker_ready, 0, 0))
        Sleep(1);

    HMODULE lib = LoadLibraryA("tlslate.dll");
    if (!lib) {
        printf("LoadLibrary(tlslate.dll) failed: %lu\n", (unsigned long)GetLastError());
        return 3;
    }
    tl_get = (get_fn)GetProcAddress(lib, "tl_get");
    tl_set = (set_fn)GetProcAddress(lib, "tl_set");
    tl_addr = (addr_fn)GetProcAddress(lib, "tl_addr");
    if (!tl_get || !tl_set || !tl_addr) {
        printf("GetProcAddress failed: %lu\n", (unsigned long)GetLastError());
        return 3;
    }

    int *main_addr = tl_addr();
    report("main thread reads the initialised value after a late load", tl_get() == 1234);
    tl_set(7);
    report("main thread writes and reads back", tl_get() == 7);
    tl_set(1234);

    SetEvent(go_event);
    WaitForSingleObject(early, INFINITE);
    CloseHandle(early);
    report("worker started before the load reads 1234", worker_read == 1234);
    report("worker started before the load: its own write reads back", worker_read2 == 5000);
    report("main thread unaffected by the worker's write", tl_get() == 1234);
    report("worker and main have distinct TLS blocks", worker_addr != main_addr);

    HANDLE late = CreateThread(NULL, 0, late_worker, NULL, 0, NULL);
    WaitForSingleObject(late, INFINITE);
    CloseHandle(late);
    report("thread created after the load reads 1234", worker_read == 1234);
    report("thread created after the load has its own block", worker_addr_ok);

    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
