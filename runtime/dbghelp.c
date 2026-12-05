/* dbghelp: the parts of the symbol handler that can be served without a PDB.
 *
 * The relinked image keeps every module's PE export directory in memory, and PEB.Ldr lists every
 * module (embedded DLLs and the runtime's system modules). SymFromAddr therefore resolves an
 * address to the nearest exported symbol of the module that contains it, with the displacement.
 * There are no private symbols, line numbers, stack unwinding data or minidumps: StackWalk64 and
 * MiniDumpWriteDump fail with ERROR_NOT_SUPPORTED, SymFunctionTableAccess64 returns no table.
 * SymInitialize/SymCleanup are bookkeeping (the process is assumed live, as with deferred loads). */
#include "aw.h"
#include <pthread.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_SUPPORTED 50
#define ERR_NOT_FOUND 1168

typedef struct {
    DWORD SizeOfStruct, TypeIndex;
    ULONGLONG Reserved[2];
    DWORD Index, Size;
    ULONGLONG ModBase;
    DWORD Flags;
    ULONGLONG Value, Address;
    DWORD Register, Scope, Tag, NameLen, MaxNameLen;
    char Name[1];
} SYMBOL_INFO_L;

typedef struct {
    DWORD SizeOfStruct;
    ULONGLONG Address;
    DWORD Size, Flags, MaxNameLength;
    char Name[1];
} IMAGEHLP_SYMBOL64_L;
_Static_assert(sizeof(SYMBOL_INFO_L) == 88 && sizeof(IMAGEHLP_SYMBOL64_L) == 32, "dbghelp symbol layouts");

typedef struct list_entry {
    struct list_entry *Flink, *Blink;
} LIST_ENTRY_L;

/* the fields of LDR_DATA_TABLE_ENTRY used here */
typedef struct {
    LIST_ENTRY_L InLoadOrderLinks;
    LIST_ENTRY_L InMemoryOrderLinks;
    LIST_ENTRY_L InInitOrderLinks;
    void *DllBase;
    void *EntryPoint;
    DWORD SizeOfImage, pad;
} LDR_ENTRY_HEAD;

#define SYMOPT_UNDNAME 0x2

static DWORD sym_options = SYMOPT_UNDNAME;
static pthread_mutex_t sym_lock = PTHREAD_MUTEX_INITIALIZER;
static DWORD sym_processes;

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static void *peb_ptr(void)
{
    void *peb;
    __asm__ volatile("mov %%" AW_TEB_SEG ":" AW_STR(AW_TEB_PEB) ", %0" : "=r"(peb));
    return peb;
}

/* First LDR_DATA_TABLE_ENTRY of PEB.Ldr whose [DllBase, DllBase+SizeOfImage) holds addr; NULL if
 * none. The walk is bounded and reads only the stable head/tail fields. */
static LDR_ENTRY_HEAD *module_for(uint64_t addr, uint64_t *base_out)
{
    void *peb = peb_ptr();
    if (!peb)
        return NULL;
    void *ldr = *(void **)((char *)peb + AW_PEB_LDR);
    if (!ldr)
        return NULL;
    LIST_ENTRY_L *head = (LIST_ENTRY_L *)((char *)ldr + 8 + sizeof(void *)); /* InLoadOrderModuleList: 0x10 (x86 0x0c) */
    LIST_ENTRY_L *e = head->Flink;
    for (int i = 0; e && e != head && i < 4096; i++) {
        LDR_ENTRY_HEAD *m = (LDR_ENTRY_HEAD *)e;
        uint64_t base = (uint64_t)(uintptr_t)m->DllBase;
        uint64_t size = m->SizeOfImage;
        if (base && addr >= base && (size == 0 || addr < base + size)) {
            if (base_out)
                *base_out = base;
            return m;
        }
        e = e->Flink;
    }
    return NULL;
}

/* Nearest named export at or below `rva`; name is copied into out. Returns 1 on a hit. */
static int export_below(uint64_t base, uint32_t rva, char *out, size_t cap, uint32_t *sym_rva)
{
    const uint8_t *img = (const uint8_t *)(uintptr_t)base;
    if (rd16(img) != 0x5A4D) /* MZ */
        return 0;
    uint32_t pe = rd32(img + 0x3c);
    if (pe + 24 + 116 > 0x10000000u || memcmp(img + pe, "PE\0\0", 4))
        return 0;
    const uint8_t *opt = img + pe + 24;
    uint32_t magic = rd16(opt);
    if (magic != 0x20B && magic != 0x10B) /* PE32+ / PE32 */
        return 0;
    uint32_t ndirs = rd32(opt + (magic == 0x20B ? 108 : 92));
    if (!ndirs)
        return 0;
    uint32_t erva = rd32(opt + (magic == 0x20B ? 112 : 96));
    if (!erva)
        return 0;
    const uint8_t *ed = img + erva;
    uint32_t nfuncs = rd32(ed + 20), nnames = rd32(ed + 24);
    uint32_t afuncs = rd32(ed + 28), anames = rd32(ed + 32), aords = rd32(ed + 36);
    if (!nnames || !nfuncs)
        return 0;
    uint32_t best = 0;
    const char *best_name = NULL;
    for (uint32_t i = 0; i < nnames; i++) {
        uint16_t ord = rd16(img + aords + 2u * i);
        if (ord >= nfuncs)
            continue;
        uint32_t frva = rd32(img + afuncs + 4u * ord);
        if (!frva || frva > rva || frva < best)
            continue;
        best = frva;
        best_name = (const char *)(img + anames + rd32(img + anames + 4u * i));
    }
    if (!best_name)
        return 0;
    snprintf(out, cap, "%s", best_name);
    *sym_rva = best;
    return 1;
}

API(dbghelp, BOOL, SymInitialize, (HANDLE process, const char *search_path, BOOL invade))
{
    (void)search_path;
    (void)invade; /* no PDBs to load */
    if (!process)
        return (aw_set_last_error(ERR_INVALID_HANDLE), FALSE);
    pthread_mutex_lock(&sym_lock);
    sym_processes++;
    pthread_mutex_unlock(&sym_lock);
    return TRUE;
}

API(dbghelp, BOOL, SymCleanup, (HANDLE process))
{
    (void)process;
    pthread_mutex_lock(&sym_lock);
    if (sym_processes)
        sym_processes--;
    pthread_mutex_unlock(&sym_lock);
    return TRUE;
}

API(dbghelp, DWORD, SymSetOptions, (DWORD options))
{
    pthread_mutex_lock(&sym_lock);
    DWORD old = sym_options;
    sym_options = options;
    pthread_mutex_unlock(&sym_lock);
    return old;
}

API(dbghelp, DWORD, SymGetOptions, (void))
{
    pthread_mutex_lock(&sym_lock);
    DWORD v = sym_options;
    pthread_mutex_unlock(&sym_lock);
    return v;
}

API(dbghelp, BOOL, SymFromAddr, (HANDLE process, uint64_t addr, uint64_t *displacement, SYMBOL_INFO_L *sym))
{
    if (!process || !sym) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    uint64_t base = 0;
    LDR_ENTRY_HEAD *m = module_for(addr, &base);
    if (!m) {
        aw_set_last_error(ERR_NOT_FOUND);
        return FALSE;
    }
    char name[512];
    uint32_t srva = 0;
    if (!export_below(base, (uint32_t)(addr - base), name, sizeof name, &srva)) {
        aw_set_last_error(ERR_NOT_FOUND);
        return FALSE;
    }
    if (displacement)
        *displacement = addr - (base + srva);
    sym->ModBase = base;
    sym->Value = base + srva;
    sym->Address = addr;
    sym->Flags = 0;
    sym->Index = 0;
    sym->Size = 0;
    sym->Register = 0;
    sym->Scope = 0;
    sym->Tag = 0;
    DWORD max = sym->MaxNameLen ? sym->MaxNameLen : 256;
    DWORD n = (DWORD)strlen(name);
    if (n >= max)
        n = max - 1;
    memcpy(sym->Name, name, n);
    sym->Name[n] = 0;
    sym->NameLen = n;
    aw_set_last_error(0);
    return TRUE;
}

API(dbghelp, BOOL, SymGetSymFromAddr64,
    (HANDLE process, uint64_t addr, uint64_t *displacement, IMAGEHLP_SYMBOL64_L *sym))
{
    if (!process || !sym) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    uint8_t buf[sizeof(SYMBOL_INFO_L) + 512];
    SYMBOL_INFO_L *si = (SYMBOL_INFO_L *)buf;
    memset(buf, 0, sizeof buf);
    si->SizeOfStruct = sizeof *si;
    si->MaxNameLen = 512;
    uint64_t disp = 0;
    if (!__aw_dbghelp_SymFromAddr(process, addr, &disp, si)) {
        aw_set_last_error(ERR_NOT_FOUND);
        return FALSE;
    }
    if (displacement)
        *displacement = disp;
    DWORD max = sym->MaxNameLength ? sym->MaxNameLength : 256;
    DWORD n = si->NameLen;
    if (n >= max)
        n = max - 1;
    memcpy(sym->Name, si->Name, n);
    sym->Name[n] = 0;
    sym->Address = addr;
    sym->Size = 0;
    sym->Flags = 0;
    return TRUE;
}

API(dbghelp, uint64_t, SymGetModuleBase64, (HANDLE process, uint64_t addr))
{
    if (!process)
        return (aw_set_last_error(ERR_INVALID_HANDLE), (uint64_t)0);
    uint64_t base = 0;
    if (!module_for(addr, &base))
        return (aw_set_last_error(ERR_NOT_FOUND), (uint64_t)0);
    return base;
}

API(dbghelp, void *, SymFunctionTableAccess64, (HANDLE process, uint64_t addr))
{
    (void)process;
    (void)addr;
    return NULL; /* the runtime does not expose a function table for the walker */
}

API(dbghelp, BOOL, StackWalk64,
    (DWORD machine, HANDLE process, HANDLE thread, void *frame, void *context, void *read_memory, void *function_table,
     void *get_module_base, void *translate_address))
{
    (void)machine;
    (void)process;
    (void)thread;
    (void)frame;
    (void)context;
    (void)read_memory;
    (void)function_table;
    (void)get_module_base;
    (void)translate_address;
    return (aw_set_last_error(ERR_NOT_SUPPORTED), FALSE);
}

API(dbghelp, BOOL, MiniDumpWriteDump,
    (HANDLE process, DWORD pid, HANDLE file, int type, const void *exception, const void *user, const void *callback))
{
    (void)process;
    (void)pid;
    (void)file;
    (void)type;
    (void)exception;
    (void)user;
    (void)callback;
    return (aw_set_last_error(ERR_NOT_SUPPORTED), FALSE);
}
