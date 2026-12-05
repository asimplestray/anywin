/* Conformance probe: the Windows thread stack, TEB and first-chance exception model.
 *
 *  - TEB StackBase / StackLimit / DeallocationStack of the main thread and of CreateThread threads
 *    (PE-header sizes, a commit size, STACK_SIZE_PARAM_IS_A_RESERVATION), and VirtualQuery's view of
 *    the stack: reserved pages from DeallocationStack, a PAGE_GUARD page right below StackLimit,
 *    committed read-write pages up to StackBase, all one allocation;
 *  - growth through the guard page (__chkstk probes) without any exception reaching the program;
 *  - stack overflow: STATUS_STACK_OVERFLOW seen first by a vectored handler, then by __except,
 *    with SetThreadStackGuarantee and _resetstkoflw;
 *  - a code stub copied to a thread's stack: executing it faults (DEP, execute flag in the
 *    record), VirtualProtect to PAGE_EXECUTE_READWRITE makes it run, and a scan of the stack's
 *    committed regions (found with VirtualQuery) finds it;
 *  - PAGE_GUARD on VirtualAlloc memory and on an image page: STATUS_GUARD_PAGE_VIOLATION once,
 *    then the page is accessible, also when a vectored handler resumes the access.
 *
 * x86-64: built by clang for the mingw target (__try/__except). x86: built by mingw gcc, which has no
 * __try, with a frame-based handler registered at fs:0 that resumes after the guarded call (the
 * same dispatch path Windows x86 SEH uses). Prints PASS/FAIL lines, then
 * "done failures=N"; the exit status is the failure count. */
#include <windows.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN64
#define TEB_DEALLOC 0x1478
#define TEB_GUARANTEE 0x1748
#else
#define TEB_DEALLOC 0xe0c
#define TEB_GUARANTEE 0xf78
#endif
#define PG 4096u
#define KB 1024u
#define MB (1024u * 1024u)

static int failures;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
    fflush(stdout);
}

typedef struct {
    ULONG_PTR base, limit, dealloc;
} STK;

static void stk_now(STK *s)
{
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    s->base = (ULONG_PTR)tib->StackBase;
    s->limit = (ULONG_PTR)tib->StackLimit;
    s->dealloc = *(ULONG_PTR *)((char *)NtCurrentTeb() + TEB_DEALLOC);
}

static ULONG_PTR hdr_reserve, hdr_commit;
static void header_sizes(void)
{
    const BYTE *b = (const BYTE *)GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(b + ((const IMAGE_DOS_HEADER *)b)->e_lfanew);
    hdr_reserve = (nt->OptionalHeader.SizeOfStackReserve + 0xffff) & ~(ULONG_PTR)0xffff;
    hdr_commit = (nt->OptionalHeader.SizeOfStackCommit + PG - 1) & ~(ULONG_PTR)(PG - 1);
}

/* first-chance bookkeeping: a vectored handler and the __except filters number what they see */
static volatile LONG seq, veh_count, veh_seq, filt_seq;
static volatile DWORD veh_code, filt_code;
static volatile ULONG_PTR veh_info0, veh_info1, filt_info0, filt_info1;
static volatile int veh_resume_guard; /* resume a STATUS_GUARD_PAGE_VIOLATION */

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode == 0x406D1388 || r->ExceptionCode == DBG_PRINTEXCEPTION_C)
        return EXCEPTION_CONTINUE_SEARCH;
    veh_count++;
    veh_code = r->ExceptionCode;
    veh_seq = ++seq;
    veh_info0 = r->NumberParameters > 0 ? r->ExceptionInformation[0] : ~(ULONG_PTR)0;
    veh_info1 = r->NumberParameters > 1 ? r->ExceptionInformation[1] : 0;
    if (veh_resume_guard && r->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION)
        return EXCEPTION_CONTINUE_EXECUTION; /* the guard is gone: the access now succeeds */
    return EXCEPTION_CONTINUE_SEARCH;
}

static void veh_reset(void)
{
    veh_count = 0;
    veh_code = filt_code = 0;
    veh_seq = filt_seq = 0;
    veh_info0 = veh_info1 = filt_info0 = filt_info1 = 0;
}

static int filt(EXCEPTION_POINTERS *ep, DWORD want)
{
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;
    filt_code = r->ExceptionCode;
    filt_seq = ++seq;
    filt_info0 = r->NumberParameters > 0 ? r->ExceptionInformation[0] : ~(ULONG_PTR)0;
    filt_info1 = r->NumberParameters > 1 ? r->ExceptionInformation[1] : 0;
    return !want || r->ExceptionCode == want ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

/* TRY(code) ... EXCEPT ... END_TRY: run the body; a fault whose code is `code` (0: any) lands in the
 * EXCEPT part after filt() saw it */
#if defined(_WIN64) || defined(__clang__)
#define TRY(code)                                                                                      \
    {                                                                                                  \
        DWORD want_ = (code);                                                                          \
        __try {
#define EXCEPT                                                                                         \
    }                                                                                                  \
    __except (filt(GetExceptionInformation(), want_)) {
#define END_TRY                                                                                        \
    }                                                                                                  \
    }
#else
typedef struct REG {
    struct REG *prev;
    void *handler;
    void *jb[5]; /* __builtin_setjmp: ebp, resume address, esp */
    DWORD want;
    volatile int caught;
} REG;

static EXCEPTION_DISPOSITION __cdecl x86_handler(EXCEPTION_RECORD *r, void *frame, CONTEXT *c, void *d)
{
    (void)d;
    REG *g = frame;
    if (r->ExceptionFlags & 6) /* unwinding */
        return ExceptionContinueSearch;
    EXCEPTION_POINTERS ep = {r, c};
    if (filt(&ep, g->want) != EXCEPTION_EXECUTE_HANDLER)
        return ExceptionContinueSearch;
    g->caught = 1;
    c->Ebp = (DWORD)g->jb[0];
    c->Eip = (DWORD)g->jb[1];
    c->Esp = (DWORD)g->jb[2];
    return ExceptionContinueExecution;
}

static void reg_push(REG *g, DWORD want)
{
    g->want = want;
    g->caught = 0;
    g->handler = (void *)x86_handler;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(g->prev));
    __asm__ volatile("movl %0, %%fs:0" : : "r"(g) : "memory");
}
static void reg_pop(REG *g) { __asm__ volatile("movl %0, %%fs:0" : : "r"(g->prev) : "memory"); }

#define TRY(code)                                                                                      \
    {                                                                                                  \
        REG reg_;                                                                                      \
        reg_push(&reg_, (code));                                                                       \
        if (!__builtin_setjmp(reg_.jb)) {
#define EXCEPT                                                                                         \
    reg_pop(&reg_);                                                                                    \
    }                                                                                                  \
    else reg_pop(&reg_);                                                                               \
    if (reg_.caught) {
#define END_TRY                                                                                        \
    }                                                                                                  \
    }
#endif

/* VirtualQuery's view of the current thread's stack, from DeallocationStack to StackBase */
static void check_layout(const char *who, ULONG_PTR want_reserve, ULONG_PTR want_commit)
{
    char what[200];
    volatile char here = 0;
    STK s;
    stk_now(&s);
    ULONG_PTR sp = (ULONG_PTR)&here;
#define CK(c, ...)                                                                                     \
    do {                                                                                               \
        snprintf(what, sizeof what, __VA_ARGS__);                                                      \
        check(c, what);                                                                                \
    } while (0)
    CK(s.limit < sp && sp < s.base, "%s: a local lies between StackLimit and StackBase", who);
    CK(s.dealloc && s.dealloc < s.limit && !(s.dealloc & 0xffff),
       "%s: DeallocationStack is below StackLimit, 64 KiB aligned", who);
    CK(!(s.base & (PG - 1)) && !(s.limit & (PG - 1)), "%s: StackBase and StackLimit are page aligned", who);
    if (want_reserve)
        CK(s.base - s.dealloc == want_reserve, "%s: reserve %lu KiB (StackBase - DeallocationStack, got %lu KiB)",
           who, (unsigned long)(want_reserve / KB), (unsigned long)((s.base - s.dealloc) / KB));
    if (want_commit)
        CK(s.base - s.limit >= want_commit, "%s: at least %lu KiB committed (got %lu KiB)", who,
           (unsigned long)(want_commit / KB), (unsigned long)((s.base - s.limit) / KB));
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    CK(lo == s.dealloc && hi == s.base, "%s: GetCurrentThreadStackLimits gives DeallocationStack and StackBase", who);

    MEMORY_BASIC_INFORMATION m;
    CK(VirtualQuery((void *)sp, &m, sizeof m) == sizeof m && (ULONG_PTR)m.AllocationBase == s.dealloc &&
           m.State == MEM_COMMIT && m.Protect == PAGE_READWRITE && m.Type == MEM_PRIVATE &&
           m.AllocationProtect == PAGE_READWRITE,
       "%s: VirtualQuery(local): committed read-write private, AllocationBase = DeallocationStack", who);

    /* walk: reserved, then guard ending at StackLimit, then committed */
    int phase = 0, ok = 1, saw_reserved = 0, saw_guard = 0;
    ULONG_PTR a = s.dealloc;
    while (ok && a < s.base) {
        if (VirtualQuery((void *)a, &m, sizeof m) != sizeof m || (ULONG_PTR)m.BaseAddress != a ||
            (ULONG_PTR)m.AllocationBase != s.dealloc) {
            ok = 0;
            break;
        }
        ULONG_PTR end = a + m.RegionSize;
        if (m.State == MEM_RESERVE) {
            ok = phase == 0 && end <= s.limit;
            saw_reserved = 1;
        } else if (m.State == MEM_COMMIT && (m.Protect & PAGE_GUARD)) {
            ok = phase <= 1 && m.Protect == (PAGE_READWRITE | PAGE_GUARD) && end == s.limit;
            phase = 1;
            saw_guard = 1;
        } else if (m.State == MEM_COMMIT) {
            ok = a >= s.limit && (m.Protect == PAGE_READWRITE || m.Protect == PAGE_EXECUTE_READWRITE);
            phase = 2;
        } else {
            ok = 0;
        }
        a = end;
    }
    CK(ok && a >= s.base, "%s: regions from DeallocationStack: reserved, guard, committed, one allocation", who);
    CK(saw_reserved, "%s: reserved pages below the guard", who);
    CK(saw_guard, "%s: a PAGE_READWRITE|PAGE_GUARD page right below StackLimit", who);
}

/* ---- threads -------------------------------------------------------------------------------- */
typedef struct {
    ULONG_PTR reserve, commit;
} LAYOUT_ARG;

static DWORD WINAPI layout_thread(void *p)
{
    LAYOUT_ARG *a = p;
    char who[64];
    snprintf(who, sizeof who, "thread (reserve %lu KiB)", (unsigned long)(a->reserve / KB));
    check_layout(who, a->reserve, a->commit);
    return 0;
}

static void run_thread(LPTHREAD_START_ROUTINE fn, void *arg, SIZE_T size, DWORD flags)
{
    HANDLE h = CreateThread(NULL, size, fn, arg, flags, NULL);
    check(h != NULL, "CreateThread");
    if (h) {
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
    }
}

/* growth: a 64 KiB frame (__chkstk probes it page by page) moves StackLimit down, no exception */
__attribute__((noinline)) static ULONG_PTR big_frame(void)
{
    volatile char buf[64 * KB];
    buf[0] = 1;
    buf[sizeof buf - 1] = 2;
    ULONG_PTR a = (ULONG_PTR)buf;
    return a;
}

static DWORD WINAPI growth_thread(void *unused)
{
    (void)unused;
    STK a, b;
    stk_now(&a);
    veh_reset();
    ULONG_PTR low = big_frame();
    stk_now(&b);
    check(b.limit < a.limit && b.limit <= low, "growth: StackLimit moved down past the 64 KiB frame");
    check(veh_count == 0, "growth: the guard page touches raised nothing the program sees");
    check(b.dealloc == a.dealloc && b.base == a.base, "growth: StackBase and DeallocationStack unchanged");
    MEMORY_BASIC_INFORMATION m;
    check(VirtualQuery((void *)(b.limit - 1), &m, sizeof m) && m.Protect == (PAGE_READWRITE | PAGE_GUARD),
          "growth: a new guard page right below the new StackLimit");
    return 0;
}

/* ---- overflow ------------------------------------------------------------------------------- */
__attribute__((noinline)) static int recurse(int n)
{
    volatile char b[1000];
    b[0] = (char)n;
    return recurse(n + 1) + b[0];
}

static int overflow_once(const char *who)
{
    char what[160];
    STK s;
    stk_now(&s);
    veh_reset();
    int caught = 0;
    TRY(STATUS_STACK_OVERFLOW)
        recurse(0);
    EXCEPT
        caught = 1;
    END_TRY
    snprintf(what, sizeof what, "%s: STATUS_STACK_OVERFLOW caught by __except (code %#lx)", who,
             (unsigned long)filt_code);
    check(caught && filt_code == STATUS_STACK_OVERFLOW, what);
    snprintf(what, sizeof what, "%s: vectored handler saw it first (first chance)", who);
    check(veh_code == STATUS_STACK_OVERFLOW && veh_seq && veh_seq < filt_seq, what);
    snprintf(what, sizeof what, "%s: the faulting address lies in the stack's reservation", who);
    check(filt_info1 >= s.dealloc && filt_info1 < s.base, what);
    return caught;
}

static DWORD WINAPI overflow_thread(void *unused)
{
    (void)unused;
    STK s;
    if (!overflow_once("overflow"))
        return 1;
    stk_now(&s);
    check(s.limit - s.dealloc < 64 * KB, "overflow: StackLimit ended near DeallocationStack");
    check(_resetstkoflw() != 0, "overflow: _resetstkoflw puts the guard back");
    stk_now(&s);
    MEMORY_BASIC_INFORMATION m;
    check(VirtualQuery((void *)(s.limit - 1), &m, sizeof m) && (m.Protect & PAGE_GUARD),
          "overflow: guard page below StackLimit after _resetstkoflw");
    overflow_once("overflow after _resetstkoflw");
    return 0;
}

static DWORD WINAPI guarantee_thread(void *unused)
{
    (void)unused;
    ULONG g = 0;
    check(SetThreadStackGuarantee(&g), "SetThreadStackGuarantee query");
    ULONG want = 64 * KB;
    check(SetThreadStackGuarantee(&want), "SetThreadStackGuarantee(64 KiB)");
    g = 0;
    SetThreadStackGuarantee(&g);
    check(g == 64 * KB, "SetThreadStackGuarantee returns the guarantee set before");
    check(*(ULONG *)((char *)NtCurrentTeb() + TEB_GUARANTEE) == 64 * KB, "TEB GuaranteedStackBytes is 64 KiB");
    ULONG huge = 64 * MB;
    check(!SetThreadStackGuarantee(&huge) && GetLastError() == ERROR_INVALID_PARAMETER,
          "SetThreadStackGuarantee larger than the stack fails");
    if (overflow_once("overflow with a 64 KiB guarantee")) {
        STK s;
        stk_now(&s);
        check(s.limit - s.dealloc >= 64 * KB, "overflow raised with the guaranteed 64 KiB still reserved");
    }
    return 0;
}

/* ---- a code stub on the stack --------------------------------------------------------------- */
static const unsigned char stub_code[] = {0xb8, 0x78, 0x56, 0x34, 0x12, 0xc3}; /* mov eax, 0x12345678; ret */
static const char marker[] = "AW-STACK-STUB-7c1e";

/* the committed, readable regions between StackLimit and StackBase hold the marker at want */
static int scan_stack(const void *want, size_t *scanned)
{
    STK s;
    stk_now(&s);
    MEMORY_BASIC_INFORMATION m;
    int found = 0;
    *scanned = 0;
    for (ULONG_PTR a = s.limit; a < s.base; a = (ULONG_PTR)m.BaseAddress + m.RegionSize) {
        if (!VirtualQuery((void *)a, &m, sizeof m))
            return 0;
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            continue;
        const char *p = m.BaseAddress, *e = p + m.RegionSize;
        if ((ULONG_PTR)e > s.base)
            e = (const char *)s.base;
        for (; p + sizeof marker <= e; p++)
            if (*p == marker[0] && !memcmp(p, marker, sizeof marker) && p == want)
                found = 1;
        *scanned += (size_t)(e - (const char *)m.BaseAddress);
    }
    return found;
}

static DWORD WINAPI stub_thread(void *unused)
{
    (void)unused;
    STK s;
    stk_now(&s);
    unsigned char stub[64] __attribute__((aligned(16)));
    memset(stub, 0xcc, sizeof stub);
    memcpy(stub, stub_code, sizeof stub_code);
    memcpy(stub + 16, marker, sizeof marker);
    int (*fn)(void) = (int (*)(void))(void *)stub;

    veh_reset();
    int faulted = 0;
    TRY(STATUS_ACCESS_VIOLATION)
        fn();
    EXCEPT
        faulted = 1;
    END_TRY
    check(faulted, "stub: executing a stack copy faults (DEP) and __except catches it");
    check(filt_info0 == 8 && filt_info1 == (ULONG_PTR)stub, "stub: an execute fault at the stub's address");
    check(veh_code == STATUS_ACCESS_VIOLATION && veh_seq < filt_seq, "stub: vectored handler saw it first");

    MEMORY_BASIC_INFORMATION m;
    DWORD old = 0, old2 = 0;
    check(VirtualProtect(stub, sizeof stub, PAGE_EXECUTE_READWRITE, &old) && old == PAGE_READWRITE,
          "stub: VirtualProtect(PAGE_EXECUTE_READWRITE) on the stack, old protection PAGE_READWRITE");
    check(VirtualQuery(stub, &m, sizeof m) && m.Protect == PAGE_EXECUTE_READWRITE &&
              (ULONG_PTR)m.AllocationBase == s.dealloc,
          "stub: VirtualQuery shows the stack page executable, same allocation");
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof stub);
    int r = 0;
    TRY(0)
        r = fn();
    EXCEPT
        r = -1;
    END_TRY
    check(r == 0x12345678, "stub: the stack copy runs once executable");

    size_t scanned = 0;
    check(scan_stack(stub + 16, &scanned), "stub: a scan of the committed stack regions finds the copy");
    check(scanned >= s.base - (ULONG_PTR)stub, "stub: the scan covered the stack from the stub up to StackBase");
    check(VirtualProtect(stub, sizeof stub, old, &old2) && old2 == PAGE_EXECUTE_READWRITE,
          "stub: protection restored");
    check(VirtualQuery(stub, &m, sizeof m) && m.Protect == PAGE_READWRITE, "stub: page read-write again");
    return 0;
}

/* ---- PAGE_GUARD ----------------------------------------------------------------------------- */
static __attribute__((aligned(4096))) volatile char image_page[2 * 4096];

/* faults inside __try must come from a call: clang's __try (without -fasync-exceptions) covers calls */
__attribute__((noinline)) static char read_at(volatile char *p) { return *p; }
__attribute__((noinline)) static void write_at(volatile char *p, char v) { *p = v; }

static void guard_case(volatile char *p, const char *who)
{
    char what[160];
    MEMORY_BASIC_INFORMATION m;
    snprintf(what, sizeof what, "%s: VirtualQuery shows PAGE_READWRITE|PAGE_GUARD", who);
    check(VirtualQuery((void *)p, &m, sizeof m) && m.Protect == (PAGE_READWRITE | PAGE_GUARD), what);
    veh_reset();
    int caught = 0;
    TRY(STATUS_GUARD_PAGE_VIOLATION)
        read_at(p + 8);
    EXCEPT
        caught = 1;
    END_TRY
    snprintf(what, sizeof what, "%s: first read raises STATUS_GUARD_PAGE_VIOLATION (got %#lx)", who,
             (unsigned long)filt_code);
    check(caught, what);
    snprintf(what, sizeof what, "%s: read fault at the touched address, vectored handler first", who);
    check(filt_info0 == 0 && filt_info1 == (ULONG_PTR)(p + 8) && veh_seq && veh_seq < filt_seq, what);
    veh_reset();
    caught = 0;
    TRY(0)
        write_at(p + 9, 5);
    EXCEPT
        caught = 1;
    END_TRY
    snprintf(what, sizeof what, "%s: the guard is one-shot (next access succeeds)", who);
    check(!caught && veh_count == 0 && p[9] == 5, what);
    snprintf(what, sizeof what, "%s: VirtualQuery shows PAGE_READWRITE after the touch", who);
    check(VirtualQuery((void *)p, &m, sizeof m) && m.Protect == PAGE_READWRITE, what);
}

static void guard_tests(void)
{
    volatile char *p = VirtualAlloc(NULL, 2 * PG, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
    check(p != NULL, "VirtualAlloc(PAGE_READWRITE|PAGE_GUARD)");
    if (!p)
        return;
    guard_case(p, "VirtualAlloc guard");
    DWORD old = 0;
    MEMORY_BASIC_INFORMATION m;
    check(VirtualQuery((void *)(p + PG), &m, sizeof m) && m.Protect == (PAGE_READWRITE | PAGE_GUARD),
          "VirtualAlloc guard: the second page keeps its guard");
    /* a write fault, resumed by the vectored handler */
    veh_reset();
    veh_resume_guard = 1;
    write_at(p + PG + 3, 7);
    veh_resume_guard = 0;
    check(veh_count == 1 && veh_code == STATUS_GUARD_PAGE_VIOLATION && veh_info0 == 1 &&
              veh_info1 == (ULONG_PTR)(p + PG + 3) && p[PG + 3] == 7,
          "VirtualAlloc guard: write fault resumed by a vectored handler, the write lands");
    check(VirtualProtect((void *)p, PG, PAGE_READWRITE | PAGE_GUARD, &old) && old == PAGE_READWRITE,
          "VirtualProtect(PAGE_GUARD) sets the guard again");
    guard_case(p, "VirtualProtect guard");
    VirtualFree((void *)p, 0, MEM_RELEASE);

    image_page[0] = 1;
    check(VirtualProtect((void *)image_page, PG, PAGE_READWRITE | PAGE_GUARD, &old) && old == PAGE_READWRITE,
          "VirtualProtect(PAGE_GUARD) on an image page");
    guard_case(image_page, "image guard");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    header_sizes();
    AddVectoredExceptionHandler(1, veh);

    check_layout("main thread", hdr_reserve, 0);

    LAYOUT_ARG def = {hdr_reserve, hdr_commit};
    run_thread(layout_thread, &def, 0, 0);
    LAYOUT_ARG res = {256 * KB, hdr_commit};
    run_thread(layout_thread, &res, 256 * KB, STACK_SIZE_PARAM_IS_A_RESERVATION);
    ULONG_PTR commit = hdr_reserve + MB / 2; /* a commit size above the reserve */
    LAYOUT_ARG com = {(commit + MB - 1) & ~(ULONG_PTR)(MB - 1), commit};
    run_thread(layout_thread, &com, commit, 0);

    run_thread(growth_thread, NULL, 256 * KB, STACK_SIZE_PARAM_IS_A_RESERVATION);
    run_thread(overflow_thread, NULL, 256 * KB, STACK_SIZE_PARAM_IS_A_RESERVATION);
    run_thread(guarantee_thread, NULL, 512 * KB, STACK_SIZE_PARAM_IS_A_RESERVATION);
    run_thread(stub_thread, NULL, 256 * KB, STACK_SIZE_PARAM_IS_A_RESERVATION);
    guard_tests();

    printf("done failures=%d\n", failures);
    return failures;
}
