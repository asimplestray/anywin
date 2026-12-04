/* Process startup: TEB/PEB emulation through %gs, PE TLS, entry point. */
#include "aw.h"
#include "modules.h"
#include <asm/prctl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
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
__asm__(".text\n.globl __aw_unimplemented\n__aw_unimplemented:\n"
        "\tmov %rax, %rcx\n\tjmp aw_unimplemented_ms\n");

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
    __asm__ volatile("mov %%gs:0x30, %0" : "=r"(t));
    return t;
}

static void set_gs(void *p)
{
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, p))
        aw_fatal("arch_prctl(ARCH_SET_GS) failed");
}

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
    TEB_FIELD(t, 0x00, void *) = (void *)-1;                       /* ExceptionList */
    TEB_FIELD(t, 0x08, void *) = stack_base;                        /* StackBase */
    TEB_FIELD(t, 0x10, void *) = (uint8_t *)stack_base - stack_size; /* StackLimit */
    TEB_FIELD(t, 0x30, void *) = t;                                 /* Self */
    TEB_FIELD(t, 0x40, uint64_t) = (uint64_t)getpid();
    TEB_FIELD(t, 0x48, uint64_t) = aw_current_tid();
    void **tlsarr = calloc(AW_TLS_SLOTS, sizeof(void *));
    aw_modules_tls_thread_init(tlsarr); /* one block per module with TLS (modules.c) */
    TEB_FIELD(t, 0x58, void **) = tlsarr; /* ThreadLocalStoragePointer */
    TEB_FIELD(t, 0x60, void *) = peb;     /* PEB */
    set_gs(t);
    return t;
}

void aw_set_last_error(DWORD e) { TEB_FIELD(aw_teb_current(), 0x68, DWORD) = e; }
DWORD aw_get_last_error(void) { return TEB_FIELD(aw_teb_current(), 0x68, DWORD); }

void **aw_teb_tls_array(void) { return TEB_FIELD(aw_teb_current(), 0x58, void **); }
void **aw_teb_tls_slots(void) { return (void **)(aw_teb_current()->raw + 0x1480); }
void **aw_teb_tls_expansion(void) { return &TEB_FIELD(aw_teb_current(), 0x1780, void *); }

/* ---- crash reporting ------------------------------------------------------ */
/* Report a fault that no exception handler resumed (called by seh.c before the process exits). */
void aw_crash_report(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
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
    extern void aw_seh_print_backtrace(void *uc);
    aw_seh_print_backtrace(uc_);
}

extern void aw_kernel32_init(int argc, char **argv, char **envp);
extern void aw_seh_init(void);
extern void aw_msvcrt_init(void);

/* AW_PROCESS_INIT entries (aw.h); this empty one keeps the section in every program */
static const aw_init_fn aw_inits_anchor __attribute__((used, section("aw_inits"))) = NULL;
extern const aw_init_fn __start_aw_inits[], __stop_aw_inits[];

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
    *(void **)(peb + 0x10) = __aw_image_base;
    *(void **)(peb + 0x20) = proc_params;
    *(uint32_t *)(peb + 0x118) = 10;    /* OSMajorVersion */
    *(uint32_t *)(peb + 0x11c) = 0;     /* OSMinorVersion */
    *(uint16_t *)(peb + 0x120) = 19045; /* OSBuildNumber */
    *(uint32_t *)(peb + 0x124) = 2;     /* VER_PLATFORM_WIN32_NT */

    aw_kusd_init();     /* KUSER_SHARED_DATA at 0x7ffe0000 (filled on first read) */
    aw_modules_init();  /* module table: TLS indices (before the main thread's TEB) */
    aw_teb_create((uint8_t *)stackaddr + stacksize, stacksize);
    aw_kernel32_init(argc, argv, envp);
    *(void **)(peb + 0x18) = aw_ldr_init(); /* PEB.Ldr: module lists, before any DllMain */
    aw_msvcrt_init();
    aw_seh_init();
    for (const aw_init_fn *f = __start_aw_inits; f < __stop_aw_inits; f++)
        if (*f)
            (*f)();

    /* fault handlers: aw_seh_init() (seh.c) owns SIGSEGV/SIGBUS/SIGILL/SIGFPE */
    signal(SIGPIPE, SIG_IGN);

    aw_modules_attach_static(); /* static DLLs (DllMain), then the exe's TLS callbacks */
    TRACE("calling entry point %#lx", (unsigned long)__aw_image_entry);
    int ret = ((int(AWCALL *)(void *))(uintptr_t)__aw_image_entry)(peb);
    extern void WINAPI __aw_kernel32_ExitProcess(UINT);
    __aw_kernel32_ExitProcess(ret);
    return ret;
}
