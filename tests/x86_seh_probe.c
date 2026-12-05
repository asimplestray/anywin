/* 32-bit (x86) MSVC-style SEH probe: __try/__except around a hardware fault, an integer division by
 * zero and RaiseException; filters returning EXECUTE_HANDLER / CONTINUE_SEARCH / CONTINUE_EXECUTION;
 * nested __try; __finally on the normal and the abnormal path (AbnormalTermination); GetExceptionCode
 * and GetExceptionInformation; vectored handlers that resume after fixing the context; longjmp out of
 * a __try (the registration chain is unwound); the top-level filter for an exception nobody handles.
 * Built with clang --target=i686-pc-windows-msvc (it emits _except_handler3 frames) and linked with
 * MinGW against msvcrt/kernel32, without the Windows headers. Prints "ok/FAIL <name>", "done fails=N". */
typedef unsigned long DWORD;
typedef long LONG;
typedef unsigned int UINT;
typedef unsigned long ULONG_PTR;
typedef void *PVOID;

typedef struct EXCEPTION_RECORD {
    DWORD ExceptionCode, ExceptionFlags;
    struct EXCEPTION_RECORD *ExceptionRecord;
    PVOID ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD;

typedef struct {
    DWORD ContextFlags, Dr[6];
    unsigned char FloatSave[112];
    DWORD SegGs, SegFs, SegEs, SegDs, Edi, Esi, Ebx, Edx, Ecx, Eax, Ebp, Eip, SegCs, EFlags, Esp, SegSs;
    unsigned char Ext[512];
} CONTEXT;

typedef struct {
    EXCEPTION_RECORD *ExceptionRecord;
    CONTEXT *ContextRecord;
} EXCEPTION_POINTERS;

typedef LONG(__stdcall *VEH)(EXCEPTION_POINTERS *);
typedef LONG(__stdcall *TOPFILTER)(EXCEPTION_POINTERS *);

__declspec(dllimport) void __stdcall RaiseException(DWORD, DWORD, DWORD, const ULONG_PTR *);
__declspec(dllimport) PVOID __stdcall AddVectoredExceptionHandler(DWORD, VEH);
__declspec(dllimport) DWORD __stdcall RemoveVectoredExceptionHandler(PVOID);
__declspec(dllimport) TOPFILTER __stdcall SetUnhandledExceptionFilter(TOPFILTER);
__declspec(dllimport) void __stdcall ExitProcess(UINT);
__declspec(dllimport) int __cdecl printf(const char *, ...);
__declspec(dllimport) int __cdecl fflush(void *);
__declspec(dllimport) int __cdecl _setjmp3(void *, int, ...);
__declspec(dllimport) void __cdecl longjmp(void *, int);

#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_CONTINUE_EXECUTION (-1)
#define STATUS_ACCESS_VIOLATION 0xC0000005u
#define STATUS_INTEGER_DIVIDE_BY_ZERO 0xC0000094u

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        if (cond)                                                                                  \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            printf("FAIL %s (line %d)\n", name, __LINE__);                                         \
            fails++;                                                                               \
        }                                                                                          \
    } while (0)

static volatile int zero;
static volatile int *volatile null_ptr;

static int __declspec(noinline) fault_read(void) { return *null_ptr; }
static volatile int sink;
static void __declspec(noinline) divide(int a) { sink = a / zero; }

static void __declspec(noinline) raise_custom(int n)
{
    ULONG_PTR args[3] = {11, 22, (ULONG_PTR)n};
    RaiseException(0xE0001234u, 0, 3, args);
}

/* __finally on an abnormal exit: runs during the unwind of the outer __except */
static int finally_ran, finally_abnormal, after_fault;
static void __declspec(noinline) finally_inner(void)
{
    __try {
        fault_read();
        after_fault = 1;
    } __finally {
        finally_ran++;
        finally_abnormal = _abnormal_termination();
    }
}

static int filter_calls;
static int count_filter(DWORD code, int ret)
{
    filter_calls++;
    (void)code;
    return ret;
}

static int veh_hits;
static LONG __stdcall skip_veh(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode == 0xE0000777u) {
        veh_hits++;
        return EXCEPTION_CONTINUE_EXECUTION; /* RaiseException just returns */
    }
    if (ep->ExceptionRecord->ExceptionCode == STATUS_ACCESS_VIOLATION && ep->ContextRecord->Eax == 0x5150) {
        veh_hits++;
        ep->ContextRecord->Eip += 2; /* skip "mov (%eax), %eax" (8b 00) */
        ep->ContextRecord->Eax = 77;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static int __declspec(noinline) fault_at_5150(void)
{
    int r;
    __asm__ volatile("mov $0x5150, %%eax\n\t.byte 0x8b, 0x00\n\tmov %%eax, %0" : "=r"(r) : : "eax", "memory");
    return r;
}

static int jbuf[16];
static void __declspec(noinline) jump_out(void) { longjmp(jbuf, 3); }

static LONG __stdcall top(EXCEPTION_POINTERS *ep)
{
    printf("ok top_level_filter code=%#lx\n", ep->ExceptionRecord->ExceptionCode);
    printf("done fails=%d\n", fails);
    fflush(0);
    ExitProcess(fails ? 1 : 0);
    return EXCEPTION_EXECUTE_HANDLER;
}

int entry(void)
{
    printf("x86 seh probe\n");

    DWORD code = 0;
    __try {
        fault_read();
    } __except (code = _exception_code(), EXCEPTION_EXECUTE_HANDLER) {
        code |= 0;
    }
    CHECK("access_violation", code == STATUS_ACCESS_VIOLATION);

    code = 0;
    EXCEPTION_RECORD rec_copy = {0};
    __try {
        divide(5);
    } __except (code = _exception_code(),
                rec_copy = *((EXCEPTION_POINTERS *)_exception_info())->ExceptionRecord, EXCEPTION_EXECUTE_HANDLER) {
    }
    if (code != STATUS_INTEGER_DIVIDE_BY_ZERO || rec_copy.ExceptionCode != code)
        printf("divide_by_zero: code %#lx record %#lx\n", code, rec_copy.ExceptionCode);
    CHECK("divide_by_zero", code == STATUS_INTEGER_DIVIDE_BY_ZERO && rec_copy.ExceptionCode == code);

    DWORD info[3] = {0};
    __try {
        raise_custom(7);
    } __except (info[0] = ((EXCEPTION_POINTERS *)_exception_info())->ExceptionRecord->ExceptionInformation[0],
                info[1] = ((EXCEPTION_POINTERS *)_exception_info())->ExceptionRecord->ExceptionInformation[1],
                info[2] = ((EXCEPTION_POINTERS *)_exception_info())->ExceptionRecord->ExceptionInformation[2],
                _exception_code() == 0xE0001234u) {
    }
    CHECK("raise_exception_args", info[0] == 11 && info[1] == 22 && info[2] == 7);

    /* nested: the inner filter declines, the outer one handles */
    int where = 0;
    filter_calls = 0;
    __try {
        __try {
            raise_custom(1);
            where = 1;
        } __except (count_filter(_exception_code(), EXCEPTION_CONTINUE_SEARCH)) {
            where = 2;
        }
    } __except (count_filter(_exception_code(), EXCEPTION_EXECUTE_HANDLER)) {
        where = 3;
    }
    CHECK("nested_try", where == 3 && filter_calls == 2);

    /* __finally: normal path, then abnormal path */
    int normal_finally = 0, normal_abnormal = -1;
    __try {
        normal_finally = 0;
    } __finally {
        normal_finally = 1;
        normal_abnormal = _abnormal_termination();
    }
    CHECK("finally_normal", normal_finally == 1 && normal_abnormal == 0);
    int handled = 0;
    __try {
        finally_inner();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        handled = 1;
    }
    CHECK("finally_abnormal", handled && finally_ran == 1 && finally_abnormal && !after_fault);

    /* a handled exception leaves fs:[0] consistent: the next one is handled too, many times */
    int many = 0;
    for (int i = 0; i < 200; i++) {
        __try {
            raise_custom(i);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            many++;
        }
    }
    CHECK("repeated_exceptions", many == 200);

    /* vectored handlers: continue execution after RaiseException, and after a fault with the
     * context edited (eip moved past the faulting instruction, eax replaced) */
    PVOID h = AddVectoredExceptionHandler(1, skip_veh);
    RaiseException(0xE0000777u, 0, 0, 0);
    int v = fault_at_5150();
    RemoveVectoredExceptionHandler(h);
    CHECK("vectored_continue", veh_hits == 2 && v == 77);

    /* filter returning CONTINUE_EXECUTION for a software exception */
    int resumed = 0;
    __try {
        RaiseException(0xE0000999u, 0, 0, 0);
        resumed = 1;
    } __except (EXCEPTION_CONTINUE_EXECUTION) {
        resumed = 2;
    }
    CHECK("filter_continue_execution", resumed == 1);

    /* longjmp out of a __try: the registration is unlinked */
    volatile int jumped = 0;
    if (_setjmp3(jbuf, 0) == 0) {
        __try {
            jumped = 1;
            jump_out();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            jumped = 9;
        }
    }
    int after = 0;
    __try {
        raise_custom(0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        after = 1;
    }
    CHECK("longjmp_out_of_try", jumped == 1 && after == 1);

    /* nobody handles this one: the top-level filter reports and exits */
    SetUnhandledExceptionFilter(top);
    fflush(0);
    fault_read();
    printf("FAIL top_level_filter (returned)\n");
    return 1;
}
