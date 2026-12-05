/* kernel32 K32* process-status functions and their psapi.dll names (EnumProcessModules,
 * GetModuleInformation, GetModuleFileNameEx, GetModuleBaseName, GetProcessMemoryInfo,
 * GetPerformanceInfo). Modules are those of PEB.Ldr; only the calling process can be inspected. */
#include "aw.h"
#include "k32.h"
#include "modules.h"
#include <dirent.h>
#include <errno.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_PARTIAL_COPY 299

extern DWORD WINAPI __aw_kernel32_GetModuleFileNameA(HMODULE h, char *buf, DWORD n);
extern DWORD WINAPI __aw_kernel32_GetModuleFileNameW(HMODULE h, WCHAR *buf, DWORD n);
extern DWORD WINAPI __aw_kernel32_K32GetModuleBaseNameW(HANDLE process, HMODULE h, WCHAR *buf, DWORD n);
extern BOOL WINAPI __aw_kernel32_K32GetProcessMemoryInfo(HANDLE h, void *counters, DWORD cb);
int aw_process_pid(HANDLE h);

/* the current process: its pseudo handle, or a process handle to it */
static int own_process(HANDLE h)
{
    if (h == (HANDLE)(intptr_t)-1)
        return 1;
    int pid = aw_process_pid(h);
    if (pid == (int)getpid())
        return 1;
    aw_set_last_error(pid ? ERR_PARTIAL_COPY : ERR_INVALID_HANDLE);
    return 0;
}

API(kernel32, BOOL, K32EnumProcessModulesEx, (HANDLE process, HMODULE *mods, DWORD cb, DWORD *needed, DWORD filter))
{
    (void)filter; /* LIST_MODULES_*: every module is 64-bit */
    if (!own_process(process))
        return FALSE;
    if (!needed) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    int n = aw_ldr_snapshot(NULL, 0);
    aw_ldr_mod *v = calloc((size_t)(n ? n : 1), sizeof *v);
    if (!v) {
        aw_set_last_error(8);
        return FALSE;
    }
    n = aw_ldr_snapshot(v, n);
    *needed = (DWORD)n * sizeof(HMODULE);
    DWORD fit = cb / sizeof(HMODULE);
    for (DWORD i = 0; i < fit && i < (DWORD)n && mods; i++)
        mods[i] = (HMODULE)v[i].base;
    free(v);
    return TRUE;
}

API(kernel32, BOOL, K32EnumProcessModules, (HANDLE process, HMODULE *mods, DWORD cb, DWORD *needed))
{
    return __aw_kernel32_K32EnumProcessModulesEx(process, mods, cb, needed, 3);
}

/* MODULEINFO: lpBaseOfDll, SizeOfImage (DWORD), EntryPoint */
API(kernel32, BOOL, K32GetModuleInformation, (HANDLE process, HMODULE h, void *info, DWORD cb))
{
    if (!own_process(process))
        return FALSE;
    if (!info || cb < 3 * sizeof(void *)) { /* MODULEINFO: 24 bytes on x64, 12 on x86 */
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    int n = aw_ldr_snapshot(NULL, 0);
    aw_ldr_mod *v = calloc((size_t)(n ? n : 1), sizeof *v);
    if (!v)
        return FALSE;
    n = aw_ldr_snapshot(v, n);
    void *base = h ? (void *)h : (void *)(uintptr_t)aw_mod_get(0)->base;
    BOOL ok = FALSE;
    for (int i = 0; i < n; i++)
        if (v[i].base == base) {
            uint8_t *p = base;
            uint32_t pe = *(uint32_t *)(p + 0x3c);
            uint32_t entry = *(uint32_t *)(p + pe + 24 + 16); /* AddressOfEntryPoint */
            const size_t P = sizeof(void *); /* MODULEINFO: base, size, entry point */
            memset(info, 0, 3 * P);
            *(void **)info = base;
            *(DWORD *)((char *)info + P) = v[i].size;
            *(void **)((char *)info + 2 * P) = entry ? p + entry : NULL;
            ok = TRUE;
            break;
        }
    free(v);
    if (!ok)
        aw_set_last_error(ERR_INVALID_HANDLE);
    return ok;
}

char *aw_process_image_win(HANDLE h, DWORD *err); /* k32_proc.c */

/* PROCESS_NAME_NATIVE (1) gives the \Device\HarddiskVolumeN form of the path, as GetFinalPathNameByHandle
 * does for VOLUME_NAME_NT; flags 0 gives the Win32 path. *size is in characters, without the terminator
 * on success; a buffer that is too small fails with ERROR_INSUFFICIENT_BUFFER. */
API(kernel32, BOOL, QueryFullProcessImageNameW, (HANDLE process, DWORD flags, WCHAR *buf, DWORD *size))
{
    if (!buf || !size || !*size || (flags & ~1u)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD err = ERR_INVALID_HANDLE;
    char *win = aw_process_image_win(process, &err);
    if (!win) {
        aw_set_last_error(err);
        return FALSE;
    }
    char *name = win;
    if (flags & 1) {
        char nt[4400];
        if (win[0] && win[1] == ':')
            snprintf(nt, sizeof nt, "\\Device\\HarddiskVolume%d%s", (win[0] | 32) - 'a' + 1, win + 2);
        else
            snprintf(nt, sizeof nt, "%s", win);
        name = strdup(nt);
        free(win);
        if (!name) {
            aw_set_last_error(8);
            return FALSE;
        }
    }
    WCHAR *w = aw_u2w(name, -1);
    free(name);
    if (!w) {
        aw_set_last_error(8);
        return FALSE;
    }
    size_t n = (size_t)aw_wcslen(w);
    BOOL ok = FALSE;
    if (n + 1 > *size)
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
    else {
        memcpy(buf, w, (n + 1) * sizeof(WCHAR));
        *size = (DWORD)n;
        aw_set_last_error(0);
        ok = TRUE;
    }
    free(w);
    return ok;
}

API(kernel32, DWORD, K32GetModuleFileNameExA, (HANDLE process, HMODULE h, char *buf, DWORD n))
{
    return own_process(process) ? __aw_kernel32_GetModuleFileNameA(h, buf, n) : 0;
}

API(kernel32, DWORD, K32GetModuleFileNameExW, (HANDLE process, HMODULE h, WCHAR *buf, DWORD n))
{
    return own_process(process) ? __aw_kernel32_GetModuleFileNameW(h, buf, n) : 0;
}

API(kernel32, DWORD, K32GetModuleBaseNameA, (HANDLE process, HMODULE h, char *buf, DWORD n))
{
    if (!buf || !n) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    WCHAR w[1024];
    DWORD r = __aw_kernel32_K32GetModuleBaseNameW(process, h, w, 1024);
    if (!r)
        return 0;
    int k = aw_w2u_buf(w, (int)r, buf, (int)n);
    if (k < 0 || (DWORD)k >= n) {
        buf[n - 1] = 0;
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return 0;
    }
    buf[k] = 0;
    return (DWORD)k;
}

/* PERFORMANCE_INFORMATION (104 bytes), sizes in pages */
/* PERFORMANCE_INFORMATION: 104 bytes on x64, 56 on x86 */
typedef struct {
    DWORD cb;
    SIZE_T q[10]; /* CommitTotal .. PageSize */
    DWORD HandleCount, ProcessCount, ThreadCount;
} perf_info;
_Static_assert(sizeof(perf_info) == (AW_X86 ? 56 : 104), "PERFORMANCE_INFORMATION");

API(kernel32, BOOL, K32GetPerformanceInfo, (perf_info *out, DWORD cb))
{
    if (!out || cb < sizeof(perf_info)) {
        aw_set_last_error(cb < sizeof(perf_info) ? 24 /* ERROR_BAD_LENGTH */ : ERR_INVALID_PARAMETER);
        return FALSE;
    }
    struct sysinfo si;
    if (sysinfo(&si) != 0)
        memset(&si, 0, sizeof si);
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE), unit = si.mem_unit ? si.mem_unit : 1;
    uint64_t total = si.totalram * unit / page, avail = si.freeram * unit / page;
    uint64_t swap = si.totalswap * unit / page, swapfree = si.freeswap * unit / page;
    uint64_t cached = 0, kernel = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        unsigned long long kb;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemAvailable: %llu", &kb) == 1)
                avail = kb * 1024 / page;
            else if (sscanf(line, "Cached: %llu", &kb) == 1)
                cached = kb * 1024 / page;
            else if (sscanf(line, "Slab: %llu", &kb) == 1)
                kernel = kb * 1024 / page;
        }
        fclose(f);
    }
    SIZE_T *q = out->q;
    memset(out, 0, sizeof *out);
    out->cb = sizeof *out;
    q[0] = (total - avail) + (swap - swapfree); /* CommitTotal */
    q[1] = total + swap;                        /* CommitLimit */
    q[2] = q[0];                                /* CommitPeak */
    q[3] = total;                               /* PhysicalTotal */
    q[4] = avail;                               /* PhysicalAvailable */
    q[5] = cached;                              /* SystemCache */
    q[6] = kernel;                              /* KernelTotal */
    q[7] = kernel / 2;                          /* KernelPaged */
    q[8] = kernel - kernel / 2;                 /* KernelNonpaged */
    q[9] = page;                                /* PageSize */
    DWORD procs = 0;
    DIR *d = opendir("/proc");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (e->d_name[0] >= '1' && e->d_name[0] <= '9')
                procs++;
        closedir(d);
    }
    out->HandleCount = procs * 64; /* not known, an estimate */
    out->ProcessCount = procs;
    out->ThreadCount = (DWORD)si.procs;
    return TRUE;
}

ALIAS(psapi, EnumProcessModules, __aw_kernel32_K32EnumProcessModules)
ALIAS(psapi, EnumProcessModulesEx, __aw_kernel32_K32EnumProcessModulesEx)
ALIAS(psapi, GetModuleInformation, __aw_kernel32_K32GetModuleInformation)
ALIAS(psapi, GetModuleFileNameExA, __aw_kernel32_K32GetModuleFileNameExA)
ALIAS(psapi, GetModuleFileNameExW, __aw_kernel32_K32GetModuleFileNameExW)
ALIAS(psapi, GetModuleBaseNameA, __aw_kernel32_K32GetModuleBaseNameA)
API(psapi, DWORD, GetModuleBaseNameW, (HANDLE process, HMODULE h, WCHAR *buf, DWORD n))
{
    return __aw_kernel32_K32GetModuleBaseNameW(process, h, buf, n);
}
API(psapi, BOOL, GetProcessMemoryInfo, (HANDLE h, void *counters, DWORD cb))
{
    return __aw_kernel32_K32GetProcessMemoryInfo(h, counters, cb);
}
ALIAS(psapi, GetPerformanceInfo, __aw_kernel32_K32GetPerformanceInfo)

/* The host pids in /proc (GetCurrentProcessId is the host pid), as many as fit. Like Windows,
 * *needed is the number of bytes stored in the array, not the size of the whole list: a caller that
 * gets needed == cb retries with a larger array. */
API(kernel32, BOOL, K32EnumProcesses, (DWORD *pids, DWORD cb, DWORD *needed))
{
    if (!pids || !needed) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    *needed = 0;
    DWORD max = cb / sizeof(DWORD), n = 0;
    DIR *d = opendir("/proc");
    if (!d) {
        aw_set_last_error(aw_errno_to_win(errno));
        return FALSE;
    }
    struct dirent *e;
    while (n < max && (e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        char *end;
        unsigned long pid = strtoul(e->d_name, &end, 10);
        if (*end || !pid || pid > 0xffffffffu)
            continue;
        pids[n++] = (DWORD)pid;
    }
    closedir(d);
    *needed = n * (DWORD)sizeof(DWORD);
    return TRUE;
}
ALIAS(psapi, EnumProcesses, __aw_kernel32_K32EnumProcesses)
