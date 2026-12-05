/* anywin runtime - Toolhelp32 snapshots (kernel32).
 * The only module reported is the program itself: the relinked image is one ELF and the other
 * modules of a Windows process have no counterpart here. Process snapshots list the Linux
 * processes under /proc, with the executable name taken from /proc/PID/exe (or comm for kernel
 * threads) and the parent/thread counts from /proc/PID/status. */
#include "aw.h"
#include "modules.h"
#include "k32.h"
#include <dirent.h>
#include <unistd.h>

#define TH32CS_SNAPPROCESS 0x00000002u
#define TH32CS_SNAPMODULE 0x00000008u
#define TH32CS_SNAPTHREAD 0x00000004u
#define ERR_INVALID_HANDLE 6
#define ERR_NO_MORE_FILES 18
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_INVALID_PARAMETER 87

/* MODULEENTRY32W / MODULEENTRY32 (ANSI): 1080 / 568 bytes on x64, 1064 / 548 on x86 */
#define MOD_FIELDS                                                                                          \
    DWORD dwSize, th32ModuleID, th32ProcessID, GlblcntUsage, ProccntUsage;                                  \
    BYTE *modBaseAddr;                                                                                      \
    DWORD modBaseSize;                                                                                      \
    HMODULE hModule
typedef struct {
    MOD_FIELDS;
    WCHAR szModule[256];
    WCHAR szExePath[260];
} MODULEENTRY32W_L;
typedef struct {
    MOD_FIELDS;
    char szModule[256];
    char szExePath[260];
} MODULEENTRY32A_L;
_Static_assert(sizeof(MODULEENTRY32W_L) == (AW_X86 ? 1064 : 1080), "MODULEENTRY32W layout");
_Static_assert(sizeof(MODULEENTRY32A_L) == (AW_X86 ? 548 : 568), "MODULEENTRY32 layout");

/* ---- process snapshots ---------------------------------------------------------------- */
struct procinfo {
    DWORD pid, ppid, threads;
    char name[260];
};

/* one snapshot: the processes (TH32CS_SNAPPROCESS) and / or the threads (TH32CS_SNAPTHREAD) */
struct thentry {
    DWORD tid, pid;
};
struct procsnap {
    DWORD n, pos;
    struct procinfo *v;
    DWORD tn, tpos;
    struct thentry *tv;
    DWORD mn, mpos; /* TH32CS_SNAPMODULE: the loaded modules (PEB.Ldr load order) */
    aw_ldr_mod *mv;
};

static int numeric(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return 0;
    return 1;
}

static void read_status(struct procinfo *pi)
{
    char path[64], line[512];
    snprintf(path, sizeof path, "/proc/%u/status", pi->pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "PPid:", 5))
            pi->ppid = (DWORD)strtoul(line + 5, NULL, 10);
        else if (!strncmp(line, "Threads:", 8))
            pi->threads = (DWORD)strtoul(line + 8, NULL, 10);
    }
    fclose(f);
}

static void read_name(struct procinfo *pi)
{
    char path[64];
    if (pi->pid == (DWORD)getpid()) { /* this process: the program's .exe name, as GetModuleFileName has it */
        const aw_module *m = aw_mod_get(0);
        if (m && m->name && *m->name) {
            snprintf(pi->name, sizeof pi->name, "%s", m->name);
            return;
        }
    }
    snprintf(path, sizeof path, "/proc/%u/exe", pi->pid);
    ssize_t n = readlink(path, pi->name, sizeof pi->name - 1);
    if (n > 0) {
        pi->name[n] = 0;
        char *base = strrchr(pi->name, '/');
        if (base)
            memmove(pi->name, base + 1, strlen(base + 1) + 1);
        return;
    }
    snprintf(path, sizeof path, "/proc/%u/comm", pi->pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    if (fgets(pi->name, sizeof pi->name, f))
        pi->name[strcspn(pi->name, "\n")] = 0;
    fclose(f);
}

/* ---- thread snapshots: the threads the kernel has for each process ---------------------- */
static void thread_snapshot(struct procsnap *s)
{
    DIR *d = opendir("/proc");
    if (!d)
        return;
    DWORD cap = 0;
    struct dirent *pe;
    while ((pe = readdir(d))) {
        if (!numeric(pe->d_name))
            continue;
        char path[300];
        snprintf(path, sizeof path, "/proc/%s/task", pe->d_name);
        DIR *td = opendir(path);
        if (!td)
            continue;
        DWORD pid = (DWORD)strtoul(pe->d_name, NULL, 10);
        struct dirent *te;
        while ((te = readdir(td))) {
            if (!numeric(te->d_name))
                continue;
            if (s->tn == cap) {
                DWORD nc = cap ? cap * 2 : 256;
                struct thentry *nv = realloc(s->tv, nc * sizeof *nv);
                if (!nv)
                    break;
                s->tv = nv;
                cap = nc;
            }
            s->tv[s->tn].tid = (DWORD)strtoul(te->d_name, NULL, 10);
            s->tv[s->tn].pid = pid;
            s->tn++;
        }
        closedir(td);
    }
    closedir(d);
}

/* CloseHandle of an H_SNAP object (sync.c) */
void aw_snapshot_free(void *p)
{
    struct procsnap *s = p;
    if (!s)
        return;
    free(s->v);
    free(s->tv);
    free(s->mv);
    free(s);
}

static struct procsnap *process_snapshot(void)
{
    struct procsnap *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    DIR *d = opendir("/proc");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!numeric(e->d_name))
                continue;
            struct procinfo *n = realloc(s->v, (s->n + 1) * sizeof *n);
            if (!n)
                break;
            s->v = n;
            struct procinfo *pi = &s->v[s->n];
            memset(pi, 0, sizeof *pi);
            pi->pid = (DWORD)strtoul(e->d_name, NULL, 10);
            pi->threads = 1;
            read_status(pi);
            read_name(pi);
            s->n++;
        }
        closedir(d);
    }
    return s;
}

static void module_snapshot(struct procsnap *s)
{
    int n = aw_ldr_snapshot(NULL, 0);
    s->mv = calloc((size_t)(n ? n : 1), sizeof *s->mv);
    if (s->mv)
        s->mn = (DWORD)aw_ldr_snapshot(s->mv, n);
    if (s->mn > (DWORD)n)
        s->mn = (DWORD)n;
}

API(kernel32, HANDLE, CreateToolhelp32Snapshot, (DWORD flags, DWORD pid))
{
    (void)pid;
    if (!(flags & (TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD | TH32CS_SNAPMODULE))) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    struct procsnap *s = (flags & TH32CS_SNAPPROCESS) ? process_snapshot() : calloc(1, sizeof *s);
    if (!s) {
        aw_set_last_error(8);
        return INVALID_HANDLE_VALUE;
    }
    if (flags & TH32CS_SNAPTHREAD)
        thread_snapshot(s);
    if (flags & TH32CS_SNAPMODULE) /* modules of this process: other processes' are not visible */
        module_snapshot(s);
    aw_object *o = aw_object_new(H_SNAP);
    *aw_obj_ext(o) = s;
    HANDLE h = aw_handle_alloc(H_SNAP, o);
    if (!h) {
        aw_snapshot_free(s);
        free(o);
        return INVALID_HANDLE_VALUE;
    }
    aw_set_last_error(0);
    return h;
}

static struct procsnap *snap_get(HANDLE h);

/* MODULEENTRY32 (ANSI, 568 bytes) and MODULEENTRY32W (1080 bytes) share the header up to
 * szModule (offset 48); szExePath is at 304 (char) or 560 (WCHAR). */
static BOOL mod_next(HANDLE snap, void *out, int wide, int first)
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    DWORD need = wide ? sizeof(MODULEENTRY32W_L) : sizeof(MODULEENTRY32A_L);
    if (!out || *(DWORD *)out < need) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (first)
        s->mpos = 0;
    if (s->mpos >= s->mn) {
        aw_set_last_error(ERR_NO_MORE_FILES);
        return FALSE;
    }
    const aw_ldr_mod *m = &s->mv[s->mpos++];
    DWORD size = *(DWORD *)out;
    MODULEENTRY32W_L *e = out; /* header fields only */
    memset(out, 0, need);
    e->dwSize = size;
    e->th32ModuleID = 1;
    e->th32ProcessID = (DWORD)getpid();
    e->GlblcntUsage = e->ProccntUsage = 0xffff;
    e->modBaseAddr = m->base;
    e->modBaseSize = m->size;
    e->hModule = (HMODULE)m->base;
    if (wide) {
        memcpy(e->szModule, m->name, sizeof m->name);
        memcpy(e->szExePath, m->path, sizeof m->path);
    } else {
        MODULEENTRY32A_L *a = out;
        aw_w2u_buf(m->name, -1, a->szModule, 256);
        a->szModule[255] = 0;
        aw_w2u_buf(m->path, -1, a->szExePath, 260);
        a->szExePath[259] = 0;
    }
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, Module32FirstW, (HANDLE snap, MODULEENTRY32W_L *m)) { return mod_next(snap, m, 1, 1); }
API(kernel32, BOOL, Module32NextW, (HANDLE snap, MODULEENTRY32W_L *m)) { return mod_next(snap, m, 1, 0); }
API(kernel32, BOOL, Module32First, (HANDLE snap, void *m)) { return mod_next(snap, m, 0, 1); }
API(kernel32, BOOL, Module32Next, (HANDLE snap, void *m)) { return mod_next(snap, m, 0, 0); }

/* ---- PROCESSENTRY32: the bare names are the ANSI entries (they carry a char file name), the W
 * entries the same record with a WCHAR file name. ------------------------------------------------ */
#define PROC_FIELDS                                                                                         \
    DWORD dwSize, cntUsage, th32ProcessID;                                                                  \
    ULONG_PTR th32DefaultHeapID;                                                                            \
    DWORD th32ModuleID, cntThreads, th32ParentProcessID;                                                    \
    LONG pcPriClassBase;                                                                                    \
    DWORD dwFlags

typedef struct {
    PROC_FIELDS;
    char szExeFile[260];
} PROCESSENTRY32A_L;

typedef struct {
    PROC_FIELDS;
    WCHAR szExeFile[260];
} PROCESSENTRY32W_L2;

_Static_assert(sizeof(PROCESSENTRY32A_L) == (AW_X86 ? 296 : 304), "PROCESSENTRY32A layout");
_Static_assert(sizeof(PROCESSENTRY32W_L2) == (AW_X86 ? 556 : 568), "PROCESSENTRY32W layout");

static struct procsnap *snap_get(HANDLE h)
{
    aw_object *o = aw_handle_get(h, H_SNAP);
    return o ? *aw_obj_ext(o) : NULL;
}

static BOOL proc_next(HANDLE snap, DWORD size, DWORD need, void *out, WCHAR *wbuf, char *abuf)
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (size < need || !out) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (s->pos >= s->n) {
        aw_set_last_error(ERR_NO_MORE_FILES);
        return FALSE;
    }
    struct procinfo *pi = &s->v[s->pos++];
    memset(out, 0, need);
    PROCESSENTRY32A_L *pe = out; /* the fields before the file name, shared by A and W */
    pe->dwSize = size;
    pe->th32ProcessID = pi->pid;
    pe->th32ModuleID = 1;
    pe->cntThreads = pi->threads ? pi->threads : 1;
    pe->th32ParentProcessID = pi->ppid;
    pe->pcPriClassBase = 8; /* NORMAL_PRIORITY_CLASS base priority */
    if (wbuf) {
        WCHAR *w = aw_u2w(pi->name, -1);
        if (w) {
            size_t n = aw_wcslen(w);
            if (n > 259)
                n = 259;
            memcpy(wbuf, w, n * sizeof(WCHAR));
            wbuf[n] = 0;
            free(w);
        }
    } else if (abuf) {
        snprintf(abuf, 260, "%s", pi->name);
    }
    return TRUE;
}

API(kernel32, BOOL, Process32First, (HANDLE snap, PROCESSENTRY32A_L *e))
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    s->pos = 0;
    return proc_next(snap, e ? e->dwSize : 0, sizeof(PROCESSENTRY32A_L), e, NULL, e ? e->szExeFile : NULL);
}

API(kernel32, BOOL, Process32Next, (HANDLE snap, PROCESSENTRY32A_L *e))
{
    return proc_next(snap, e ? e->dwSize : 0, sizeof(PROCESSENTRY32A_L), e, NULL, e ? e->szExeFile : NULL);
}

API(kernel32, BOOL, Process32FirstW, (HANDLE snap, PROCESSENTRY32W_L2 *e))
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    s->pos = 0;
    return proc_next(snap, e ? e->dwSize : 0, sizeof(PROCESSENTRY32W_L2), e, e ? e->szExeFile : NULL, NULL);
}

API(kernel32, BOOL, Process32NextW, (HANDLE snap, PROCESSENTRY32W_L2 *e))
{
    return proc_next(snap, e ? e->dwSize : 0, sizeof(PROCESSENTRY32W_L2), e, e ? e->szExeFile : NULL, NULL);
}

/* ---- THREADENTRY32 --------------------------------------------------------------------- */
typedef struct {
    DWORD dwSize, cntUsage, th32ThreadID, th32OwnerProcessID;
    LONG tpBasePri, tpDeltaPri, dwFlags;
} THREADENTRY32_L;
_Static_assert(sizeof(THREADENTRY32_L) == 28, "THREADENTRY32 layout");

/* Both calls walk the snapshot's thread list; `tpos` is the cursor. */
static BOOL thread_next(struct procsnap *s, DWORD size, THREADENTRY32_L *e)
{
    if (!e || size < sizeof *e) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (s->tpos >= s->tn) {
        aw_set_last_error(ERR_NO_MORE_FILES);
        return FALSE;
    }
    DWORD tid = s->tv[s->tpos].tid, pid = s->tv[s->tpos].pid;
    s->tpos++;
    DWORD keep = e->dwSize;
    memset(e, 0, sizeof *e);
    e->dwSize = keep;
    e->cntUsage = 1;
    e->th32ThreadID = tid;
    e->th32OwnerProcessID = pid;
    e->tpBasePri = 8; /* NORMAL_PRIORITY_CLASS base priority, as the process entries report */
    return TRUE;
}

API(kernel32, BOOL, Thread32First, (HANDLE snap, THREADENTRY32_L *e))
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    s->tpos = 0;
    return thread_next(s, e ? e->dwSize : 0, e);
}

API(kernel32, BOOL, Thread32Next, (HANDLE snap, THREADENTRY32_L *e))
{
    struct procsnap *s = snap_get(snap);
    if (!s) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    return thread_next(s, e ? e->dwSize : 0, e);
}
