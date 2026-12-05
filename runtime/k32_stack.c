/* kernel32: Win32 thread stacks.
 *
 * Every Win32 thread (the main thread, CreateThread, _beginthreadex and the runtime's own service
 * threads, which call back into the program) runs on a stack laid out as Windows lays it out: one
 * reservation of the thread's reserve size, aligned to 64 KiB, whose top commit-size pages are
 * committed with a PAGE_GUARD page below them. The TEB names it: StackBase is the top,
 * StackLimit the lowest committed page, DeallocationStack the reservation's base. The reservation
 * is a VirtualAlloc allocation (k32_mem.c), so VirtualQuery reports the reserved, guard and
 * committed pages with the reservation as AllocationBase, and VirtualProtect works on stack pages.
 *
 * Sizes follow the program's PE header (SizeOfStackReserve, SizeOfStackCommit) and CreateThread's
 * dwStackSize: a commit size, or the reserve with STACK_SIZE_PARAM_IS_A_RESERVATION; a commit at or
 * above the reserve makes the reserve the commit rounded up to 1 MiB.
 *
 * Growth is the kernel's job on Windows and the fault handler's here (aw_stack_fault, called by
 * seh.c / seh_x86.c before any exception is dispatched): a touch of the guard page commits it, the
 * page below becomes the new guard, StackLimit moves down, and the program sees no exception. When
 * no room is left for a new guard above the reservation's lowest page (plus the thread's
 * SetThreadStackGuarantee bytes), the guard page is committed and STATUS_STACK_OVERFLOW is raised;
 * after that the stack has no guard until _resetstkoflw puts one back. Program code (the PE images
 * and memory it allocated, such as generated code) that touches reserved pages below the guard gets
 * an access violation, as on Windows.
 *
 * The runtime's own code is compiled for Linux and does not probe its frames page by page, and the
 * host libraries of the dynamic exceptions (GPU drivers) can need more stack than a Windows program
 * reserves. For that code a touch anywhere below StackLimit commits down to the page touched, and a
 * host headroom below the reservation takes what
 * no longer fits (address space only, not a VirtualAlloc allocation, so the program cannot commit
 * into it): a deep host call near the reservation's end does not overflow, and the x86
 * dispatcher, which runs on the faulting stack, has room to raise STATUS_STACK_OVERFLOW.
 */
#include "aw.h"
#include "modules.h"
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define PG ((uintptr_t)4096)
#define GRAN ((uintptr_t)0x10000)
#define MIB ((uintptr_t)1 << 20)
#define PAGE_READWRITE 0x04u
#define PAGE_GUARD 0x100u
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x10000u
#define ERROR_INVALID_PARAMETER 87
#if AW_X86
#define HOST_EXTRA (2 * MIB) /* address space is scarce: the old 8 MiB pthread stacks were larger */
#else
#define HOST_EXTRA (8 * MIB)
#endif
#define ALT_SIZE AW_SIGSTACK_SIZE /* the signal stack: fault dispatch runs there (aw.h) */

struct aw_stack {
    uintptr_t lo;      /* host headroom: [lo, dealloc) */
    uintptr_t dealloc; /* the reservation: [dealloc, base) */
    uintptr_t base;
    size_t commit;
    uint16_t *pg;  /* page states of the reservation (k32_mem.c), written without its lock */
    uint16_t *pgh; /* page states of the headroom (kept here only: VirtualAlloc cannot commit there) */
    void *alt;     /* signal stack this thread got from aw_stack_enter, or NULL */
    int overflowed; /* STATUS_STACK_OVERFLOW raised, no guard since */
};

uint16_t *aw_vmem_register(uintptr_t base, size_t npages, DWORD alloc_prot); /* k32_mem.c */
void aw_vmem_unregister(uintptr_t base);
int aw_vmem_contains(uintptr_t addr);

static __thread struct aw_stack *cur; /* the stack this thread was given */
static pthread_key_t stack_key;
static pthread_once_t stack_once = PTHREAD_ONCE_INIT;

static inline uint8_t *teb(void) { return (uint8_t *)aw_teb_current(); }
#define TEB_PTR(off) (*(uintptr_t *)(teb() + (off)))

static uintptr_t round_up(uintptr_t v, uintptr_t a) { return (v + a - 1) & ~(a - 1); }

/* the program's SizeOfStackReserve / SizeOfStackCommit (the main module's optional header) */
static void header_sizes(uintptr_t *reserve, uintptr_t *commit)
{
    const uint8_t *b = (const uint8_t *)__aw_image_base;
    uint32_t lfanew;
    memcpy(&lfanew, b + 0x3c, 4);
    const uint8_t *opt = b + lfanew + 24;
#if AW_X86
    uint32_t r, c;
    memcpy(&r, opt + 72, 4);
    memcpy(&c, opt + 76, 4);
#else
    uint64_t r, c;
    memcpy(&r, opt + 72, 8);
    memcpy(&c, opt + 80, 8);
#endif
    *reserve = r ? (uintptr_t)r : MIB;
    *commit = c ? (uintptr_t)c : PG;
}

/* the page state of p (in the reservation or the headroom) */
static uint16_t *state_of(struct aw_stack *s, uintptr_t p)
{
    return p >= s->dealloc ? &s->pg[(p - s->dealloc) / PG] : &s->pgh[(p - s->lo) / PG];
}

static void set_state(struct aw_stack *s, uintptr_t lo, uintptr_t hi, uint16_t st)
{
    for (uintptr_t p = lo; p < hi; p += PG)
        *state_of(s, p) = st;
}

/* commit [lo, hi) read-write; 0 on failure (no memory) */
static int commit_range(struct aw_stack *s, uintptr_t lo, uintptr_t hi)
{
    if (lo >= hi)
        return 1;
    if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE))
        return 0;
    set_state(s, lo, hi, PAGE_READWRITE);
    return 1;
}

/* guard region: one page plus the thread's guarantee (SetThreadStackGuarantee) */
static uintptr_t guard_size(void)
{
    return PG + round_up(*(uint32_t *)(teb() + AW_TEB_GUARANTEE), PG);
}

static void stack_free(struct aw_stack *s)
{
    aw_vmem_unregister(s->dealloc);
    munmap((void *)s->lo, s->base - s->lo);
    free(s->pgh);
    free(s);
}

/* A stack for a new thread; size and flags as CreateThread takes them (0, 0: the PE header's).
 * NULL when there is no memory for it. */
struct aw_stack *aw_stack_create(size_t size, DWORD flags)
{
    uintptr_t reserve, commit;
    header_sizes(&reserve, &commit);
    if (size && (flags & STACK_SIZE_PARAM_IS_A_RESERVATION))
        reserve = size;
    else if (size)
        commit = size;
    commit = round_up(commit, PG);
    if (commit >= reserve)
        reserve = round_up(commit, MIB);
    reserve = round_up(reserve, GRAN);
    if (commit > reserve - 2 * PG) /* room for the guard page and the reservation's lowest page */
        commit = reserve - 2 * PG;

    struct aw_stack *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    uintptr_t total = HOST_EXTRA + reserve;
    uint8_t *m = mmap(NULL, total + GRAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) {
        free(s);
        return NULL;
    }
    s->dealloc = round_up((uintptr_t)m + HOST_EXTRA, GRAN);
    s->lo = s->dealloc - HOST_EXTRA;
    s->base = s->dealloc + reserve;
    s->commit = commit;
    if (s->lo > (uintptr_t)m)
        munmap(m, s->lo - (uintptr_t)m);
    if ((uintptr_t)m + total + GRAN > s->base)
        munmap((void *)s->base, (uintptr_t)m + total + GRAN - s->base);
    s->pg = aw_vmem_register(s->dealloc, reserve / PG, PAGE_READWRITE);
    s->pgh = calloc(HOST_EXTRA / PG, sizeof *s->pgh); /* not an allocation the program can commit into */
    if (!s->pg || !s->pgh || !commit_range(s, s->base - commit, s->base)) {
        if (s->pg)
            aw_vmem_unregister(s->dealloc);
        munmap((void *)s->lo, total);
        free(s->pgh);
        free(s);
        return NULL;
    }
    set_state(s, s->base - commit - PG, s->base - commit, PAGE_READWRITE | PAGE_GUARD);
    return s;
}

void aw_stack_destroy(struct aw_stack *s) { stack_free(s); }

static void stack_release(void *p)
{
    struct aw_stack *s = p;
    if (s->alt) {
        stack_t ss = {.ss_flags = SS_DISABLE};
        sigaltstack(&ss, NULL);
        munmap(s->alt, ALT_SIZE);
    }
    if (cur == s) {
        cur = NULL;
        if (aw_teb_current()) { /* the TEB outlives the stack: name no stack */
            TEB_PTR(AW_TEB_STACKBASE) = 0;
            TEB_PTR(AW_TEB_STACKLIMIT) = 0;
            TEB_PTR(AW_TEB_DEALLOCSTACK) = 0;
        }
    }
    stack_free(s);
}

static void key_init(void) { pthread_key_create(&stack_key, stack_release); }

/* On the new thread, before any Win32 code: the TEB names the stack, the thread gets a signal stack
 * if it has none (a fault on an exhausted stack is handled there), and the stack is freed when the
 * thread ends (ExitThread, TerminateThread's cancellation, or a return). */
void aw_stack_enter(struct aw_stack *s, int owned)
{
    cur = s;
    TEB_PTR(AW_TEB_STACKBASE) = s->base;
    TEB_PTR(AW_TEB_STACKLIMIT) = s->base - s->commit;
    TEB_PTR(AW_TEB_DEALLOCSTACK) = s->dealloc;
    stack_t ss;
    if (!sigaltstack(NULL, &ss) && (ss.ss_flags & SS_DISABLE)) {
        void *alt = mmap(NULL, ALT_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (alt != MAP_FAILED) {
            ss.ss_sp = alt;
            ss.ss_size = ALT_SIZE;
            ss.ss_flags = 0;
            if (sigaltstack(&ss, NULL) == 0)
                s->alt = alt;
            else
                munmap(alt, ALT_SIZE);
        }
    }
    if (owned) {
        pthread_once(&stack_once, key_init);
        pthread_setspecific(stack_key, s);
    }
}

/* fn(arg) on the stack: aw_stack_call(arg, fn, top) switches the stack pointer and back */
void aw_stack_call(void *arg, void (*fn)(void *), uintptr_t top);
#if AW_X86
__asm__(".text\n.globl aw_stack_call\n.type aw_stack_call,@function\naw_stack_call:\n"
        "\t.cfi_startproc\n"
        "\tpush %ebp\n\t.cfi_def_cfa_offset 8\n\t.cfi_offset ebp, -8\n"
        "\tmov %esp, %ebp\n\t.cfi_def_cfa_register ebp\n"
        "\tmov 8(%ebp), %eax\n\tmov 12(%ebp), %ecx\n\tmov 16(%ebp), %esp\n"
        "\tand $-16, %esp\n\tsub $12, %esp\n\tpush %eax\n\tcall *%ecx\n"
        "\tmov %ebp, %esp\n\tpop %ebp\n\t.cfi_def_cfa esp, 4\n\tret\n"
        "\t.cfi_endproc\n.size aw_stack_call, .-aw_stack_call\n");
#else
__asm__(".text\n.globl aw_stack_call\n.type aw_stack_call,@function\naw_stack_call:\n"
        "\t.cfi_startproc\n"
        "\tpush %rbp\n\t.cfi_def_cfa_offset 16\n\t.cfi_offset rbp, -16\n"
        "\tmov %rsp, %rbp\n\t.cfi_def_cfa_register rbp\n"
        "\tmov %rdx, %rsp\n\tand $-16, %rsp\n\tcall *%rsi\n"
        "\tmov %rbp, %rsp\n\tpop %rbp\n\t.cfi_def_cfa rsp, 8\n\tret\n"
        "\t.cfi_endproc\n.size aw_stack_call, .-aw_stack_call\n");
#endif

/* Leaving a thread from its Win32 stack (ExitThread). pthread_exit's forced unwind would have to
 * walk the frames on that stack, and the program's own frames have no DWARF unwind data: the walk
 * reads garbage and the process dies. As on Windows, those frames are dropped instead: back on the
 * host stack, where aw_stack_run started the switch, pthread_exit unwinds host frames only. */
static __thread void *leave_buf[5];
static __thread int leave_set;

void aw_stack_run(struct aw_stack *s, void (*fn)(void *), void *arg)
{
    if (__builtin_setjmp(leave_buf)) {
        leave_set = 0;
        pthread_exit(NULL);
    }
    leave_set = 1;
    aw_stack_call(arg, fn, s->base);
    leave_set = 0;
}

void aw_stack_exit_thread(void)
{
    if (leave_set)
        __builtin_longjmp(leave_buf, 1);
    pthread_exit(NULL);
}

/* The main thread: fn(arg) on a stack sized by the PE header (on the host stack if none can be had) */
void aw_stack_main(void (*fn)(void *), void *arg)
{
    struct aw_stack *s = aw_stack_create(0, 0);
    if (!s) {
        fn(arg);
        return;
    }
    aw_stack_enter(s, 0);
    aw_stack_run(s, fn, arg);
}

/* Fault at addr by the instruction at pc, before exception dispatch:
 *   0  not this thread's stack: dispatch as usual
 *   1  the stack grew: resume
 *   2  raise STATUS_STACK_OVERFLOW
 *   3  raise STATUS_ACCESS_VIOLATION (reserved stack below the guard)
 *   4  a committed page of the stack (an execute fault, a guard page from VirtualProtect): dispatch
 *      as usual, but it is no overflow */
int aw_stack_fault(uintptr_t addr, uintptr_t pc)
{
    struct aw_stack *s = cur;
    if (!s || !aw_teb_current() || TEB_PTR(AW_TEB_DEALLOCSTACK) != s->dealloc) /* a fiber's stack runs */
        return 0;
    uintptr_t limit = TEB_PTR(AW_TEB_STACKLIMIT);
    if (addr < s->lo || addr >= s->base || limit > s->base)
        return 0;
    if (addr >= limit)
        return 4; /* a committed page (a guard set by VirtualProtect is a plain guard page) */
    uintptr_t p = addr & ~(PG - 1), g = guard_size(), floor = s->dealloc + PG;
    int program = aw_mod_find_addr(pc) >= 0 || aw_vmem_contains(pc) == 1;
    if (!program) { /* runtime or host code: commit down to the page touched */
        if (!commit_range(s, p, limit))
            return 0;
        if (p >= floor + g && !s->overflowed) /* a new guard below, as if the guard had been touched */
            set_state(s, p - g, p, PAGE_READWRITE | PAGE_GUARD);
        TEB_PTR(AW_TEB_STACKLIMIT) = p > s->dealloc ? p : s->dealloc;
        return 1;
    }
    if (p < floor) { /* the reservation's last page or below: the overflow is reported once */
        if (s->overflowed)
            return 3;
        s->overflowed = 1;
        return 2;
    }
    /* below the guard region: reserved memory (when runtime code took the guard, any page is the
     * guard's) */
    int guarded = limit - PG >= s->lo && (*state_of(s, limit - PG) & PAGE_GUARD);
    if (s->overflowed || (guarded && p < limit - g))
        return 3;
    /* the guard region: commit it down to p */
    if (!commit_range(s, p, limit))
        return 0;
    TEB_PTR(AW_TEB_STACKLIMIT) = p;
    if (p - g >= floor) {
        set_state(s, p - g, p, PAGE_READWRITE | PAGE_GUARD);
        return 1;
    }
    s->overflowed = 1;
    return 2;
}

/* ---- API ------------------------------------------------------------------------------------- */
API(kernel32, BOOL, SetThreadStackGuarantee, (ULONG * size))
{
    if (!size) {
        aw_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    uint32_t *g = (uint32_t *)(teb() + AW_TEB_GUARANTEE);
    ULONG prev = *g, want = (ULONG)round_up(*size, PG);
    if (!AW_X86 && want && want < 2 * PG)
        want = 2 * PG; /* at least two pages on x64 */
    *size = prev;
    uintptr_t base = TEB_PTR(AW_TEB_STACKBASE), dealloc = TEB_PTR(AW_TEB_DEALLOCSTACK);
    if (dealloc && want >= base - dealloc) {
        aw_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (want > prev)
        *g = want;
    return TRUE;
}

API(kernel32, void, GetCurrentThreadStackLimits, (ULONG_PTR * low, ULONG_PTR * high))
{
    uintptr_t dealloc = TEB_PTR(AW_TEB_DEALLOCSTACK);
    *low = dealloc ? dealloc : TEB_PTR(AW_TEB_STACKLIMIT);
    *high = TEB_PTR(AW_TEB_STACKBASE);
}

/* After a caught STATUS_STACK_OVERFLOW: decommit the pages below the caller and put a guard back.
 * Nonzero on success. */
API(msvcrt, int, _resetstkoflw, (void))
{
    struct aw_stack *s = cur;
    if (!s || TEB_PTR(AW_TEB_DEALLOCSTACK) != s->dealloc)
        return 0;
    if (!s->overflowed)
        return 1; /* the guard is still there */
    volatile char here;
    uintptr_t nl = (uintptr_t)&here & ~(PG - 1), g = guard_size();
    if (nl < s->dealloc + PG + g)
        return 0;
    uintptr_t lo = s->lo; /* the headroom too: runtime code may have committed some of it */
    if (mmap((void *)lo, nl - g - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) ==
            MAP_FAILED ||
        mprotect((void *)(nl - g), g, PROT_NONE))
        return 0;
    set_state(s, lo, nl - g, 0);
    set_state(s, nl - g, nl, PAGE_READWRITE | PAGE_GUARD);
    TEB_PTR(AW_TEB_STACKLIMIT) = nl;
    s->overflowed = 0;
    return 1;
}
