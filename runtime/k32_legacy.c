/* kernel32: small legacy and loader-support entry points: HeapSetInformation, SetHandleCount,
 * DelayLoadFailureHook and the x64 stack probe __chkstk. */
#include "aw.h"
#include "k32.h"

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87

enum { HeapCompatibilityInformation = 0, HeapEnableTerminationOnCorruption = 1, HeapOptimizeResources = 3 };

/* The process heap is glibc malloc, which already aborts the process when it detects corruption
 * (what HeapEnableTerminationOnCorruption asks for) and has no low-fragmentation mode to switch
 * (HeapCompatibilityInformation 0, 1 and 2 all describe the same allocator). Those classes are
 * accepted; any other class is not a valid heap information class for this call. */
API(kernel32, BOOL, HeapSetInformation, (HANDLE heap, int cls, void *info, SIZE_T len))
{
    if (!heap && cls != HeapEnableTerminationOnCorruption) { /* NULL: the process-wide form of that class */
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    switch (cls) {
    case HeapCompatibilityInformation:
        if (!info || len < sizeof(ULONG) || *(ULONG *)info > 2)
            break;
        return TRUE;
    case HeapEnableTerminationOnCorruption:
    case HeapOptimizeResources:
        return TRUE;
    }
    aw_set_last_error(ERR_INVALID_PARAMETER);
    return FALSE;
}

/* Obsolete since Windows 95: the handle table has no fixed size; the requested count is returned */
API(kernel32, UINT, SetHandleCount, (UINT n)) { return n; }

/* Called by the delay-load helper when a DLL or function cannot be resolved; returning NULL tells
 * it to raise the usual exception, as the system's default hook does. */
API(kernel32, void *, DelayLoadFailureHook, (const char *dll, const char *proc))
{
    (void)dll;
    (void)proc;
    return NULL;
}

#if AW_X86
/* _chkstk / _alloca_probe (x86): eax = bytes to allocate below the caller's esp. Probes each page
 * down to the new top of stack, moves esp there and returns to the caller (the return address is
 * moved down with it). Only eax and the flags change. */
__asm__(".text\n"
        ".globl __aw_ntdll__chkstk\n"
        ".type __aw_ntdll__chkstk,@function\n"
        "__aw_ntdll__chkstk:\n"
        "\tpush %ecx\n"
        "\tlea 8(%esp), %ecx\n"   /* esp of the caller once the return address is popped */
        "\tsub %eax, %ecx\n"      /* new top of stack */
        "\tsbb %eax, %eax\n"
        "\tnot %eax\n"
        "\tand %eax, %ecx\n"      /* wrapped below 0: 0 */
        "\tmov %esp, %eax\n"
        "\tand $-4096, %eax\n"
        "1:\n"
        "\tcmp %eax, %ecx\n"
        "\tjb 2f\n"
        "\tmov %ecx, %eax\n"
        "\tpop %ecx\n"
        "\txchg %eax, %esp\n"     /* eax = address of the return address */
        "\tmov (%eax), %eax\n"
        "\tjmp *%eax\n"
        "2:\n"
        "\tsub $0x1000, %eax\n"
        "\ttest %eax, (%eax)\n"
        "\tjmp 1b\n"
        ".size __aw_ntdll__chkstk, .-__aw_ntdll__chkstk\n"
        ".globl __aw_ntdll__alloca_probe\n.set __aw_ntdll__alloca_probe, __aw_ntdll__chkstk\n");
extern char __aw_ntdll__chkstk[], __aw_ntdll__alloca_probe[];
AW_EXPORT_ENTRY(ntdll, "_chkstk", __aw_ntdll__chkstk)
AW_EXPORT_ENTRY(ntdll, "_alloca_probe", __aw_ntdll__alloca_probe)
#else
/* __chkstk: probe the stack down to rsp - rax (the frame size the caller is about to allocate)
 * without changing rsp. Preserves every register except r10, r11 and the flags. Pages above the
 * thread's StackLimit (TEB+0x10) are already usable on Linux (the kernel grows the stack on
 * demand), so only an allocation reaching below the limit is touched, page by page. When rsp is
 * not inside the TEB's stack (a signal handler on its alternate stack, or a fiber's stack that
 * has not been switched in), there is nothing to probe. */
__asm__(".text\n"
        ".globl __aw_ntdll___chkstk\n"
        ".type __aw_ntdll___chkstk,@function\n"
        "__aw_ntdll___chkstk:\n"
        "\tsub $0x10, %rsp\n"
        "\tmov %r10, (%rsp)\n"
        "\tmov %r11, 8(%rsp)\n"
        "\tlea 0x18(%rsp), %r10\n" /* rsp as the caller had it */
        "\tmov %r10, %r11\n"
        "\tsub %rax, %r11\n"       /* target: rsp - frame size */
        "\tcmp %gs:0x8, %r10\n"    /* rsp above the stack base: another stack */
        "\tja 2f\n"
        "\tcmp %gs:0x10, %r10\n"   /* rsp below the stack limit: alternate stack */
        "\tjb 2f\n"
        "\tcmp %gs:0x10, %r11\n"   /* target still above the limit: already committed */
        "\tjae 2f\n"
        "\tmov %r11, %r10\n"
        "\tand $-4096, %r10\n"
        "\tmov %gs:0x10, %r11\n"   /* StackLimit: probe from there down to the target */
        "1:\n"
        "\tlea -0x1000(%r11), %r11\n"
        "\tmovb $0, (%r11)\n"
        "\tcmp %r11, %r10\n"
        "\tjb 1b\n"
        "2:\n"
        "\tmov (%rsp), %r10\n"
        "\tmov 8(%rsp), %r11\n"
        "\tadd $0x10, %rsp\n"
        "\tret\n"
        ".size __aw_ntdll___chkstk, .-__aw_ntdll___chkstk\n");
extern char __aw_ntdll___chkstk[];
AW_EXPORT_ENTRY(ntdll, "__chkstk", __aw_ntdll___chkstk)
/* kernel32 forwards __chkstk to ntdll on x64 (DLLs such as dbghelp import it from KERNEL32.dll) */
__asm__(".globl __aw_kernel32___chkstk\n.set __aw_kernel32___chkstk, __aw_ntdll___chkstk\n");
extern char __aw_kernel32___chkstk[];
AW_EXPORT_ENTRY(kernel32, "__chkstk", __aw_kernel32___chkstk)
#endif
