/* anywin runtime - loader data of the PEB (PEB.Ldr, ntdll's PEB_LDR_DATA).
 *
 * Programs (and the protection layers some of them carry) find modules without calling
 * GetModuleHandle: they walk PEB->Ldr->InLoadOrderModuleList / InMemoryOrderModuleList /
 * InInitializationOrderModuleList, read each LDR_DATA_TABLE_ENTRY (DllBase, SizeOfImage,
 * BaseDllName, FullDllName) and then parse the module's PE headers and export directory themselves.
 * This file keeps those lists, in the Windows x64 layout:
 *   - the exe first, then ntdll.dll, kernel32.dll, then every other module in load order;
 *   - embedded DLLs are added when they are attached (static ones at startup, others by LoadLibrary)
 *     and removed when they are detached;
 *   - the runtime's system modules (the kernel32.c fakes, which carry real export directories) are
 *     added when they are first created and stay.
 * The exe is not in the initialization-order list, as on Windows. The lists change under ldr_lock;
 * PEB.LoaderLock points to no lock (a reader walking the list while a DLL loads on another thread
 * sees either the old or the new link, each entry being linked with one pointer store). */
#include "aw.h"
#include "modules.h"
#include <pthread.h>

typedef struct list_entry {
    struct list_entry *Flink, *Blink;
} LIST_ENTRY_;

typedef struct {
    uint16_t Length, MaximumLength;
    AW_PAD64(pad)
    WCHAR *Buffer;
} UNICODE_STRING_;

/* PEB_LDR_DATA (x64): 0x58 bytes */
typedef struct {
    uint32_t Length;
    uint8_t Initialized, pad[3];
    void *SsHandle;
    LIST_ENTRY_ InLoadOrderModuleList;           /* 0x10 */
    LIST_ENTRY_ InMemoryOrderModuleList;         /* 0x20 */
    LIST_ENTRY_ InInitializationOrderModuleList; /* 0x30 */
    void *EntryInProgress;                       /* 0x40 */
    uint8_t ShutdownInProgress, pad2[sizeof(void *) - 1]; /* 0x48 */
    void *ShutdownThreadId;                      /* 0x50 */
} PEB_LDR_DATA_;
_Static_assert(sizeof(PEB_LDR_DATA_) == (AW_X86 ? 0x30 : 0x58), "PEB_LDR_DATA layout");

/* LDR_DATA_TABLE_ENTRY (x64, Windows 10): the fields up to ReferenceCount */
typedef struct {
    LIST_ENTRY_ InLoadOrderLinks;           /* 0x00 */
    LIST_ENTRY_ InMemoryOrderLinks;         /* 0x10 */
    LIST_ENTRY_ InInitializationOrderLinks; /* 0x20 */
    void *DllBase;                          /* 0x30 */
    void *EntryPoint;                       /* 0x38 */
    uint32_t SizeOfImage;                   /* 0x40 */
    AW_PAD64(pad0)
    UNICODE_STRING_ FullDllName;            /* 0x48 */
    UNICODE_STRING_ BaseDllName;            /* 0x58 */
    uint32_t Flags;                         /* 0x68 */
    uint16_t ObsoleteLoadCount;             /* 0x6c */
    uint16_t TlsIndex;                      /* 0x6e */
    LIST_ENTRY_ HashLinks;                  /* 0x70 */
    uint32_t TimeDateStamp;                 /* 0x80 */
    AW_PAD64(pad1)
    uint8_t rest1[AW_X86 ? 0x80 - 0x48 : 0xf8 - 0x88]; /* activation context .. MappingInfoIndexNode */
    void *OriginalBase;                     /* 0xf8 */
    LONGLONG LoadTime;                      /* 0x100 */
    uint32_t BaseNameHashValue;             /* 0x108 */
    uint32_t LoadReason;                    /* 0x10c */
    uint32_t ImplicitPathOptions;           /* 0x110 */
    uint32_t ReferenceCount;                /* 0x114 */
    uint8_t rest2[8];
} LDR_ENTRY_;
_Static_assert(offsetof(LDR_ENTRY_, DllBase) == (AW_X86 ? 0x18 : 0x30), "LDR_DATA_TABLE_ENTRY.DllBase");
_Static_assert(offsetof(LDR_ENTRY_, FullDllName) == (AW_X86 ? 0x24 : 0x48), "LDR_DATA_TABLE_ENTRY.FullDllName");
_Static_assert(offsetof(LDR_ENTRY_, OriginalBase) == (AW_X86 ? 0x80 : 0xf8), "LDR_DATA_TABLE_ENTRY.OriginalBase");
_Static_assert(offsetof(LDR_ENTRY_, BaseNameHashValue) == (AW_X86 ? 0x90 : 0x108), "LDR_DATA_TABLE_ENTRY.BaseNameHashValue");
_Static_assert(sizeof(LDR_ENTRY_) == (AW_X86 ? 0xa8 : 0x120), "LDR_DATA_TABLE_ENTRY size");

#define LDRP_IMAGE_DLL 0x4
#define LDRP_ENTRY_PROCESSED 0x4000
#define LDRP_PROCESS_ATTACH_CALLED 0x80000

static PEB_LDR_DATA_ ldr;
static pthread_mutex_t ldr_lock = PTHREAD_MUTEX_INITIALIZER;
static int ldr_ready;

static void list_init(LIST_ENTRY_ *h) { h->Flink = h->Blink = h; }

static void list_append(LIST_ENTRY_ *h, LIST_ENTRY_ *e)
{
    e->Flink = h;
    e->Blink = h->Blink;
    h->Blink->Flink = e;
    h->Blink = e;
}

static void list_prepend(LIST_ENTRY_ *h, LIST_ENTRY_ *e)
{
    e->Blink = h;
    e->Flink = h->Flink;
    h->Flink->Blink = e;
    h->Flink = e;
}

static void list_unlink(LIST_ENTRY_ *e)
{
    if (!e->Flink)
        return;
    e->Blink->Flink = e->Flink;
    e->Flink->Blink = e->Blink;
    e->Flink = e->Blink = NULL;
}

/* ldr_lock held */
static void ensure_init(void)
{
    if (ldr_ready)
        return;
    ldr.Length = sizeof ldr;
    ldr.Initialized = 1;
    list_init(&ldr.InLoadOrderModuleList);
    list_init(&ldr.InMemoryOrderModuleList);
    list_init(&ldr.InInitializationOrderModuleList);
    ldr_ready = 1;
}

static LDR_ENTRY_ *find_entry(const void *base)
{
    for (LIST_ENTRY_ *e = ldr.InLoadOrderModuleList.Flink; e != &ldr.InLoadOrderModuleList; e = e->Flink) {
        LDR_ENTRY_ *x = (LDR_ENTRY_ *)e;
        if (x->DllBase == base)
            return x;
    }
    return NULL;
}

/* x65599 hash of the upper-cased base name (RtlHashUnicodeString, HASH_STRING_ALGORITHM_X65599) */
static uint32_t name_hash(const WCHAR *s, size_t n)
{
    uint32_t h = 0;
    for (size_t i = 0; i < n; i++) {
        WCHAR c = s[i];
        if (c >= 'a' && c <= 'z')
            c -= 32;
        h = h * 65599u + c;
    }
    return h;
}

static LDR_ENTRY_ *make_entry(void *base, uint32_t size, void *entry, const char *winpath)
{
    LDR_ENTRY_ *x = calloc(1, sizeof *x);
    WCHAR *full = aw_u2w(winpath, -1);
    if (!x || !full) {
        free(x);
        free(full);
        return NULL;
    }
    size_t n = aw_wcslen(full), b = n;
    while (b > 0 && full[b - 1] != '\\' && full[b - 1] != '/')
        b--;
    x->DllBase = base;
    x->EntryPoint = entry;
    x->SizeOfImage = size;
    x->FullDllName = (UNICODE_STRING_){.Length = (uint16_t)(n * 2), .MaximumLength = (uint16_t)(n * 2 + 2), .Buffer = full};
    x->BaseDllName = (UNICODE_STRING_){.Length = (uint16_t)((n - b) * 2), .MaximumLength = (uint16_t)((n - b) * 2 + 2), .Buffer = full + b};
    x->Flags = LDRP_IMAGE_DLL | LDRP_ENTRY_PROCESSED | LDRP_PROCESS_ATTACH_CALLED;
    x->ObsoleteLoadCount = 0xffff;
    x->ReferenceCount = 1;
    x->OriginalBase = base;
    x->BaseNameHashValue = name_hash(full + b, n - b);
    list_init(&x->HashLinks);
    return x;
}

/* ---- LdrRegisterDllNotification ------------------------------------------------------- */
/* Callbacks run after a DLL is added to the lists (LDR_DLL_NOTIFICATION_REASON_LOADED) and after
 * it is removed (UNLOADED), outside the list lock, on the thread that loads or unloads it. */
typedef void(WINAPI *dll_notify_fn)(uint32_t reason, const void *data, void *ctx);
typedef struct notify {
    struct notify *next;
    dll_notify_fn fn;
    void *ctx;
} NOTIFY;
static NOTIFY *notifies;
static pthread_mutex_t notify_lock = PTHREAD_MUTEX_INITIALIZER;

static void notify_all(uint32_t reason, const LDR_ENTRY_ *x)
{
    if (!notifies || !x)
        return;
    struct {
        uint32_t Flags, pad;
        const UNICODE_STRING_ *FullDllName, *BaseDllName;
        void *DllBase;
        uint32_t SizeOfImage, pad2;
    } data = {0, 0, &x->FullDllName, &x->BaseDllName, x->DllBase, x->SizeOfImage, 0};
    NOTIFY copy[32];
    int n = 0;
    pthread_mutex_lock(&notify_lock);
    for (NOTIFY *k = notifies; k && n < 32; k = k->next)
        copy[n++] = *k;
    pthread_mutex_unlock(&notify_lock);
    for (int i = 0; i < n; i++)
        copy[i].fn(reason, &data, copy[i].ctx);
}

API(ntdll, LONG, LdrRegisterDllNotification, (ULONG flags, void *fn, void *ctx, void **cookie))
{
    if (flags || !fn || !cookie)
        return (LONG)0xC000000Du; /* STATUS_INVALID_PARAMETER */
    NOTIFY *k = malloc(sizeof *k);
    if (!k)
        return (LONG)0xC0000017u; /* STATUS_NO_MEMORY */
    k->fn = (dll_notify_fn)fn;
    k->ctx = ctx;
    pthread_mutex_lock(&notify_lock);
    NOTIFY **p = &notifies;
    while (*p)
        p = &(*p)->next;
    k->next = NULL;
    *p = k;
    pthread_mutex_unlock(&notify_lock);
    *cookie = k;
    return 0;
}

API(ntdll, LONG, LdrUnregisterDllNotification, (void *cookie))
{
    pthread_mutex_lock(&notify_lock);
    for (NOTIFY **p = &notifies; *p; p = &(*p)->next)
        if (*p == cookie) {
            NOTIFY *k = *p;
            *p = k->next;
            pthread_mutex_unlock(&notify_lock);
            free(k);
            return 0;
        }
    pthread_mutex_unlock(&notify_lock);
    return (LONG)0xC0000135u; /* STATUS_DLL_NOT_FOUND */
}

/* ---- snapshot of the load-order list (toolhelp, psapi) -------------------------------------- */
int aw_ldr_snapshot(aw_ldr_mod *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&ldr_lock);
    ensure_init();
    for (LIST_ENTRY_ *e = ldr.InLoadOrderModuleList.Flink; e != &ldr.InLoadOrderModuleList; e = e->Flink) {
        const LDR_ENTRY_ *x = (const LDR_ENTRY_ *)e;
        if (n < max && out) {
            aw_ldr_mod *m = &out[n];
            m->base = x->DllBase;
            m->size = x->SizeOfImage;
            size_t fl = x->FullDllName.Length / 2, bl = x->BaseDllName.Length / 2;
            if (fl > 259)
                fl = 259;
            if (bl > 255)
                bl = 255;
            memcpy(m->path, x->FullDllName.Buffer, fl * 2);
            m->path[fl] = 0;
            memcpy(m->name, x->BaseDllName.Buffer, bl * 2);
            m->name[bl] = 0;
        }
        n++;
    }
    pthread_mutex_unlock(&ldr_lock);
    return n;
}

/* Adds a module to the lists (no-op if its base is already listed). `is_exe` puts it first and keeps
 * it out of the initialization-order list. Returns the new entry (NULL if it was listed already). */
static LDR_ENTRY_ *ldr_add(void *base, uint32_t size, void *entry, const char *winpath, int is_exe)
{
    LDR_ENTRY_ *added = NULL;
    pthread_mutex_lock(&ldr_lock);
    ensure_init();
    if (!find_entry(base)) {
        LDR_ENTRY_ *x = make_entry(base, size, entry, winpath);
        added = x;
        if (x) {
            if (is_exe) {
                x->Flags &= ~(uint32_t)LDRP_IMAGE_DLL;
                list_prepend(&ldr.InLoadOrderModuleList, &x->InLoadOrderLinks);
                list_prepend(&ldr.InMemoryOrderModuleList, &x->InMemoryOrderLinks);
            } else {
                list_append(&ldr.InLoadOrderModuleList, &x->InLoadOrderLinks);
                list_append(&ldr.InMemoryOrderModuleList, &x->InMemoryOrderLinks);
                list_append(&ldr.InInitializationOrderModuleList, &x->InInitializationOrderLinks);
            }
        }
    }
    pthread_mutex_unlock(&ldr_lock);
    return added;
}

void aw_ldr_add_module(void *base, uint32_t size, void *entry, const char *winpath)
{
    notify_all(1, ldr_add(base, size, entry, winpath, 0)); /* LDR_DLL_NOTIFICATION_REASON_LOADED */
}

/* The entry is unlinked but not freed: a thread walking the list may still be reading it. */
void aw_ldr_remove_module(const void *base)
{
    LDR_ENTRY_ *gone = NULL;
    pthread_mutex_lock(&ldr_lock);
    if (ldr_ready) {
        LDR_ENTRY_ *x = find_entry(base);
        if (x) {
            list_unlink(&x->InLoadOrderLinks);
            list_unlink(&x->InMemoryOrderLinks);
            list_unlink(&x->InInitializationOrderLinks);
            gone = x;
        }
    }
    pthread_mutex_unlock(&ldr_lock);
    notify_all(2, gone); /* LDR_DLL_NOTIFICATION_REASON_UNLOADED; the entry is never freed */
}

extern DWORD WINAPI __aw_kernel32_GetModuleFileNameA(HMODULE h, char *buf, DWORD n);

/* Startup (start.c, after kernel32's init and before any DllMain): the exe, then ntdll and
 * kernel32 (which kernel32.c's fakes add as they are created), as early in the lists as on
 * Windows. Returns the PEB_LDR_DATA for PEB.Ldr. */
void *aw_ldr_init(void)
{
    const aw_module *exe = aw_mod_get(0);
    char path[4096];
    if (!__aw_kernel32_GetModuleFileNameA((HMODULE)(uintptr_t)exe->base, path, sizeof path))
        snprintf(path, sizeof path, "C:\\%s", exe->name ? exe->name : "program.exe");
    ldr_add((void *)(uintptr_t)exe->base, exe->size, (void *)(uintptr_t)(exe->base + exe->entry_rva), path, 1);
    aw_fake_load("ntdll.dll");
    aw_fake_load("kernel32.dll");
    pthread_mutex_lock(&ldr_lock);
    ensure_init();
    pthread_mutex_unlock(&ldr_lock);
    return &ldr;
}
