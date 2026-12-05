/* kernel32: system information and small process-wide services: versions, processor counts,
 * error mode, time adjustment, stack capture, write-buffer flush, string copies that tolerate bad
 * pointers, DLL search directories (bookkeeping), process snapshots (Pss*), computer name. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#define ERR_INVALID_PARAMETER 87
#define ERR_MORE_DATA 234
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_NOT_SUPPORTED 50

void WINAPI __aw_kernel32_GetSystemInfo(void *si);
BOOL WINAPI __aw_kernel32_VerifyVersionInfoW(void *vi, DWORD types, ULONGLONG mask);
extern DWORD aw_error_mode;

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static void *failp(DWORD e)
{
    aw_set_last_error(e);
    return NULL;
}

API(kernel32, void, GetNativeSystemInfo, (void *si)) { __aw_kernel32_GetSystemInfo(si); }

API(kernel32, DWORD, GetActiveProcessorCount, (WORD group))
{
    if (group != 0 && group != 0xffff)
        return fail(ERR_INVALID_PARAMETER);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 1 : n > 64 ? 64 : (DWORD)n;
}

API(kernel32, DWORD, GetVersion, (void)) { return 10u | (0u << 8) | (19045u << 16); }

API(kernel32, UINT, GetErrorMode, (void)) { return __atomic_load_n(&aw_error_mode, __ATOMIC_RELAXED); }

/* The thread's own error mode (Windows 7+): SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX and
 * SEM_NOOPENFILEERRORBOX. No error box is ever shown here, so it is only kept and returned. */
static __thread DWORD thread_error_mode;

API(kernel32, DWORD, GetThreadErrorMode, (void)) { return thread_error_mode; }

API(kernel32, BOOL, SetThreadErrorMode, (DWORD mode, DWORD *old))
{
    if (mode & ~(DWORD)(0x0001 | 0x0002 | 0x8000))
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (old)
        *old = thread_error_mode;
    thread_error_mode = mode;
    return TRUE;
}

/* OSVERSIONINFOEXA keeps szCSDVersion as 128 bytes, the W form as 256 bytes: copy the fields over */
/* RtlVerifyVersionInfo is the ntdll form of VerifyVersionInfoW: NTSTATUS, no last error. */
API(ntdll, LONG, RtlVerifyVersionInfo, (void *vi, DWORD types, ULONGLONG mask))
{
    DWORD saved = aw_get_last_error();
    if (!vi) {
        aw_set_last_error(saved);
        return (LONG)0xC000000D; /* STATUS_INVALID_PARAMETER */
    }
    BOOL ok = __aw_kernel32_VerifyVersionInfoW(vi, types, mask);
    LONG st = ok ? 0 : aw_get_last_error() == 1150 ? (LONG)0xC0000059 /* STATUS_REVISION_MISMATCH, ERROR_OLD_WIN_VERSION */
                                                 : (LONG)0xC000000D;
    aw_set_last_error(saved);
    return st;
}

API(kernel32, BOOL, VerifyVersionInfoA, (void *vi, DWORD types, ULONGLONG mask))
{
    const uint8_t *a = vi;
    if (!a || *(const DWORD *)a < 148)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    uint8_t w[284];
    memset(w, 0, sizeof w);
    *(DWORD *)w = 284;
    memcpy(w + 4, a + 4, 16);
    if (*(const DWORD *)a >= 156) {
        memcpy(w + 276, a + 148, 4); /* service pack major/minor */
        memcpy(w + 280, a + 152, 3); /* suite mask, product type */
    }
    return __aw_kernel32_VerifyVersionInfoW(w, types, mask);
}

/* ntdll!RtlVerifyVersionInfo: the same test with an NTSTATUS result instead of the Win32 error. */

API(kernel32, BOOL, GetSystemTimeAdjustment, (DWORD *adj, DWORD *inc, BOOL *disabled))
{
    if (!adj || !inc || !disabled)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *adj = *inc = 156250; /* 15.625 ms tick in 100 ns units; no adjustment in effect */
    *disabled = TRUE;
    return TRUE;
}

/* The runtime does not unwind through frames for a backtrace: it reports no frames. */
API(kernel32, USHORT, RtlCaptureStackBackTrace, (DWORD skip, DWORD count, void **frames, DWORD *hash))
{
    (void)skip;
    (void)count;
    (void)frames;
    if (hash)
        *hash = 0;
    return 0;
}

API(kernel32, void, FlushProcessWriteBuffers, (void))
{
    static int registered;
    if (!registered) {
        syscall(SYS_membarrier, 16 /* REGISTER_PRIVATE_EXPEDITED */, 0, 0);
        registered = 1;
    }
    if (syscall(SYS_membarrier, 8 /* PRIVATE_EXPEDITED */, 0, 0) != 0)
        __sync_synchronize();
}

/* ---- lstrcpy: the Windows versions return NULL instead of faulting ---- */
API(kernel32, char *, lstrcpyA, (char *dst, const char *src))
{
    if (!dst || !src)
        return NULL;
    char *d = dst;
    while ((*d++ = *src++))
        ;
    return dst;
}

API(kernel32, char *, lstrcpynA, (char *dst, const char *src, int n))
{
    if (!dst || !src || n <= 0)
        return NULL;
    char *d = dst;
    while (--n > 0 && (*d = *src++))
        d++;
    *d = 0;
    return dst;
}

/* ---- DLL search directories: bookkeeping only (LoadLibrary decides how to search) ---- */
static pthread_mutex_t dir_lock = PTHREAD_MUTEX_INITIALIZER;
static char *set_dir;
static struct dlldir {
    struct dlldir *next;
    char *path;
} *dlldirs;

/* SetDllDirectory path as a UNIX path, malloc'd; NULL when none is set */
char *aw_dll_directory_unix(void)
{
    pthread_mutex_lock(&dir_lock);
    char *r = set_dir ? strdup(set_dir) : NULL;
    pthread_mutex_unlock(&dir_lock);
    return r;
}

API(kernel32, BOOL, SetDllDirectoryW, (const WCHAR *path))
{
    char *u = path && *path ? aw_unix_pathW(path) : NULL;
    pthread_mutex_lock(&dir_lock);
    free(set_dir);
    set_dir = u;
    pthread_mutex_unlock(&dir_lock);
    return TRUE;
}

/* SetDefaultDllDirectories: the LOAD_LIBRARY_SEARCH_* directories LoadLibrary searches when the call
 * gives none. LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR (0x100) only has a meaning for one LoadLibraryEx call and
 * is refused here, as are 0 and unknown bits: ERROR_INVALID_PARAMETER. The modules a program can load
 * are the ones linked into it, found by name, so the value is kept but changes no lookup. */
#define LOAD_LIBRARY_SEARCH_APPLICATION_DIR 0x00000200u
#define LOAD_LIBRARY_SEARCH_USER_DIRS 0x00000400u
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000u
static DWORD default_dll_search;

API(kernel32, BOOL, SetDefaultDllDirectories, (DWORD flags))
{
    const DWORD valid = LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_USER_DIRS |
                        LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    if (!flags || (flags & ~valid)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    __atomic_store_n(&default_dll_search, flags, __ATOMIC_RELAXED);
    return TRUE;
}

API(kernel32, void *, AddDllDirectory, (const WCHAR *path))
{
    if (!path || !*path)
        return failp(ERR_INVALID_PARAMETER);
    struct dlldir *d = calloc(1, sizeof *d);
    if (!d)
        return failp(8);
    d->path = aw_unix_pathW(path);
    pthread_mutex_lock(&dir_lock);
    d->next = dlldirs;
    dlldirs = d;
    pthread_mutex_unlock(&dir_lock);
    return d;
}

API(kernel32, BOOL, RemoveDllDirectory, (void *cookie))
{
    BOOL ok = FALSE;
    pthread_mutex_lock(&dir_lock);
    for (struct dlldir **p = &dlldirs; *p; p = &(*p)->next)
        if (*p == cookie) {
            struct dlldir *d = *p;
            *p = d->next;
            free(d->path);
            free(d);
            ok = TRUE;
            break;
        }
    pthread_mutex_unlock(&dir_lock);
    if (!ok)
        aw_set_last_error(ERR_INVALID_PARAMETER);
    return ok;
}

/* ---- process snapshots: a snapshot is a small record; it describes the live process ---- */
struct pss_snap {
    DWORD pid;
};

API(kernel32, DWORD, PssCaptureSnapshot, (HANDLE proc, DWORD flags, DWORD ctxflags, void **snap))
{
    (void)flags;
    (void)ctxflags;
    if (!snap)
        return ERR_INVALID_PARAMETER;
    DWORD pid = (DWORD)getpid();
    if (proc != (HANDLE)(intptr_t)-1 && !aw_handle_get(proc, H_PROCESS))
        return 6; /* ERROR_INVALID_HANDLE */
    struct pss_snap *s = calloc(1, sizeof *s);
    if (!s)
        return 8;
    s->pid = pid;
    *snap = s;
    return 0;
}

/* PSS_PROCESS_INFORMATION (class 0), PSS_VA_CLONE_INFORMATION (1), PSS_PERFORMANCE_COUNTERS (7) */
API(kernel32, DWORD, PssQuerySnapshot, (void *snap, DWORD cls, void *buf, DWORD size))
{
    struct pss_snap *s = snap;
    if (!s || !buf)
        return ERR_INVALID_PARAMETER;
    switch (cls) {
    case 0: {
        if (size < 128)
            return ERR_INSUFFICIENT_BUFFER;
        uint8_t *p = buf;
        memset(p, 0, 128);
        *(DWORD *)(p + 0) = 259; /* ExitStatus: STILL_ACTIVE */
        /* PROCESS_BASIC_INFORMATION: pointer-sized fields after ExitStatus */
        const size_t P = sizeof(void *);
        *(void **)(p + P) = aw_teb_current() ? *(void **)((uint8_t *)aw_teb_current() + AW_TEB_PEB) : NULL;
        *(ULONG_PTR *)(p + 2 * P) = 1; /* AffinityMask */
        *(LONG *)(p + 3 * P) = 8;      /* BasePriority */
        *(ULONG_PTR *)(p + 4 * P) = s->pid;
        *(ULONG_PTR *)(p + 5 * P) = (ULONG_PTR)getppid();
        return 0;
    }
    case 1:
        if (size < sizeof(void *))
            return ERR_INSUFFICIENT_BUFFER;
        *(void **)buf = NULL;
        return 0;
    case 7:
        if (size < 80)
            return ERR_INSUFFICIENT_BUFFER;
        memset(buf, 0, 80);
        return 0;
    default:
        return ERR_INVALID_PARAMETER;
    }
}

API(kernel32, DWORD, PssFreeSnapshot, (HANDLE proc, void *snap))
{
    (void)proc;
    if (!snap)
        return ERR_INVALID_PARAMETER;
    free(snap);
    return 0;
}

/* ---- computer name ---- */
API(kernel32, BOOL, GetComputerNameExW, (DWORD type, WCHAR *buf, DWORD *size))
{
    if (!size || type > 7)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char host[256] = "localhost";
    gethostname(host, sizeof host - 1);
    host[sizeof host - 1] = 0;
    char out[512];
    char *dot = strchr(host, '.');
    switch (type) {
    case 0: /* ComputerNameNetBIOS */
    case 4: /* PhysicalNetBIOS */
        if (dot)
            *dot = 0;
        host[15] = 0;
        for (char *p = host; *p; p++)
            *p = (char)toupper((unsigned char)*p);
        snprintf(out, sizeof out, "%s", host);
        break;
    case 1: /* DnsHostname */
    case 5:
        if (dot)
            *dot = 0;
        snprintf(out, sizeof out, "%s", host);
        break;
    case 2: /* DnsDomain */
    case 6:
        snprintf(out, sizeof out, "%s", dot ? dot + 1 : "");
        break;
    default: /* DnsFullyQualified */
        snprintf(out, sizeof out, "%s", host);
        break;
    }
    WCHAR *w = aw_u2w(out, -1);
    if (!w)
        return fail(8), FALSE;
    DWORD n = (DWORD)aw_wcslen(w);
    BOOL ok = TRUE;
    if (!buf || *size <= n) {
        *size = n + 1;
        aw_set_last_error(ERR_MORE_DATA);
        ok = FALSE;
    } else {
        memcpy(buf, w, (n + 1) * sizeof(WCHAR));
        *size = n;
    }
    free(w);
    return ok;
}

/* GetComputerNameW is the NetBIOS form of GetComputerNameEx */
API(kernel32, BOOL, GetComputerNameW, (WCHAR *buf, DWORD *size))
{
    return __aw_kernel32_GetComputerNameExW(0 /* ComputerNameNetBIOS */, buf, size);
}
