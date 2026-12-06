/* anywin runtime - embedded module registry and loader.
 *
 * The relinker emits every module of the image (the exe at index 0, then the relinked DLLs) in
 * __aw_modules (contract: runtime/modtab.h). This file owns:
 *  - lookup by name, by address and by HMODULE; embedded modules win, then the system fakes
 *    (kernel32.c), which answer LoadLibrary/GetModuleHandle/GetProcAddress after a miss;
 *  - reference counts and DllMain: the first reference attaches a module after its dependencies
 *    (post-order over `deps`, import order); the last FreeLibrary detaches it and then its
 *    unreferenced dependencies; the process exit detaches everything in reverse attach order;
 *  - per-module TLS (index, template, callbacks) and the thread attach/detach notifications;
 *  - GetProcAddress by name and ordinal through the in-memory export directory, with forwarders.
 * There is no runtime relocation: the relinker has already placed and relocated every image. */
#include "aw.h"
#include "k32.h"
#include "modmap.h"
#include "modules.h"
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <strings.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_MOD_NOT_FOUND 126
#define ERR_PROC_NOT_FOUND 127
#define ERR_DLL_INIT_FAILED 1114
#define AW_MAX_FORWARD_DEPTH 16

/* weak: a runtime linked without the relinker's table (dev/test paths) has the exe only */
extern const aw_module __aw_modules[] __attribute__((weak));
extern const uint32_t __aw_nmodules __attribute__((weak));
extern const char __aw_image_size[];

typedef struct {
    const aw_module *m;
    aw_module exe;             /* the exe's descriptor, read from its PE headers when there is no table */
    int refs;                  /* LoadLibrary, GetModuleHandleEx, and dependents' references */
    int attached;              /* PROCESS_ATTACH done (the exe: from the start) */
    int seq;                   /* attach order; the exe is 0 */
    int no_thread_calls;       /* DisableThreadLibraryCalls */
    int detached;              /* detached by a FreeLibrary: a new attach starts from fresh data */
    int has_tls;
    int tls_live;            /* attached: every live thread has its TLS block (tls_lock) */
    uint32_t tls_index;
    const uint8_t *tls_tmpl;   /* StartAddressOfRawData (absolute) */
    size_t tls_fill, tls_zero;
    const uintptr_t *tls_cbs;  /* AddressOfCallBacks (absolute), NULL when none */
} modrec;

static modrec *mods;
static int nmods;
static int attach_seq;
static int starting;           /* aw_modules_attach_static runs: DllMain gets a non-NULL lpvReserved */
static int process_detached;
static pthread_once_t reg_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t loader_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* ---- registry ------------------------------------------------------------ */
/* the exe's descriptor when no table was emitted: sections from the PE headers */
static void synth_exe(aw_module *m)
{
    const uint8_t *base = (const uint8_t *)__aw_image_base;
    const uint8_t *opt = base + rd32(base + 0x3c) + 24;
    uint32_t ndirs = rd32(opt + AW_PE_NDIRS_OFF);
#define DIR(i, rva, sz)                                  \
    do {                                                 \
        if (ndirs > (i)) {                               \
            rva = rd32(opt + AW_PE_DIRS_OFF + 8 * (i));             \
            sz = rd32(opt + AW_PE_DIRS_OFF + 4 + 8 * (i));              \
        }                                                \
    } while (0)
    memset(m, 0, sizeof *m);
    m->cls = MOD_APP;
    m->flags = AW_MODF_EXE;
    m->base = (uint64_t)(uintptr_t)base;
    m->size = (uint32_t)(uintptr_t)__aw_image_size;
    m->entry_rva = rd32(opt + 16);
    m->name = "";
    DIR(0, m->export_rva, m->export_size);
    DIR(3, m->pdata_rva, m->pdata_size);
    DIR(9, m->tls_rva, m->tls_size);
#undef DIR
}

static void registry_build(void)
{
    uint32_t n = 0;
    const uint32_t *np = &__aw_nmodules;
    if (__aw_modules && np)
        n = *np;
    nmods = n ? (int)n : 1;
    mods = calloc(nmods, sizeof *mods);
    if (n)
        for (int i = 0; i < nmods; i++)
            mods[i].m = &__aw_modules[i];
    else {
        synth_exe(&mods[0].exe);
        mods[0].m = &mods[0].exe;
    }
    mods[0].attached = 1;
    mods[0].refs = 1;

    /* TLS: a running counter over the modules with a TLS directory, the exe first (index 0).
     * Every index is fixed here, at startup; blocks are allocated per thread on attach. */
    uint32_t next = 0;
    for (int i = 0; i < nmods; i++) {
        const aw_module *m = mods[i].m;
        if (!m->tls_rva)
            continue;
        const uint8_t *dir = (const uint8_t *)(uintptr_t)m->base + m->tls_rva;
        modrec *r = &mods[i];
        /* IMAGE_TLS_DIRECTORY32/64: four pointer-sized VAs, then SizeOfZeroFill */
        const uintptr_t *va = (const uintptr_t *)dir;
        uintptr_t start = va[0], end = va[1], idx = va[2], cbs = va[3];
        r->has_tls = 1;
        r->tls_tmpl = (const uint8_t *)start;
        r->tls_fill = end - start;
        r->tls_zero = rd32(dir + 4 * sizeof(uintptr_t));
        r->tls_cbs = cbs ? (const uintptr_t *)cbs : NULL;
        r->tls_index = next++;
        if (next > AW_TLS_SLOTS)
            aw_fatal("more than %d modules with thread-local storage", AW_TLS_SLOTS);
        if (idx)
            *(uint32_t *)(uintptr_t)idx = r->tls_index;
    }
}

static void ensure(void) { pthread_once(&reg_once, registry_build); }

void aw_modules_init(void) { ensure(); }

int aw_strict(void)
{
    static int strict = -1;
    if (strict < 0) {
        const char *d = getenv("ANYWIN_STRICT");
        strict = d && *d && *d != '0';
    }
    return strict;
}

int aw_mod_count(void) { ensure(); return nmods; }

const aw_module *aw_mod_get(int i)
{
    ensure();
    return i >= 0 && i < nmods ? mods[i].m : NULL;
}

static const char *base_of(const char *p)
{
    const char *b = p;
    for (; *p; p++)
        if (*p == '\\' || *p == '/')
            b = p + 1;
    return b;
}

/* ".dll" is optional on both sides; case-insensitive */
static size_t dll_trim(const char *s, size_t n) { return n > 4 && !strncasecmp(s + n - 4, ".dll", 4) ? n - 4 : n; }

static int same_name(const char *arg, const char *tab)
{
    const char *a = base_of(arg), *t = base_of(tab);
    size_t la = dll_trim(a, strlen(a)), lt = dll_trim(t, strlen(t));
    return lt && la == lt && !strncasecmp(a, t, la);
}

/* lexical normalization of a Unix path: absolute, no "." / ".." / repeated slashes */
static void norm_path(const char *in, char *out, size_t n)
{
    char tmp[4096];
    if (in[0] != '/') {
        char cwd[2048];
        if (!getcwd(cwd, sizeof cwd))
            cwd[0] = 0;
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, in);
    } else
        snprintf(tmp, sizeof tmp, "%s", in);
    size_t o = 0;
    out[0] = 0;
    for (char *seg = strtok(tmp, "/"); seg; seg = strtok(NULL, "/")) {
        if (!strcmp(seg, "."))
            continue;
        if (!strcmp(seg, "..")) {
            while (o > 0 && out[o - 1] != '/')
                o--;
            if (o > 0)
                o--;
            out[o] = 0;
            continue;
        }
        size_t l = strlen(seg);
        if (o + 1 + l >= n)
            break;
        out[o++] = '/';
        memcpy(out + o, seg, l + 1);
        o += l;
    }
    if (!o)
        snprintf(out, n, "/");
}

/* A DLL below the exe's folder is named by its relative path ("sub/x.pyd"): a LoadLibrary with
 * a path matches the module whose file that is (case-insensitively, the way Windows compares). */
static int find_by_path(const char *name)
{
    char *u = aw_unix_path(name);
    if (!u)
        return -1;
    char want[4096], dir[4096], cand[8448];
    norm_path(u, want, sizeof want);
    free(u);
    norm_path(aw_exe_unix, dir, sizeof dir);
    char *sl = strrchr(dir, '/');
    if (sl)
        sl[sl == dir] = 0;
    for (int i = 1; i < nmods; i++) {
        snprintf(cand, sizeof cand, "%s/%s", strcmp(dir, "/") ? dir : "", mods[i].m->name);
        if (!strcasecmp(cand, want))
            return i;
    }
    return -1;
}

int aw_mod_find_name(const char *name)
{
    ensure();
    if (!name || !*name)
        return -1;
    if (strchr(name, '\\') || strchr(name, '/')) {
        int i = find_by_path(name);
        if (i >= 0)
            return i;
    }
    for (int i = 0; i < nmods; i++)
        if (same_name(name, mods[i].m->name))
            return i;
    /* the exe's own name when its descriptor carries none (no table) */
    if (aw_exe_win[0] && !strcasecmp(base_of(name), base_of(aw_exe_win)))
        return 0;
    return -1;
}

int aw_mod_find_addr(uint64_t a)
{
    ensure();
    for (int i = 0; i < nmods; i++) {
        const aw_module *m = mods[i].m;
        if (a >= m->base && a < m->base + m->size)
            return i;
    }
    return -1;
}

int aw_mod_find_handle(const void *h)
{
    ensure();
    if (!h)
        return -1;
    for (int i = 0; i < nmods; i++)
        if ((uint64_t)(uintptr_t)h == mods[i].m->base)
            return i;
    return -1;
}

static HMODULE base_handle(int i) { return (HMODULE)(uintptr_t)mods[i].m->base; }

/* the exe is always loaded; a DLL is loaded while something holds a reference to it */
static int is_loaded(int i) { return i == 0 || mods[i].refs > 0; }

/* The base address of the loaded module (embedded image, or the fake module that exports the
 * address, i.e. a runtime function) containing pc, or NULL.  RtlPcToFileHeader's answer. */
static void *module_base_of_pc(uint64_t pc)
{
    ensure();
    int i = aw_mod_find_addr(pc);
    if (i >= 0 && is_loaded(i))
        return base_handle(i);
    return aw_fake_from_addr(pc);
}

API(ntdll, void *, RtlPcToFileHeader, (void *pc, void **base))
{
    void *b = module_base_of_pc((uint64_t)(uintptr_t)pc);
    if (base)
        *base = b;
    return b;
}

static const char *display_name(int i)
{
    const char *n = mods[i].m->name;
    return n[0] ? n : base_of(aw_exe_win);
}

/* ---- TLS ----------------------------------------------------------------- */
static void tls_block_alloc(void **tls, int i)
{
    modrec *r = &mods[i];
    if (!r->has_tls || !tls || tls[r->tls_index])
        return;
    size_t n = r->tls_fill + r->tls_zero;
    if (!n)
        return;
    uint8_t *b = calloc(1, n + 16);
    if (r->tls_fill)
        memcpy(b, r->tls_tmpl, r->tls_fill);
    tls[r->tls_index] = b;
}

/* The TLS arrays of the live threads. A module with implicit TLS attached after threads were
 * started (LoadLibrary, a DLL loaded on first use) gets its block in every one of them, as the
 * Windows loader does since Vista: code that runs on an older thread reads its __declspec(thread)
 * data through ThreadLocalStoragePointer[_tls_index] without asking anyone first. */
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;
static void ***tls_threads;
static int ntls_threads, ctls_threads;
static pthread_key_t tls_key;
static pthread_once_t tls_key_once = PTHREAD_ONCE_INIT;

static void tls_thread_gone(void *p)
{
    pthread_mutex_lock(&tls_lock);
    for (int k = 0; k < ntls_threads; k++)
        if (tls_threads[k] == p) {
            tls_threads[k] = tls_threads[--ntls_threads];
            break;
        }
    pthread_mutex_unlock(&tls_lock);
}

static void tls_key_make(void) { pthread_key_create(&tls_key, tls_thread_gone); }

/* a new thread gets the blocks of every module attached so far, and later ones as they attach */
void aw_modules_tls_thread_init(void **tls)
{
    ensure();
    pthread_once(&tls_key_once, tls_key_make);
    pthread_mutex_lock(&tls_lock);
    for (int i = 0; i < nmods; i++)
        if (mods[i].attached || mods[i].tls_live)
            tls_block_alloc(tls, i);
    if (ntls_threads == ctls_threads) {
        int c = ctls_threads ? ctls_threads * 2 : 16;
        void ***n = realloc(tls_threads, (size_t)c * sizeof *n);
        if (n) {
            tls_threads = n;
            ctls_threads = c;
        }
    }
    if (ntls_threads < ctls_threads)
        tls_threads[ntls_threads++] = tls;
    pthread_mutex_unlock(&tls_lock);
    pthread_setspecific(tls_key, tls);
}

/* module i attaches: its TLS block in the calling thread and in every other live thread */
static void tls_attach_all(int i)
{
    if (!mods[i].has_tls)
        return;
    void **mine = aw_teb_tls_array();
    pthread_mutex_lock(&tls_lock);
    mods[i].tls_live = 1;
    tls_block_alloc(mine, i);
    for (int k = 0; k < ntls_threads; k++)
        tls_block_alloc(tls_threads[k], i);
    pthread_mutex_unlock(&tls_lock);
}

static void run_tls(int i, DWORD reason)
{
    modrec *r = &mods[i];
    if (!r->tls_cbs)
        return;
    for (const uintptr_t *cb = r->tls_cbs; *cb; cb++)
        ((void(AWCALL *)(void *, DWORD, void *))(uintptr_t)*cb)((void *)(uintptr_t)r->m->base, reason, NULL);
}

/* ---- DllMain ------------------------------------------------------------- */
/* DllMain of module i (its entry point). The exe's entry is never called this way. Returns 0
 * when the DLL answers FALSE. */
static int call_dllmain(int i, DWORD reason, void *reserved)
{
    const aw_module *m = mods[i].m;
    if (!(m->flags & AW_MODF_DLL) || !m->entry_rva)
        return 1;
    typedef int(AWCALL * dllmain_fn)(void *, DWORD, void *);
    dllmain_fn fn = (dllmain_fn)(uintptr_t)(m->base + m->entry_rva);
    TRACE("DllMain(%s, reason %u)", display_name(i), reason);
    return fn((void *)(uintptr_t)m->base, reason, reserved) != 0;
}

/* A DLL loaded again after its last FreeLibrary, or after its DllMain refused PROCESS_ATTACH, starts
 * from a fresh image, as a new mapping does on Windows (the old one is unmapped in both cases). The
 * images are part of this ELF, so the initial bytes of every page are in the executable file, and
 * each page's initial protection is its segment's. Self-unpacking DLLs depend on this: their entry
 * stub decompresses the image over its own compressed input and fixes up the section headers with
 * VirtualProtect, so a second attach on the old bytes runs the decompressor on garbage. */
static int seg_prot(uint32_t f)
{
    return (f & PF_R ? PROT_READ : 0) | (f & PF_W ? PROT_WRITE : 0) | (f & PF_X ? PROT_EXEC : 0);
}

/* [a, b) of segment ph back to the file's bytes (beyond p_filesz: zeros), with its own protection.
 * A writable segment is read back whole; in a read-only one only the pages that differ from the
 * file are rewritten, so code the DLL never changed stays a clean shared mapping. */
static void restore_range(const ElfW(Phdr) *ph, uintptr_t a, uintptr_t b, int fd)
{
    int prot = seg_prot(ph->p_flags);
    uintptr_t lo = ph->p_vaddr, fend = lo + ph->p_filesz;
    size_t pgsz = (size_t)getpagesize();
    uintptr_t pa = a & ~(uintptr_t)(pgsz - 1), pb = (b + pgsz - 1) & ~(uintptr_t)(pgsz - 1);
    if (mprotect((void *)pa, pb - pa, prot | PROT_READ | ((ph->p_flags & PF_W) ? PROT_WRITE : 0)) != 0)
        return;
    static uint8_t page[65536];
    for (uintptr_t p = a; p < b;) {
        size_t n = b - p < sizeof page ? b - p : sizeof page;
        size_t f = p < fend ? (fend - p < n ? fend - p : n) : 0; /* bytes from the file */
        if (f && pread(fd, page, f, (off_t)(ph->p_offset + (p - lo))) != (ssize_t)f) {
            aw_log("LoadLibrary: could not restore the initial image data at %p", (void *)p);
            break;
        }
        memset(page + f, 0, n - f);
        if (ph->p_flags & PF_W)
            memcpy((void *)p, page, n);
        else
            for (size_t o = 0; o < n; o += pgsz) {
                size_t len = n - o < pgsz ? n - o : pgsz;
                if (memcmp((void *)(p + o), page + o, len) == 0)
                    continue;
                uintptr_t pg = (p + o) & ~(uintptr_t)(pgsz - 1);
                if (mprotect((void *)pg, pgsz, prot | PROT_READ | PROT_WRITE) == 0) {
                    memcpy((void *)(p + o), page + o, len);
                    mprotect((void *)pg, pgsz, prot | PROT_READ);
                }
            }
        p += n;
    }
    mprotect((void *)pa, pb - pa, prot);
}

static void restore_image_data(int i)
{
    const modrec *r = &mods[i];
    uintptr_t base = (uintptr_t)r->m->base, end = base + r->m->size;
    const ElfW(Phdr) *ph = (const ElfW(Phdr) *)getauxval(AT_PHDR);
    size_t n = getauxval(AT_PHNUM);
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    for (size_t k = 0; ph && k < n; k++) {
        if (ph[k].p_type != PT_LOAD)
            continue;
        uintptr_t lo = ph[k].p_vaddr, hi = lo + ph[k].p_memsz;
        uintptr_t a = base > lo ? base : lo, b = end < hi ? end : hi;
        if (a < b)
            restore_range(&ph[k], a, b, fd);
    }
    close(fd);
    if (r->has_tls) { /* the index variable lives in the image's data: set it again */
        const uintptr_t *va = (const uintptr_t *)(base + r->m->tls_rva);
        if (va[2])
            *(uint32_t *)va[2] = r->tls_index;
    }
}

/* first reference of a DLL: its TLS block and callbacks, then DllMain(PROCESS_ATTACH) */
static int attach_one(int i)
{
    tls_attach_all(i);
    run_tls(i, 1);
    return call_dllmain(i, 1, starting ? (void *)1 : NULL);
}

static void ref_down(int i);

/* an attached DLL appears in PEB.Ldr under the path GetModuleFileName reports for it */
extern DWORD WINAPI __aw_kernel32_GetModuleFileNameA(HMODULE h, char *buf, DWORD n);
static void ldr_list(int i)
{
    const aw_module *m = mods[i].m;
    char path[4096];
    if (!__aw_kernel32_GetModuleFileNameA((HMODULE)(uintptr_t)m->base, path, sizeof path))
        snprintf(path, sizeof path, "%s", m->name ? m->name : "");
    aw_ldr_add_module((void *)(uintptr_t)m->base, m->size, m->entry_rva ? (void *)(uintptr_t)(m->base + m->entry_rva) : NULL,
                      path);
}

/* Takes one reference on module i. The first one attaches it, after its dependencies.
 * Returns 0 when a DllMain answered FALSE: the references taken on the way are given back. */
static int ref_up(int i)
{
    modrec *r = &mods[i];
    if (r->refs++ > 0)
        return 1;
    const aw_module *m = r->m;
    uint32_t k = 0;
    while (k < m->ndeps && ref_up(m->deps[k]))
        k++;
    if (k < m->ndeps) {
        for (uint32_t j = 0; j < k; j++)
            ref_down(m->deps[j]);
        r->refs = 0;
        return 0;
    }
    if (r->detached) {
        restore_image_data(i);
        r->detached = 0;
    }
    if (!attach_one(i)) { /* FALSE at attach: no DETACH for this module, its dependencies are released */
        for (k = 0; k < m->ndeps; k++)
            ref_down(m->deps[k]);
        r->refs = 0;
        r->detached = 1; /* Windows unmaps it: the next load maps a fresh image */
        return 0;
    }
    r->attached = 1;
    r->seq = ++attach_seq;
    ldr_list(i);
    return 1;
}

/* Gives back one reference. The last one detaches the module, then releases its dependencies. */
static void ref_down(int i)
{
    modrec *r = &mods[i];
    if (i == 0 || r->refs <= 0 || --r->refs > 0)
        return;
    if (r->attached) {
        run_tls(i, 0);
        call_dllmain(i, 0, NULL);
        r->attached = 0;
        r->detached = 1;
        aw_ldr_remove_module((const void *)(uintptr_t)r->m->base);
    }
    for (uint32_t k = 0; k < r->m->ndeps; k++)
        ref_down(r->m->deps[k]);
}

static int cmp_seq(const void *a, const void *b)
{
    return mods[*(const int *)a].seq - mods[*(const int *)b].seq;
}

/* attached modules in attach order (the exe first); the caller frees *out */
static int attached_order(int **out)
{
    int *ord = malloc(sizeof(int) * nmods);
    int n = 0;
    for (int i = 0; i < nmods; i++)
        if (mods[i].attached)
            ord[n++] = i;
    qsort(ord, n, sizeof *ord, cmp_seq);
    *out = ord;
    return n;
}

static void fatal_static(int i)
{
    fprintf(stderr,
            "[anywin] fatal: the application failed to initialize: DllMain(%s) returned FALSE at process start"
            " (status 0xc0000142)\n",
            display_name(i));
    fflush(stderr);
    exit(1);
}

/* PROCESS_ATTACH of the static DLLs (the exe's import closure), dependencies first; then the
 * exe's own TLS callbacks; the exe's entry point runs after this (start.c). */
void aw_modules_attach_static(void)
{
    ensure();
    pthread_mutex_lock(&loader_lock);
    starting = 1;
    const aw_module *exe = mods[0].m;
    for (uint32_t k = 0; k < exe->ndeps; k++)
        if (!ref_up(exe->deps[k]))
            fatal_static(exe->deps[k]);
    for (int i = 1; i < nmods; i++) /* defensive: a static module the import walk did not reach */
        if ((mods[i].m->flags & AW_MODF_STATIC) && mods[i].refs == 0 && !ref_up(i))
            fatal_static(i);
    starting = 0;
    pthread_mutex_unlock(&loader_lock);
    run_tls(0, 1);
}

/* PROCESS_DETACH at ExitProcess: reverse attach order, once, lpvReserved non-NULL */
void aw_modules_process_detach(void)
{
    if (process_detached)
        return;
    process_detached = 1;
    ensure();
    pthread_mutex_lock(&loader_lock);
    int *ord;
    int n = attached_order(&ord);
    for (int k = n - 1; k >= 0; k--) {
        int i = ord[k];
        if (i == 0)
            continue;
        run_tls(i, 0);
        call_dllmain(i, 0, (void *)1);
        mods[i].attached = 0;
    }
    free(ord);
    pthread_mutex_unlock(&loader_lock);
}

/* TRUE once the process is terminating (DLL_PROCESS_DETACH from ExitProcess has started): DLLs ask it
 * in their detach code to skip work that needs other threads, which are gone by then */
API(ntdll, BYTE, RtlDllShutdownInProgress, (void)) { return __atomic_load_n(&process_detached, __ATOMIC_SEQ_CST) != 0; }

/* DLL_THREAD_ATTACH (2) / DLL_THREAD_DETACH (3) for every attached module: TLS callbacks, then
 * DllMain. Modules with DisableThreadLibraryCalls are skipped. Attach runs in attach order,
 * detach in reverse. */
static void thread_notify(DWORD reason)
{
    ensure();
    int *ord;
    int n = attached_order(&ord);
    for (int k = 0; k < n; k++) {
        int i = reason == 2 ? ord[k] : ord[n - 1 - k];
        modrec *r = &mods[i];
        if (r->no_thread_calls)
            continue;
        run_tls(i, reason);
        call_dllmain(i, reason, NULL);
    }
    free(ord);
}

void aw_thread_attach(void) { thread_notify(2); }
void aw_thread_detach(void) { thread_notify(3); }

/* LoadLibrary of an embedded module; sets 1114 when its DllMain refuses */
static HMODULE load_index(int i)
{
    pthread_mutex_lock(&loader_lock);
    int ok = ref_up(i);
    pthread_mutex_unlock(&loader_lock);
    if (!ok) {
        aw_set_last_error(ERR_DLL_INIT_FAILED);
        return NULL;
    }
    return base_handle(i);
}

/* ---- exports -------------------------------------------------------------- */
static void *export_find(int i, const char *name, uint32_t ord, int by_ord, int depth);

/* "Module.Func" or "Module.#N": resolved through the registry (embedded first, then fakes) */
static void *forward_find(const char *fwd, int depth)
{
    if (depth >= AW_MAX_FORWARD_DEPTH)
        return NULL;
    const char *dot = strrchr(fwd, '.');
    if (!dot || dot == fwd || dot - fwd >= 256)
        return NULL;
    char mod[256];
    memcpy(mod, fwd, dot - fwd);
    mod[dot - fwd] = 0;
    const char *fn = dot + 1;
    int by_ord = fn[0] == '#';
    uint32_t ord = by_ord ? (uint32_t)strtoul(fn + 1, NULL, 10) : 0;
    int j = aw_mod_find_name(mod);
    if (j >= 0) {
        /* a forwarder target that is not loaded is loaded now; that reference is kept */
        if (!mods[j].attached && mods[j].refs == 0 && !ref_up(j))
            return NULL;
        return export_find(j, fn, ord, by_ord, depth + 1);
    }
    char norm[256];
    snprintf(norm, sizeof norm, "%s", aw_normalize_module(mod));
    if (by_ord) {
        const char *n = aw_ordinal_name(norm, (int)ord);
        return n ? aw_find_export(norm, n) : NULL;
    }
    return aw_find_export(norm, fn);
}

/* walks the in-memory export directory of module i (RVAs relative to its base) */
static void *export_find(int i, const char *name, uint32_t ord, int by_ord, int depth)
{
    const aw_module *m = mods[i].m;
    if (!m->export_rva)
        return NULL;
    const uint8_t *base = (const uint8_t *)(uintptr_t)m->base;
    const uint8_t *ed = base + m->export_rva;
    uint32_t obase = rd32(ed + 16), nfuncs = rd32(ed + 20), nnames = rd32(ed + 24);
    uint32_t afuncs = rd32(ed + 28), anames = rd32(ed + 32), aords = rd32(ed + 36);
    uint32_t idx;
    if (by_ord) {
        if (ord < obase)
            return NULL;
        idx = ord - obase;
    } else {
        if (!name)
            return NULL;
        uint32_t k;
        for (k = 0; k < nnames; k++)
            if (!strcmp((const char *)(base + rd32(base + anames + 4 * k)), name))
                break;
        if (k == nnames)
            return NULL;
        idx = rd16(base + aords + 2 * k);
    }
    if (idx >= nfuncs)
        return NULL;
    uint32_t rva = rd32(base + afuncs + 4 * idx);
    if (!rva)
        return NULL;
    if (rva - m->export_rva < m->export_size) /* a forwarder string inside the export directory */
        return forward_find((const char *)(base + rva), depth);
    return (void *)(base + rva);
}

/* ---- kernel32 module API ----------------------------------------------------- */
static HMODULE module_handle(const char *name)
{
    int i = aw_mod_find_name(name);
    if (i >= 0 && is_loaded(i))
        return base_handle(i);
    HMODULE h = aw_fake_load(name);
    if (!h)
        aw_set_last_error(ERR_MOD_NOT_FOUND);
    return h;
}

API(kernel32, HMODULE, GetModuleHandleA, (const char *name))
{
    if (!name || !*name)
        return base_handle(0);
    return module_handle(name);
}
API(kernel32, HMODULE, GetModuleHandleW, (const WCHAR *name))
{
    if (!name)
        return base_handle(0);
    char *n = aw_w2u(name, -1);
    HMODULE h = module_handle(n);
    free(n);
    return h;
}

API(kernel32, BOOL, GetModuleHandleExA, (DWORD flags, const char *name, HMODULE *out))
{
    int i;
    HMODULE h;
    if (flags & 4) { /* GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS: name is the address */
        i = aw_mod_find_addr((uint64_t)(uintptr_t)name);
        if (i >= 0 && !is_loaded(i))
            i = -1;
        h = i >= 0 ? base_handle(i) : aw_fake_from_addr((uint64_t)(uintptr_t)name);
    } else if (!name || !*name) {
        i = 0;
        h = base_handle(0);
    } else {
        i = aw_mod_find_name(name);
        if (i >= 0 && is_loaded(i))
            h = base_handle(i);
        else {
            i = -1;
            h = aw_fake_load(name);
        }
    }
    if (!h) {
        aw_set_last_error(ERR_MOD_NOT_FOUND);
        return FALSE;
    }
    if (i > 0 && !(flags & 2)) { /* UNCHANGED_REFCOUNT: otherwise the caller holds a reference */
        pthread_mutex_lock(&loader_lock);
        ref_up(i);
        pthread_mutex_unlock(&loader_lock);
    }
    if (out)
        *out = h;
    return TRUE;
}
API(kernel32, BOOL, GetModuleHandleExW, (DWORD flags, const WCHAR *name, HMODULE *out))
{
    if (flags & 4)
        return __aw_kernel32_GetModuleHandleExA(flags, (const char *)name, out);
    char *n = name ? aw_w2u(name, -1) : NULL;
    BOOL ok = __aw_kernel32_GetModuleHandleExA(flags, n, out);
    free(n);
    return ok;
}

API(kernel32, HMODULE, LoadLibraryA, (const char *name))
{
    if (!name || !*name) {
        aw_set_last_error(87);
        return NULL;
    }
    int i = aw_mod_find_name(name);
    if (i >= 0)
        return load_index(i);
    HMODULE h = aw_fake_load(name);
    if (h)
        return h;
    aw_set_last_error(ERR_MOD_NOT_FOUND);
    if (aw_strict() || aw_debug)
        aw_log("LoadLibrary: module not found: %s", name);
    return NULL;
}
API(kernel32, HMODULE, LoadLibraryW, (const WCHAR *name))
{
    if (!name) {
        aw_set_last_error(87);
        return NULL;
    }
    char *n = aw_w2u(name, -1);
    HMODULE h = __aw_kernel32_LoadLibraryA(n);
    free(n);
    return h;
}
/* the flags (DONT_RESOLVE_DLL_REFERENCES, AS_DATAFILE) are not honored: the module is loaded
 * and attached like LoadLibrary */
API(kernel32, HMODULE, LoadLibraryExA, (const char *name, HANDLE file, DWORD flags))
{
    (void)file;
    (void)flags;
    return __aw_kernel32_LoadLibraryA(name);
}
API(kernel32, HMODULE, LoadLibraryExW, (const WCHAR *name, HANDLE file, DWORD flags))
{
    (void)file;
    (void)flags;
    return __aw_kernel32_LoadLibraryW(name);
}

API(kernel32, BOOL, FreeLibrary, (HMODULE h))
{
    int i = aw_mod_find_handle(h);
    if (i >= 0) {
        pthread_mutex_lock(&loader_lock);
        ref_down(i);
        pthread_mutex_unlock(&loader_lock);
        return TRUE;
    }
    if (aw_fake_free(h) == 0)
        return TRUE;
    aw_set_last_error(ERR_MOD_NOT_FOUND);
    return FALSE;
}

API(kernel32, BOOL, DisableThreadLibraryCalls, (HMODULE h))
{
    int i = aw_mod_find_handle(h);
    if (i >= 0)
        mods[i].no_thread_calls = 1;
    return TRUE;
}

API(kernel32, void *, GetProcAddress, (HMODULE h, const char *name))
{
    int by_ord = IS_INTRESOURCE(name) != 0;
    uint32_t ord = (uint32_t)((uintptr_t)name & 0xffff);
    if (!h) {
        aw_set_last_error(ERR_MOD_NOT_FOUND);
        return NULL;
    }
    void *r = NULL;
    int i = aw_mod_find_handle(h);
    const char *mname;
    if (i >= 0) {
        pthread_mutex_lock(&loader_lock);
        r = export_find(i, name, ord, by_ord, 0);
        pthread_mutex_unlock(&loader_lock);
        mname = display_name(i);
    } else {
        if (aw_fake_is(h))
            r = aw_fake_proc(h, name, ord, by_ord);
        mname = aw_fake_name(h);
    }
    if (!r) {
        aw_set_last_error(ERR_PROC_NOT_FOUND);
        if (aw_strict() || aw_debug) {
            char pn[64];
            if (by_ord)
                snprintf(pn, sizeof pn, "#%u", ord);
            else
                snprintf(pn, sizeof pn, "%s", name ? name : "");
            aw_log("GetProcAddress: procedure not found: %s!%s", mname ? mname : "?", pn);
        }
    }
    return r;
}

/* full path of a module: embedded DLLs sit next to the exe */
static DWORD module_name(HMODULE h, char *out, DWORD n)
{
    char path[4096];
    int i = h ? aw_mod_find_handle(h) : 0;
    if (i == 0) {
        snprintf(path, sizeof path, "%s", aw_exe_win);
    } else if (i > 0) {
        const char *sep = strrchr(aw_exe_win, '\\');
        int dl = sep ? (int)(sep - aw_exe_win) + 1 : 0;
        snprintf(path, sizeof path, "%.*s%s", dl, aw_exe_win, mods[i].m->name);
        for (char *p = path + dl; *p; p++) /* "sub/x.pyd" below the exe's folder */
            if (*p == '/')
                *p = '\\';
    } else {
        const char *fn = aw_fake_name(h);
        if (!fn) {
            aw_set_last_error(ERR_INVALID_HANDLE);
            return 0;
        }
        snprintf(path, sizeof path, "C:\\windows\\system32\\%s.dll", fn);
    }
    DWORD need = (DWORD)strlen(path) + 1;
    if (n < need) { /* Windows copies the truncated name and returns nSize */
        if (out && n) {
            memcpy(out, path, n - 1);
            out[n - 1] = 0;
        }
        aw_set_last_error(122);
        return n;
    }
    memcpy(out, path, need);
    return need - 1;
}

API(kernel32, DWORD, GetModuleFileNameA, (HMODULE h, char *buf, DWORD n))
{
    return module_name(h, buf, n);
}
API(kernel32, DWORD, GetModuleFileNameW, (HMODULE h, WCHAR *buf, DWORD n))
{
    char a[4096];
    DWORD r = module_name(h, a, sizeof a);
    if (!r)
        return 0;
    WCHAR *w = aw_u2w(a, -1);
    DWORD need = (DWORD)aw_wcslen(w) + 1;
    if (n < need) {
        if (n)
            buf[0] = 0;
        free(w);
        aw_set_last_error(122);
        return n;
    }
    memcpy(buf, w, need * sizeof(WCHAR));
    free(w);
    return need - 1;
}

/* K32GetModuleBaseNameW: the file name part of the module path (no directory). */
API(kernel32, DWORD, K32GetModuleBaseNameW, (HANDLE process, HMODULE h, WCHAR *buf, DWORD n))
{
    if (process != (HANDLE)(intptr_t)-1 && !aw_handle_get(process, H_PROCESS)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return 0;
    }
    if (!buf || !n) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    WCHAR full[4096];
    DWORD r = __aw_kernel32_GetModuleFileNameW(h, full, 4096);
    if (!r)
        return 0;
    DWORD start = 0;
    for (DWORD i = 0; i < r; i++)
        if (full[i] == '\\' || full[i] == '/')
            start = i + 1;
    DWORD len = r - start;
    if (len >= n) { /* Windows copies what fits without a terminator and fails with a small buffer */
        memcpy(buf, full + start, (size_t)(n - 1) * sizeof(WCHAR));
        buf[n - 1] = 0;
        aw_set_last_error(122);
        return 0;
    }
    memcpy(buf, full + start, ((size_t)len + 1) * sizeof(WCHAR));
    return len;
}


/* ---- per-DLL atexit tables ------------------------------------------------------------------
 * A MinGW DLL's own startup (DllMainCRTStartup, called as its entry point) registers its
 * destructors in a private _onexit table and runs them on DLL_PROCESS_DETACH. The names are
 * the UCRT ones (api-ms-win-crt-runtime), which the relinker maps to msvcrt. */
typedef struct {
    void **first, **last, **end;
} aw_onexit_table;

API(msvcrt, int, _initialize_onexit_table, (aw_onexit_table * t))
{
    if (!t)
        return -1;
    t->first = t->last = t->end = NULL;
    return 0;
}

API(msvcrt, int, _register_onexit_function, (aw_onexit_table * t, void *fn))
{
    if (!t || !fn)
        return -1;
    if (t->last == t->end) {
        size_t n = (size_t)(t->last - t->first), cap = t->end - t->first;
        cap = cap ? cap * 2 : 32;
        void **nf = realloc(t->first, cap * sizeof(void *));
        if (!nf)
            return -1;
        t->first = nf;
        t->last = nf + n;
        t->end = nf + cap;
    }
    *t->last++ = fn;
    return 0;
}

API(msvcrt, int, _execute_onexit_table, (aw_onexit_table * t))
{
    if (!t)
        return -1;
    while (t->last > t->first) { /* last registered, first run */
        void *fn = *--t->last;
        ((void(AWCALL *)(void))(uintptr_t)fn)();
    }
    return 0;
}
