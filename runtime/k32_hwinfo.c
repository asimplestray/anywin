/* kernel32: hardware topology and memory size from /sys and /proc: logical processor information
 * (cores, caches, packages, NUMA nodes), the highest NUMA node number and the installed memory.
 *
 * Processor masks are the 64-bit mask of processor group 0, so only logical processors 0..63 are
 * described; a machine with more reports the first 64 (anywin presents a single processor group). */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <sched.h>
#include <unistd.h>

#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_INVALID_PARAMETER 87

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

/* ---- small /sys readers ---- */
static int read_text(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        buf[--n] = 0;
    return 0;
}

/* "0-3,8,10-11" to a bit mask of processors 0..63 */
static uint64_t parse_cpulist(const char *s)
{
    uint64_t m = 0;
    while (*s) {
        char *end;
        long a = strtol(s, &end, 10);
        if (end == s)
            break;
        long b = a;
        if (*end == '-')
            b = strtol(end + 1, &end, 10);
        for (long i = a; i <= b && i < 64; i++)
            if (i >= 0)
                m |= 1ull << i;
        if (*end != ',')
            break;
        s = end + 1;
    }
    return m;
}

static uint64_t cpulist_file(const char *path)
{
    char b[512];
    return read_text(path, b, sizeof b) == 0 ? parse_cpulist(b) : 0;
}

/* "32K", "1024K", "8M" to bytes */
static uint32_t parse_size(const char *s)
{
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (*end == 'K' || *end == 'k')
        v <<= 10;
    else if (*end == 'M' || *end == 'm')
        v <<= 20;
    else if (*end == 'G' || *end == 'g')
        v <<= 30;
    return (uint32_t)v;
}

/* ---- SYSTEM_LOGICAL_PROCESSOR_INFORMATION (32 bytes on x64, 24 on x86) ---- */
enum { RelCore = 0, RelNuma = 1, RelCache = 2, RelPackage = 3 };
typedef struct {
    ULONG_PTR mask;
    DWORD relationship;
    AW_PAD64(pad)
    union {
        struct { BYTE flags; } core;
        struct { DWORD node; } numa;
        struct { BYTE level, assoc; WORD line; DWORD size; DWORD type; } cache; /* 0 unified, 1 instr, 2 data, 3 trace */
        ULONGLONG reserved[2];
    } u;
} SLPI;
_Static_assert(sizeof(SLPI) == (AW_X86 ? 24 : 32), "SYSTEM_LOGICAL_PROCESSOR_INFORMATION size");

static SLPI *tab;
static size_t tab_n;
static pthread_once_t tab_once = PTHREAD_ONCE_INIT;

static void add(SLPI e)
{
    SLPI *n = realloc(tab, (tab_n + 1) * sizeof *tab);
    if (!n)
        return;
    tab = n;
    tab[tab_n++] = e;
}

static int mask_seen(uint64_t mask, DWORD rel, int level, int type)
{
    for (size_t i = 0; i < tab_n; i++)
        if (tab[i].mask == mask && tab[i].relationship == rel &&
            (rel != RelCache || (tab[i].u.cache.level == level && (int)tab[i].u.cache.type == type)))
            return 1;
    return 0;
}

static uint64_t online_mask(void)
{
    uint64_t m = cpulist_file("/sys/devices/system/cpu/online");
    if (!m) { /* no /sys: use the processors this process may run on */
        cpu_set_t cs;
        if (sched_getaffinity(0, sizeof cs, &cs) == 0)
            for (int i = 0; i < 64 && i < CPU_SETSIZE; i++)
                if (CPU_ISSET(i, &cs))
                    m |= 1ull << i;
    }
    if (!m) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        m = n >= 64 ? ~0ull : n > 0 ? (1ull << n) - 1 : 1;
    }
    return m;
}

static void build_table(void)
{
    uint64_t online = online_mask();
    char path[160], b[256];

    /* cores: the processors that share one physical core are one entry */
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(online & (1ull << cpu)))
            continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        uint64_t sib = cpulist_file(path);
        if (!sib) {
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_cpus_list", cpu);
            sib = cpulist_file(path);
        }
        sib = (sib ? sib : 1ull << cpu) & online;
        if (!sib)
            sib = 1ull << cpu;
        if (mask_seen(sib, RelCore, 0, 0))
            continue;
        SLPI e = {.mask = sib, .relationship = RelCore};
        e.u.core.flags = (sib & (sib - 1)) ? 1 : 0; /* LTP_PC_SMT: more than one logical processor */
        add(e);
    }

    /* caches: each distinct (level, type, sharing set) once */
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(online & (1ull << cpu)))
            continue;
        for (int idx = 0; idx < 16; idx++) {
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
            if (read_text(path, b, sizeof b))
                break;
            int level = atoi(b);
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpu, idx);
            if (read_text(path, b, sizeof b))
                break;
            int type = !strcmp(b, "Instruction") ? 1 : !strcmp(b, "Data") ? 2 : !strcmp(b, "Unified") ? 0 : -1;
            if (type < 0)
                continue; /* not a cache the Windows structure can describe */
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, idx);
            uint64_t sh = cpulist_file(path) & online;
            if (!sh)
                sh = 1ull << cpu;
            if (mask_seen(sh, RelCache, level, type))
                continue;
            SLPI e = {.mask = sh, .relationship = RelCache};
            e.u.cache.level = (BYTE)level;
            e.u.cache.type = (DWORD)type;
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, idx);
            e.u.cache.size = read_text(path, b, sizeof b) ? 0 : parse_size(b);
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/coherency_line_size", cpu, idx);
            e.u.cache.line = read_text(path, b, sizeof b) ? 64 : (WORD)atoi(b);
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/ways_of_associativity", cpu, idx);
            int ways = read_text(path, b, sizeof b) ? 0 : atoi(b);
            e.u.cache.assoc = (BYTE)(ways > 255 ? 255 : ways);
            add(e);
        }
    }

    /* NUMA nodes */
    int nodes = 0;
    for (int n = 0; n < 64; n++) {
        snprintf(path, sizeof path, "/sys/devices/system/node/node%d/cpulist", n);
        uint64_t m = cpulist_file(path) & online;
        if (!m)
            continue;
        SLPI e = {.mask = m, .relationship = RelNuma};
        e.u.numa.node = (DWORD)n;
        add(e);
        nodes++;
    }
    if (!nodes) {
        SLPI e = {.mask = online, .relationship = RelNuma};
        add(e);
    }

    /* packages (sockets) */
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(online & (1ull << cpu)))
            continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/package_cpus_list", cpu);
        uint64_t pk = cpulist_file(path);
        if (!pk) {
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_siblings_list", cpu);
            pk = cpulist_file(path);
        }
        pk = (pk ? pk : online) & online;
        if (!pk)
            pk = 1ull << cpu;
        if (mask_seen(pk, RelPackage, 0, 0))
            continue;
        SLPI e = {.mask = pk, .relationship = RelPackage};
        add(e);
    }
}

API(kernel32, BOOL, GetLogicalProcessorInformation, (SLPI * buf, DWORD *len))
{
    if (!len)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    pthread_once(&tab_once, build_table);
    DWORD need = (DWORD)(tab_n * sizeof(SLPI));
    if (!buf || *len < need) {
        *len = need;
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    }
    memcpy(buf, tab, need);
    *len = need;
    return TRUE;
}

/* Highest number among the online NUMA nodes; 0 on a single-node machine or without /sys */
API(kernel32, BOOL, GetNumaHighestNodeNumber, (ULONG * highest))
{
    if (!highest)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char b[256];
    ULONG hi = 0;
    if (read_text("/sys/devices/system/node/online", b, sizeof b) == 0) {
        for (const char *p = b; *p;) {
            char *end;
            long a = strtol(p, &end, 10);
            if (end == p)
                break;
            long z = a;
            if (*end == '-')
                z = strtol(end + 1, &end, 10);
            if (z > (long)hi)
                hi = (ULONG)z;
            if (*end != ',')
                break;
            p = end + 1;
        }
    }
    *highest = hi;
    return TRUE;
}

/* Installed physical memory in KiB. /proc/meminfo reports what the kernel manages, which is the
 * installed memory less firmware and kernel reservations; Windows reads the SMBIOS total instead,
 * so the value is rounded up to a whole MiB. */
API(kernel32, BOOL, GetPhysicallyInstalledSystemMemory, (uint64_t * kb))
{
    if (!kb)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    uint64_t v = 0;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "MemTotal:", 9)) {
            v = strtoull(line + 9, NULL, 10);
            break;
        }
    if (f)
        fclose(f);
    if (!v) {
        long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
        if (pages > 0 && ps > 0)
            v = (uint64_t)pages * (uint64_t)ps / 1024;
    }
    if (!v)
        return fail(50), FALSE; /* ERROR_NOT_SUPPORTED: the size cannot be determined */
    *kb = (v + 1023) / 1024 * 1024;
    return TRUE;
}

/* ---- GetLogicalProcessorInformationEx --------------------------------------------------- */
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX entries: an 8-byte header {Relationship, Size}, then
 *   PROCESSOR_RELATIONSHIP  Flags@8 EfficiencyClass@9 GroupCount@30 GROUP_AFFINITY@32        48 bytes
 *   NUMA_NODE_RELATIONSHIP  NodeNumber@8 GroupCount@30 GROUP_AFFINITY@32                     48 bytes
 *   CACHE_RELATIONSHIP      Level@8 Associativity@9 LineSize@10 CacheSize@12 Type@16
 *                           GroupCount@38 GROUP_AFFINITY@40                                 56 bytes
 *   GROUP_RELATIONSHIP      MaximumGroupCount@8 ActiveGroupCount@10, then one
 *                           PROCESSOR_GROUP_INFO@32 {MaximumProcessorCount, ActiveProcessorCount,
 *                           Reserved[38], ActiveProcessorMask@+40}                          80 bytes
 * (GROUP_AFFINITY = {Mask, Group, Reserved[3]}, 16 bytes; on x86 the KAFFINITY masks are 4 bytes,
 * GROUP_AFFINITY 12 and the entries 44, 52 and 76 bytes.)  Every entry is zeroed first.  One
 * processor group is presented, so processors past the 64th are not described, as in the non-Ex
 * call above. */
#define REL_CORE 0
#define REL_NUMA 1
#define REL_CACHE 2
#define REL_PACKAGE 3
#define REL_GROUP 4
#define REL_ALL 0xffff
#define KAFF ((DWORD)sizeof(ULONG_PTR)) /* KAFFINITY */
#define REL_ENTRY (40 + KAFF)
#define CACHE_ENTRY (48 + KAFF)
#define GROUP_ENTRY (72 + KAFF)

static uint64_t cpus_mask(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1)
        n = 1;
    if (n > 64)
        n = 64;
    return n >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1);
}

static uint8_t *entry(uint8_t *p, DWORD off, DWORD rel, DWORD size)
{
    uint8_t *e = p + off;
    memset(e, 0, size);
    *(DWORD *)(e + 0) = rel;
    *(DWORD *)(e + 4) = size;
    return e;
}

static void affinity(uint8_t *e, DWORD count_off, uint64_t mask)
{
    *(WORD *)(e + count_off) = 1;            /* GroupCount */
    *(ULONG_PTR *)(e + count_off + 2) = (ULONG_PTR)mask; /* GROUP_AFFINITY.Mask; Group 0 */
}

/* the logical processors of cpu's physical core (its SMT siblings) */
static uint64_t core_mask(int cpu)
{
    char path[96], list[256];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    uint64_t m = read_text(path, list, sizeof list) == 0 ? parse_cpulist(list) : 0;
    return m ? m : 1ull << cpu;
}

/* one entry per physical core, LTP_PC_SMT when it runs more than one logical processor */
static DWORD emit_cores(uint8_t *p, DWORD off)
{
    uint64_t all = cpus_mask(), done = 0;
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(all & (1ull << cpu)) || (done & (1ull << cpu)))
            continue;
        uint64_t m = core_mask(cpu) & all;
        done |= m;
        if (p) {
            uint8_t *e = entry(p, off, REL_CORE, REL_ENTRY);
            e[8] = __builtin_popcountll(m) > 1; /* Flags: LTP_PC_SMT */
            affinity(e, 30, m);
        }
        off += REL_ENTRY;
    }
    return off;
}

static DWORD emit_numa_or_package(uint8_t *p, DWORD off, DWORD rel)
{
    if (p)
        affinity(entry(p, off, rel, REL_ENTRY), 30, cpus_mask()); /* node 0 / one package: every CPU */
    return off + REL_ENTRY;
}

static DWORD emit_group(uint8_t *p, DWORD off)
{
    if (p) {
        uint8_t *e = entry(p, off, REL_GROUP, GROUP_ENTRY);
        uint64_t m = cpus_mask();
        *(WORD *)(e + 8) = 1;                                 /* MaximumGroupCount */
        *(WORD *)(e + 10) = 1;                                /* ActiveGroupCount */
        e[32] = e[33] = (uint8_t)__builtin_popcountll(m);    /* Maximum / ActiveProcessorCount */
        *(ULONG_PTR *)(e + 72) = (ULONG_PTR)m;                /* ActiveProcessorMask */
    }
    return off + GROUP_ENTRY;
}

static int read_num(const char *path, long *v)
{
    char b[64];
    if (read_text(path, b, sizeof b) != 0)
        return 0;
    *v = strtol(b, NULL, 10);
    return 1;
}

/* The caches, from /sys: each distinct (level, type, sharing set) once, walking every CPU's caches. */
static DWORD emit_caches(uint8_t *p, DWORD off)
{
    struct { long level; int type; uint64_t mask; } seen[256];
    int nseen = 0;
    uint64_t all = cpus_mask();
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(all & (1ull << cpu)))
            continue;
        for (int idx = 0; idx < 8; idx++) {
            char path[112], type[32] = {0}, sz[32] = {0}, shared[256] = {0};
            long level = 0, line = 0, ways = 0;
#define CACHE_FILE(name) (snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/" name, cpu, idx), path)
            if (!read_num(CACHE_FILE("level"), &level) || read_text(CACHE_FILE("type"), type, sizeof type) ||
                read_text(CACHE_FILE("size"), sz, sizeof sz) ||
                read_text(CACHE_FILE("shared_cpu_list"), shared, sizeof shared))
                continue;
            read_num(CACHE_FILE("coherency_line_size"), &line);
            read_num(CACHE_FILE("ways_of_associativity"), &ways);
#undef CACHE_FILE
            int ctype = !strcmp(type, "Data") ? 2 : !strcmp(type, "Instruction") ? 1 : 0; /* CacheData / Instruction / Unified */
            uint64_t mask = parse_cpulist(shared) & all;
            if (!mask)
                mask = 1ull << cpu;
            int dup = 0;
            for (int k = 0; k < nseen && !dup; k++)
                dup = seen[k].level == level && seen[k].type == ctype && seen[k].mask == mask;
            if (dup || nseen == (int)(sizeof seen / sizeof *seen))
                continue;
            seen[nseen].level = level;
            seen[nseen].type = ctype;
            seen[nseen].mask = mask;
            nseen++;
            if (p) {
                uint8_t *e = entry(p, off, REL_CACHE, CACHE_ENTRY);
                e[8] = (uint8_t)level;
                e[9] = ways > 0 && ways < 255 ? (uint8_t)ways : 0xFF; /* 0xFF: fully associative */
                *(WORD *)(e + 10) = (WORD)(line > 0 ? line : 64);
                *(DWORD *)(e + 12) = parse_size(sz);
                *(DWORD *)(e + 16) = (DWORD)ctype;
                affinity(e, 38, mask);
            }
            off += CACHE_ENTRY;
        }
    }
    return off;
}

/* Emits every relationship in `rel`; with p == NULL only the size is accumulated. */
static DWORD emit_relations(DWORD rel, uint8_t *p, DWORD off)
{
    if (rel == REL_ALL || rel == REL_CORE)
        off = emit_cores(p, off);
    if (rel == REL_ALL || rel == REL_NUMA)
        off = emit_numa_or_package(p, off, REL_NUMA);
    if (rel == REL_ALL || rel == REL_CACHE)
        off = emit_caches(p, off);
    if (rel == REL_ALL || rel == REL_PACKAGE)
        off = emit_numa_or_package(p, off, REL_PACKAGE);
    if (rel == REL_ALL || rel == REL_GROUP)
        off = emit_group(p, off);
    return off;
}

API(kernel32, BOOL, GetLogicalProcessorInformationEx, (DWORD rel, void *buf, DWORD *len))
{
    if (!len || (rel != REL_ALL && rel > REL_GROUP)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD need = emit_relations(rel, NULL, 0);
    if (!buf || *len < need) {
        *len = need;
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    *len = emit_relations(rel, buf, 0);
    return TRUE;
}
