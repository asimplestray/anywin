/* Process startup: TEB/PEB emulation through %gs, PE TLS, entry point. */
#include "aw.h"
#include "modules.h"
#if AW_X86
#include <asm/ldt.h>
#else
#include <asm/prctl.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <time.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

int aw_debug;
void (*aw_gui_atexit)(void);

void aw_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[anywin] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

int aw_itrace_on = -1;
__attribute__((constructor)) static void itrace_init(void)
{
    const char *e = getenv("ANYWIN_INPUT_TRACE");
    aw_itrace_on = e && *e && *e != '0';
}
void aw_itrace(const char *fmt, ...)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    char buf[512];
    int n = snprintf(buf, sizeof buf, "[it %ld.%03ld %ld] ", (long)(t.tv_sec % 100000), t.tv_nsec / 1000000,
                     (long)syscall(AW_X86 ? 224 : 186));
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof buf - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    ssize_t w = write(2, buf, (size_t)n); /* one write per line: threads do not interleave */
    (void)w;
}

void aw_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[anywin] fatal: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    _exit(3);
}

/* ---- export table ---------------------------------------------------- */
extern const struct aw_export __start_aw_exports[], __stop_aw_exports[];

void *aw_find_export(const char *module, const char *name)
{
    for (const struct aw_export *e = __start_aw_exports; e < __stop_aw_exports; e++)
        if (!strcmp(e->name, name) && (!module || !strcmp(e->module, module)))
            return e->addr;
    return NULL;
}

/* ---- unimplemented import trap ----------------------------------------- */
static int strict_mode;
uint64_t WINAPI aw_unimplemented_ms(const char *name)
{
    static const char *seen[256];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == name)
            return 0;
    if (nseen < 256)
        seen[nseen++] = name;
    fprintf(stderr, "[anywin] unimplemented function called: %s\n", name);
    if (strict_mode)
        _exit(3);
    return 0;
}
#if AW_X86
/* the relinker's stub loads the name into eax; the stub returns 0 without popping arguments
 * (the relinker emits "ret $n" itself when it knows a stdcall argument size) */
__asm__(".text\n.globl __aw_unimplemented\n__aw_unimplemented:\n"
        "\tpush %eax\n\tcall aw_unimplemented_ms\n\tret\n");
#else
__asm__(".text\n.globl __aw_unimplemented\n__aw_unimplemented:\n"
        "\tmov %rax, %rcx\n\tjmp aw_unimplemented_ms\n");
#endif

/* ---- TEB / PEB --------------------------------------------------------- */
#define TEB_SIZE 0x2000
struct aw_teb {
    uint8_t raw[TEB_SIZE];
};
#define TEB_FIELD(teb, off, type) (*(type *)((teb)->raw + (off)))

static uint8_t peb[0x1000] __attribute__((aligned(4096))); /* the Windows 10 PEB is 0x7c8 bytes */
static uint8_t proc_params[0x400] __attribute__((aligned(16)));

aw_teb *aw_teb_current(void)
{
    aw_teb *t;
    __asm__ volatile("mov %%" AW_TEB_SEG ":" AW_STR(AW_TEB_SELF) ", %0" : "=r"(t));
    return t;
}

#if AW_X86
/* x86: %fs selects the TEB as on Windows (glibc keeps its own thread pointer in %gs). One GDT TLS
 * entry is allocated by the first thread; every thread then points that entry at its own TEB
 * (the kernel keeps TLS descriptors per thread) and loads the same selector. */
static int teb_gdt_entry = -1;
static void set_gs(void *p)
{
    struct user_desc d;
    memset(&d, 0, sizeof d);
    d.entry_number = (unsigned)teb_gdt_entry;
    d.base_addr = (unsigned)(uintptr_t)p;
    d.limit = 1; /* two pages */
    d.seg_32bit = 1;
    d.limit_in_pages = 1;
    d.useable = 1;
    if (syscall(SYS_set_thread_area, &d))
        aw_fatal("set_thread_area for the TEB failed");
    teb_gdt_entry = (int)d.entry_number;
    unsigned short sel = (unsigned short)(d.entry_number << 3 | 3);
    __asm__ volatile("movw %0, %%fs" : : "r"(sel) : "memory");
}
#else
static void set_gs(void *p)
{
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, p))
        aw_fatal("arch_prctl(ARCH_SET_GS) failed");
}
#endif

/* The thread id is asked for on hot paths (every wait, critical section, GetCurrentThreadId):
 * cache it per thread instead of a gettid system call each time. A forked child gets a new id. */
static __thread DWORD cached_tid;
static void tid_after_fork(void) { cached_tid = 0; }
__attribute__((constructor)) static void tid_init(void) { pthread_atfork(NULL, NULL, tid_after_fork); }
DWORD aw_current_tid(void)
{
    DWORD t = cached_tid;
    if (__builtin_expect(!t, 0))
        cached_tid = t = (DWORD)syscall(SYS_gettid);
    return t;
}

aw_teb *aw_teb_create(void *stack_base, size_t stack_size)
{
    aw_teb *t = aligned_alloc(4096, sizeof(aw_teb));
    memset(t, 0, sizeof *t);
    TEB_FIELD(t, AW_TEB_EXCEPTIONLIST, void *) = (void *)-1;
    TEB_FIELD(t, AW_TEB_STACKBASE, void *) = stack_base;
    TEB_FIELD(t, AW_TEB_STACKLIMIT, void *) = (uint8_t *)stack_base - stack_size;
    TEB_FIELD(t, AW_TEB_SELF, void *) = t;
    TEB_FIELD(t, AW_TEB_PID, ULONG_PTR) = (ULONG_PTR)getpid();
    TEB_FIELD(t, AW_TEB_TID, ULONG_PTR) = aw_current_tid();
    void **tlsarr = calloc(AW_TLS_SLOTS, sizeof(void *));
    aw_modules_tls_thread_init(tlsarr); /* one block per module with TLS (modules.c) */
    TEB_FIELD(t, AW_TEB_TLSPTR, void **) = tlsarr; /* ThreadLocalStoragePointer */
    TEB_FIELD(t, AW_TEB_PEB, void *) = peb;
    set_gs(t);
    return t;
}

void aw_set_last_error(DWORD e) { TEB_FIELD(aw_teb_current(), AW_TEB_LASTERROR, DWORD) = e; }
DWORD aw_get_last_error(void) { return TEB_FIELD(aw_teb_current(), AW_TEB_LASTERROR, DWORD); }

void **aw_teb_tls_array(void) { return TEB_FIELD(aw_teb_current(), AW_TEB_TLSPTR, void **); }
void **aw_teb_tls_slots(void) { return (void **)(aw_teb_current()->raw + AW_TEB_TLSSLOTS); }
void **aw_teb_tls_expansion(void) { return &TEB_FIELD(aw_teb_current(), AW_TEB_TLSEXPANSION, void *); }

/* ---- crash reporting ------------------------------------------------------ */
/* Report a fault that no exception handler resumed (called by seh.c before the process exits). */
void aw_crash_report(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
#if AW_X86
    uint32_t rip = uc->uc_mcontext.gregs[REG_EIP];
    int mi = aw_mod_find_addr(rip);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    char where[320] = " in runtime";
    if (m)
        snprintf(where, sizeof where, mi == 0 ? " in PE image" : " in PE image of %s", m->name);
    fprintf(stderr, "[anywin] %s at address %p (eip=%#x%s, rva=%#lx)\n", strsignal(sig), si->si_addr, rip, where,
            m ? (unsigned long)(rip - m->base) : 0UL);
    fprintf(stderr, "[anywin] eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x esp=%x ebp=%x\n",
            uc->uc_mcontext.gregs[REG_EAX], uc->uc_mcontext.gregs[REG_EBX], uc->uc_mcontext.gregs[REG_ECX],
            uc->uc_mcontext.gregs[REG_EDX], uc->uc_mcontext.gregs[REG_ESI], uc->uc_mcontext.gregs[REG_EDI],
            uc->uc_mcontext.gregs[REG_ESP], uc->uc_mcontext.gregs[REG_EBP]);
#else
    uint64_t rip = uc->uc_mcontext.gregs[REG_RIP];
    int mi = aw_mod_find_addr(rip);
    const aw_module *m = mi >= 0 ? aw_mod_get(mi) : NULL;
    char where[320] = " in runtime";
    if (m)
        snprintf(where, sizeof where, mi == 0 ? " in PE image" : " in PE image of %s", m->name);
    fprintf(stderr, "[anywin] %s at address %p (rip=%#lx%s, rva=%#lx)\n", strsignal(sig), si->si_addr, rip, where,
            m ? (unsigned long)(rip - m->base) : 0UL);
    fprintf(stderr, "[anywin] rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rsp=%llx rbp=%llx\n",
            uc->uc_mcontext.gregs[REG_RAX], uc->uc_mcontext.gregs[REG_RBX], uc->uc_mcontext.gregs[REG_RCX],
            uc->uc_mcontext.gregs[REG_RDX], uc->uc_mcontext.gregs[REG_RSI], uc->uc_mcontext.gregs[REG_RDI],
            uc->uc_mcontext.gregs[REG_RSP], uc->uc_mcontext.gregs[REG_RBP]);
#endif
    extern void aw_seh_print_backtrace(void *uc);
    aw_seh_print_backtrace(uc_);
}

extern void aw_kernel32_init(int argc, char **argv, char **envp);
extern void aw_seh_init(void);
extern void aw_msvcrt_init(void);

/* AW_PROCESS_INIT entries (aw.h); this empty one keeps the section in every program */
static const aw_init_fn aw_inits_anchor __attribute__((used, section("aw_inits"))) = NULL;
extern const aw_init_fn __start_aw_inits[], __stop_aw_inits[];

static void run_program(void *unused);

int main(int argc, char **argv, char **envp)
{
    const char *d = getenv("ANYWIN_DEBUG");
    aw_debug = d && *d && *d != '0';
    d = getenv("ANYWIN_STRICT");
    strict_mode = d && *d && *d != '0';

    pthread_attr_t attr;
    void *stackaddr = NULL;
    size_t stacksize = 8 << 20;
    if (!pthread_getattr_np(pthread_self(), &attr)) {
        pthread_attr_getstack(&attr, &stackaddr, &stacksize);
        pthread_attr_destroy(&attr);
    }
    /* PEB */
    *(void **)(peb + AW_PEB_IMAGEBASE) = __aw_image_base;
    *(void **)(peb + AW_PEB_PARAMS) = proc_params;
    *(uint32_t *)(peb + AW_PEB_OSMAJOR) = 10;        /* OSMajorVersion */
    *(uint32_t *)(peb + AW_PEB_OSMAJOR + 4) = 0;     /* OSMinorVersion */
    *(uint16_t *)(peb + AW_PEB_OSMAJOR + 8) = 19045; /* OSBuildNumber */
    *(uint32_t *)(peb + AW_PEB_OSMAJOR + 12) = 2;    /* VER_PLATFORM_WIN32_NT */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);       /* as GetSystemInfo reports it */
    *(uint32_t *)(peb + AW_PEB_NPROCS) = (uint32_t)(ncpu < 1 ? 1 : ncpu > 8 * (long)sizeof(void *) ? 8 * (long)sizeof(void *) : ncpu);

    aw_kusd_init();     /* KUSER_SHARED_DATA at 0x7ffe0000 (filled on first read) */
    aw_modules_init();  /* module table: TLS indices (before the main thread's TEB) */
    aw_teb_create((uint8_t *)stackaddr + stacksize, stacksize);
    aw_kernel32_init(argc, argv, envp);
    *(void **)(peb + AW_PEB_LDR) = aw_ldr_init(); /* PEB.Ldr: module lists, before any DllMain */
    aw_msvcrt_init();
    aw_seh_init();
    for (const aw_init_fn *f = __start_aw_inits; f < __stop_aw_inits; f++)
        if (*f)
            (*f)();

    /* fault handlers: aw_seh_init() (seh.c) owns SIGSEGV/SIGBUS/SIGILL/SIGFPE */
    signal(SIGPIPE, SIG_IGN);

    /* the rest runs on a Win32 stack sized by the PE header (k32_stack.c) */
    extern void aw_stack_main(void (*fn)(void *), void *arg);
    aw_stack_main(run_program, NULL);
    return 0;
}

/* DllMains and the entry point, on the main thread's Win32 stack */
static void run_program(void *unused)
{
    (void)unused;
    aw_modules_attach_static(); /* static DLLs (DllMain), then the exe's TLS callbacks */
    TRACE("calling entry point %#lx", (unsigned long)__aw_image_entry);
#if AW_X86
    /* the x86 entry point may be cdecl without arguments (mainCRTStartup) or take the PEB as a
     * stdcall argument: esp is kept in a callee-saved register across the call */
    int ret;
    __asm__ volatile("mov %%esp, %%ebx\n\t"
                     "and $-16, %%esp\n\t"
                     "sub $12, %%esp\n\t"
                     "push %2\n\t"
                     "call *%1\n\t"
                     "mov %%ebx, %%esp"
                     : "=a"(ret)
                     : "r"((uintptr_t)__aw_image_entry), "r"(peb)
                     : "ebx", "ecx", "edx", "memory", "cc");
#else
    int ret = ((int(AWCALL *)(void *))(uintptr_t)__aw_image_entry)(peb);
#endif
    extern void WINAPI __aw_kernel32_ExitProcess(UINT);
    __aw_kernel32_ExitProcess(ret);
}
