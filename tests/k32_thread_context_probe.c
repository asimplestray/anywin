/* SuspendThread / ResumeThread / GetThreadContext / SetThreadContext (runtime/sync.c with the context
 * capture in runtime/seh.c and runtime/seh_x86.c), and VirtualQuery's region start:
 *  - the suspend count: SuspendThread returns the previous count, ResumeThread too, a thread created
 *    suspended starts on its last resume;
 *  - a suspended thread stops: a spinning counter does not move until it is resumed;
 *  - GetThreadContext of a suspended thread gives its registers: the stack pointer lies within the
 *    thread's own stack, the instruction pointer within the program's code;
 *  - SetThreadContext: a register changed while the thread is suspended is the value it resumes with;
 *  - GetThreadContext on the calling thread succeeds;
 *  - VirtualQuery: BaseAddress is the page holding the address, as on Windows.
 * Prints "ok NAME" / "FAIL NAME" per check and "done fails=N". */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int c, const char *what)
{
    printf("%s %s\n", c ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!c)
        fails++;
}

static volatile LONG counter, stop;
static volatile ULONG_PTR stack_lo, stack_hi;

static DWORD WINAPI spinner(void *arg)
{
    (void)arg;
    MEMORY_BASIC_INFORMATION mbi;
    char here = 0;
    VirtualQuery(&here, &mbi, sizeof mbi);
    stack_lo = (ULONG_PTR)mbi.AllocationBase;
    stack_hi = (ULONG_PTR)&here + 0x10000;
    while (!stop)
        InterlockedIncrement(&counter);
    return 0;
}

/* returns the value its register holds when it is redirected: the loop keeps a marker in a callee-saved
 * register; the main thread changes it through SetThreadContext */
static volatile LONG seen = -1;
static DWORD WINAPI waiter(void *arg)
{
    (void)arg;
#ifdef _WIN64
    register unsigned long long v __asm__("rbx") = 1;
    __asm__ volatile("1: pause\n\tcmp $1, %%rbx\n\tje 1b" : "+r"(v));
#else
    register unsigned long v __asm__("ebx") = 1;
    __asm__ volatile("1: pause\n\tcmp $1, %%ebx\n\tje 1b" : "+r"(v));
#endif
    seen = (LONG)v;
    return 0;
}

static DWORD WINAPI started(void *arg)
{
    *(volatile LONG *)arg = 1;
    return 0;
}

int main(void)
{
    /* GetThreadContext on the calling thread */
    CONTEXT cx;
    memset(&cx, 0, sizeof cx);
    cx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
#ifdef _WIN64
    check(GetThreadContext(GetCurrentThread(), &cx) && cx.Rsp && cx.Rip, "GetThreadContext on the calling thread");
#else
    check(GetThreadContext(GetCurrentThread(), &cx) && cx.Esp && cx.Eip, "GetThreadContext on the calling thread");
#endif

    /* VirtualQuery: the region starts at the page holding the address */
    char local[64];
    MEMORY_BASIC_INFORMATION mbi;
    ULONG_PTR addr = (ULONG_PTR)&local[32];
    check(VirtualQuery((void *)addr, &mbi, sizeof mbi) && (ULONG_PTR)mbi.BaseAddress == (addr & ~(ULONG_PTR)0xfff) &&
              (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize > addr,
          "VirtualQuery: BaseAddress is the page holding the address");
    void *v = VirtualAlloc(NULL, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    check(v && VirtualQuery((char *)v + 0x2010, &mbi, sizeof mbi) && mbi.BaseAddress == (char *)v + 0x2000 &&
              mbi.RegionSize == 0x2000 && mbi.AllocationBase == v,
          "VirtualQuery inside a VirtualAlloc region");
    VirtualFree(v, 0, MEM_RELEASE);

    /* created suspended: counts, and the thread starts on its last resume */
    volatile LONG flag = 0;
    HANDLE t = CreateThread(NULL, 0, started, (void *)&flag, CREATE_SUSPENDED, NULL);
    Sleep(50);
    check(flag == 0, "a thread created suspended does not run");
    check(SuspendThread(t) == 1, "SuspendThread of a thread created suspended returns 1");
    check(ResumeThread(t) == 2, "ResumeThread returns 2");
    Sleep(50);
    check(flag == 0, "still suspended at count 1");
    check(ResumeThread(t) == 1, "ResumeThread returns 1");
    check(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && flag == 1, "the thread runs after its last resume");
    check(ResumeThread(t) == 0, "ResumeThread of a running thread returns 0");
    CloseHandle(t);

    /* a running thread stops */
    t = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    while (counter < 1000)
        Sleep(1);
    check(SuspendThread(t) == 0, "SuspendThread of a running thread returns 0");
    LONG c0 = counter;
    Sleep(100);
    check(counter == c0, "a suspended thread does not run");
    check(SuspendThread(t) == 1, "a second SuspendThread returns 1");
    memset(&cx, 0, sizeof cx);
    cx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    BOOL got = GetThreadContext(t, &cx);
#ifdef _WIN64
    ULONG_PTR sp = cx.Rsp, ip = cx.Rip;
#else
    ULONG_PTR sp = cx.Esp, ip = cx.Eip;
#endif
    check(got, "GetThreadContext of a suspended thread");
    check(sp >= stack_lo && sp < stack_hi, "its stack pointer is on its own stack");
    HMODULE self = GetModuleHandleA(NULL);
    check(ip >= (ULONG_PTR)self && ip < (ULONG_PTR)self + 0x1000000, "its instruction pointer is in the program");
    check(ResumeThread(t) == 2 && counter == c0, "ResumeThread to count 1: still stopped");
    check(ResumeThread(t) == 1, "ResumeThread to count 0");
    Sleep(50);
    check(counter != c0, "the resumed thread runs again");
    stop = 1;
    WaitForSingleObject(t, 5000);
    CloseHandle(t);

    /* SetThreadContext: the changed register is the one it resumes with */
    t = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    Sleep(50);
    check(SuspendThread(t) == 0, "SuspendThread of the waiting thread");
    memset(&cx, 0, sizeof cx);
    cx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    got = GetThreadContext(t, &cx);
#ifdef _WIN64
    check(got && cx.Rbx == 1, "its marker register is 1");
    cx.Rbx = 42;
#else
    check(got && cx.Ebx == 1, "its marker register is 1");
    cx.Ebx = 42;
#endif
    check(SetThreadContext(t, &cx), "SetThreadContext");
    check(ResumeThread(t) == 1, "ResumeThread");
    check(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && seen == 42, "the thread resumed with the changed register");
    CloseHandle(t);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
