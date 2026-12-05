/* kernel32: virtual memory (VirtualAlloc / VirtualFree / VirtualLock / VirtualUnlock).
 *
 * An allocation is a PROT_NONE, MAP_NORESERVE mmap of the whole reservation (64 KiB aligned like
 * Windows). Committing a range is mprotect(); decommitting replaces the pages with a fresh
 * PROT_NONE mapping, so they are zero when committed again. The page states (reserved or the
 * Windows protection of a committed page) are kept here, because /proc/self/maps cannot tell a
 * reserved page from a committed PROT_NONE one. VirtualQuery and VirtualProtect (kernel32.c) call
 * aw_vmem_query / aw_vmem_protect first, so they agree with what VirtualAlloc did. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE 0x8000u
#define MEM_RESET 0x80000u
#define MEM_TOP_DOWN 0x100000u
#define MEM_WRITE_WATCH 0x200000u
#define MEM_PHYSICAL 0x400000u
#define MEM_RESET_UNDO 0x1000000u
#define MEM_LARGE_PAGES 0x20000000u
#define MEM_PRIVATE 0x20000u

#define ERR_INVALID_PARAMETER 87
#define ERR_INVALID_ADDRESS 487
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_PRIVILEGE_NOT_HELD 1314
#define ERR_WORKING_SET_QUOTA 1453
#define ERR_NOT_LOCKED 158

#define GRAN 0x10000ul
#define PG ((uintptr_t)4096)

struct valloc {
    uintptr_t base;
    size_t npages;
    DWORD alloc_prot;
    uint16_t *pg; /* 0: reserved; else the Windows protection of the committed page */
};

static struct valloc *vtab;
static size_t vn, vcap;
static pthread_mutex_t vlock = PTHREAD_MUTEX_INITIALIZER;
/* the thread holds vlock: a fault handler on this thread must not wait for it (aw_vmem_guard_fault) */
static __thread int vlock_held;
static void vl_lock(void)
{
    pthread_mutex_lock(&vlock);
    vlock_held = 1;
}
static void vl_unlock(void)
{
    vlock_held = 0;
    pthread_mutex_unlock(&vlock);
}

typedef struct {
    void *BaseAddress, *AllocationBase;
    DWORD AllocationProtect;
#if !AW_X86
    WORD PartitionId; /* x64 layout only */
#endif
    SIZE_T RegionSize;
    DWORD State, Protect, Type;
} MBI;
_Static_assert(sizeof(MBI) == (AW_X86 ? 28 : 48), "MEMORY_BASIC_INFORMATION size");

static int unix_prot(DWORD p)
{
    if (p & ~0x7ffu)
        return -1;
    switch (p & 0xffu) {
    case 0x01: return PROT_NONE;
    case 0x02: return PROT_READ;
    case 0x04:
    case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC;
    case 0x20: return PROT_READ | PROT_EXEC;
    case 0x40:
    case 0x80: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return -1;
    }
}

/* PAGE_GUARD (0x100) pages are PROT_NONE until their first access raises
 * STATUS_GUARD_PAGE_VIOLATION and clears the flag (aw_vmem_guard_fault). Windows refuses
 * PAGE_GUARD together with PAGE_NOACCESS. */
static int unix_prot_g(DWORD p)
{
    int u = unix_prot(p);
    if (u < 0 || !(p & 0x100))
        return u;
    return (p & 0xffu) == 0x01 ? -1 : PROT_NONE;
}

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

/* under vlock */
static struct valloc *find_alloc(uintptr_t a)
{
    for (size_t i = 0; i < vn; i++)
        if (a >= vtab[i].base && a < vtab[i].base + vtab[i].npages * PG)
            return &vtab[i];
    return NULL;
}

/* the allocation holding all of [lo, hi), or NULL */
static struct valloc *find_range(uintptr_t lo, uintptr_t hi)
{
    struct valloc *v = find_alloc(lo);
    return v && hi <= v->base + v->npages * PG ? v : NULL;
}

static int add_alloc(uintptr_t base, size_t npages, DWORD prot)
{
    if (vn == vcap) {
        size_t nc = vcap ? vcap * 2 : 64;
        struct valloc *nt = realloc(vtab, nc * sizeof *nt);
        if (!nt)
            return -1;
        vtab = nt;
        vcap = nc;
    }
    uint16_t *pg = calloc(npages, sizeof *pg);
    if (!pg)
        return -1;
    vtab[vn++] = (struct valloc){base, npages, prot, pg};
    return 0;
}

#if AW_X86
/* x86: Windows places allocations bottom-up, and a program that is not large-address-aware relies on
 * them staying below 2 GB (signed pointer comparisons, tagged pointers). The kernel's default is
 * top-down from 3-4 GB, so the first free, granularity-aligned gap in [LOW_START, LOW_END) is taken
 * from /proc/self/maps. LOW_START leaves the brk heap after the image room to grow. */
#define LOW_START 0x10000000u
#define LOW_END 0x80000000u
static uintptr_t low_gap(size_t len)
{
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    uintptr_t cur = LOW_START;
    char buf[4096];
    size_t have = 0;
    int done = 0;
    for (;;) {
        ssize_t n = read(fd, buf + have, sizeof buf - 1 - have);
        if (n <= 0)
            break;
        have += (size_t)n;
        buf[have] = 0;
        char *line = buf, *nl;
        while ((nl = memchr(line, '\n', have - (size_t)(line - buf)))) {
            unsigned long lo = strtoul(line, &line, 16), hi = strtoul(line + 1, NULL, 16);
            line = nl + 1;
            if (hi <= cur)
                continue;
            if (lo >= cur + len) {
                done = 1;
                break;
            }
            cur = (hi + GRAN - 1) & ~(uintptr_t)(GRAN - 1);
            if (cur + len > LOW_END) {
                done = 1;
                break;
            }
        }
        if (done)
            break;
        have -= (size_t)(line - buf); /* keep the partial last line */
        memmove(buf, line, have);
    }
    close(fd);
    return cur + len <= LOW_END && cur >= LOW_START ? cur : 0;
}

static void *reserve_low(size_t len)
{
    for (int tries = 0; tries < 8; tries++) { /* another thread may take the gap first */
        uintptr_t a = low_gap(len);
        if (!a)
            return NULL;
        void *r = mmap((void *)a, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (r != MAP_FAILED) {
            if ((uintptr_t)r == a)
                return r;
            munmap(r, len); /* kernel without MAP_FIXED_NOREPLACE */
            return NULL;
        }
        if (errno != EEXIST)
            return NULL;
    }
    return NULL;
}
#endif

static void *reserve_range(uintptr_t hint, size_t len)
{
    int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (hint) {
        void *r = mmap((void *)hint, len, PROT_NONE, fl | MAP_FIXED_NOREPLACE, -1, 0);
        if (r == MAP_FAILED)
            return NULL;
        if ((uintptr_t)r != hint) { /* kernel without MAP_FIXED_NOREPLACE: it treated the hint as advice */
            munmap(r, len);
            errno = EEXIST;
            return NULL;
        }
        return r;
    }
#if AW_X86
    void *low = reserve_low(len);
    if (low)
        return low;
#endif
    void *r = mmap(NULL, len + GRAN, PROT_NONE, fl, -1, 0);
    if (r == MAP_FAILED)
        return NULL;
    uintptr_t a = ((uintptr_t)r + GRAN - 1) & ~(GRAN - 1);
    if (a > (uintptr_t)r)
        munmap(r, a - (uintptr_t)r);
    uintptr_t end = a + len, rend = (uintptr_t)r + len + GRAN;
    if (rend > end)
        munmap((void *)end, rend - end);
    return (void *)a;
}

API(kernel32, void *, VirtualAlloc, (void *addr, SIZE_T size, DWORD type, DWORD prot))
{
    uintptr_t a = (uintptr_t)addr;
    int up = unix_prot_g(prot);
    if (!size || up < 0 || !(type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET)) ||
        (type & MEM_RESET && type & ~(MEM_RESET | MEM_RESET_UNDO)) ||
        (type & ~(MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN | MEM_WRITE_WATCH | MEM_PHYSICAL |
                  MEM_RESET_UNDO | MEM_LARGE_PAGES)) ||
        a + size < a || size > (1ull << 46))
        return failp(ERR_INVALID_PARAMETER);
    if (type & MEM_LARGE_PAGES)
        return failp(ERR_PRIVILEGE_NOT_HELD);
    if (type & MEM_PHYSICAL)
        return failp(ERR_INVALID_PARAMETER);

    vl_lock();
    void *ret = NULL;
    if (type & MEM_RESET) {
        uintptr_t lo = a & ~(PG - 1), hi = (a + size + PG - 1) & ~(PG - 1);
        struct valloc *v = find_range(lo, hi);
        int ok = v != NULL;
        for (uintptr_t p = lo; ok && p < hi; p += PG)
            ok = v->pg[(p - v->base) / PG] != 0;
        if (!ok)
            fail(ERR_INVALID_ADDRESS);
        else {
            madvise((void *)lo, hi - lo, MADV_DONTNEED);
            ret = (void *)lo;
        }
        vl_unlock();
        return ret;
    }
    if (!(type & MEM_RESERVE) && a) { /* commit inside an existing reservation */
        uintptr_t lo = a & ~(PG - 1), hi = (a + size + PG - 1) & ~(PG - 1);
        struct valloc *v = find_range(lo, hi);
        if (!v) {
            fail(ERR_INVALID_ADDRESS);
        } else if (mprotect((void *)lo, hi - lo, up) != 0) {
            fail(errno == ENOMEM ? ERR_NOT_ENOUGH_MEMORY : aw_errno_to_win(errno));
        } else {
            for (uintptr_t p = lo; p < hi; p += PG)
                v->pg[(p - v->base) / PG] = (uint16_t)(prot & 0x7ff);
            ret = (void *)lo;
        }
        vl_unlock();
        return ret;
    }
    /* reserve (optionally commit) a new region */
    uintptr_t base = a & ~(GRAN - 1);
    uintptr_t end = (a + size + PG - 1) & ~(PG - 1);
    if (!a)
        end = (size + PG - 1) & ~(PG - 1);
    size_t len = a ? end - base : end;
    void *r = reserve_range(base, len);
    if (!r) {
        fail(a ? ERR_INVALID_ADDRESS : ERR_NOT_ENOUGH_MEMORY);
    } else if (add_alloc((uintptr_t)r, len / PG, prot) != 0) {
        munmap(r, len);
        fail(ERR_NOT_ENOUGH_MEMORY);
    } else {
        struct valloc *v = &vtab[vn - 1];
        ret = r;
        if (type & MEM_COMMIT) {
            if (mprotect(r, len, up) != 0) {
                fail(ERR_NOT_ENOUGH_MEMORY);
                munmap(r, len);
                free(v->pg);
                *v = vtab[--vn];
                ret = NULL;
            } else {
                for (size_t i = 0; i < v->npages; i++)
                    v->pg[i] = (uint16_t)(prot & 0x7ff);
            }
        }
    }
    vl_unlock();
    return ret;
}

API(kernel32, BOOL, VirtualFree, (void *addr, SIZE_T size, DWORD type))
{
    uintptr_t a = (uintptr_t)addr;
    BOOL ok = FALSE;
    if (type != MEM_RELEASE && type != MEM_DECOMMIT) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    vl_lock();
    struct valloc *v = find_alloc(a);
    if (!v) {
        aw_set_last_error(ERR_INVALID_ADDRESS);
    } else if (type == MEM_RELEASE) {
        if (size || a != v->base) {
            aw_set_last_error(ERR_INVALID_PARAMETER);
        } else {
            munmap((void *)v->base, v->npages * PG);
            free(v->pg);
            *v = vtab[--vn];
            ok = TRUE;
        }
    } else {
        uintptr_t lo = a & ~(PG - 1), hi;
        if (!size && a == v->base)
            size = v->npages * PG;
        hi = (a + size + PG - 1) & ~(PG - 1);
        if (!size) {
            aw_set_last_error(ERR_INVALID_PARAMETER);
        } else if (a + size < a || hi > v->base + v->npages * PG) {
            aw_set_last_error(ERR_INVALID_ADDRESS);
        } else if (mmap((void *)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1,
                        0) == MAP_FAILED) {
            aw_set_last_error(aw_errno_to_win(errno));
        } else {
            for (uintptr_t p = lo; p < hi; p += PG)
                v->pg[(p - v->base) / PG] = 0;
            ok = TRUE;
        }
    }
    vl_unlock();
    return ok;
}

API(kernel32, BOOL, VirtualLock, (void *addr, SIZE_T size))
{
    uintptr_t lo = (uintptr_t)addr & ~(PG - 1), hi = ((uintptr_t)addr + size + PG - 1) & ~(PG - 1);
    if (!size) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    vl_lock();
    struct valloc *v = find_range(lo, hi);
    int ok = 1;
    if (v)
        for (uintptr_t p = lo; ok && p < hi; p += PG)
            ok = v->pg[(p - v->base) / PG] != 0;
    vl_unlock();
    if (!ok) {
        aw_set_last_error(ERR_INVALID_ADDRESS);
        return FALSE;
    }
    /* memory not from VirtualAlloc (heap, image) is locked the same way */
    if (mlock((void *)lo, hi - lo) != 0) {
        aw_set_last_error(errno == ENOMEM ? ERR_INVALID_ADDRESS : ERR_WORKING_SET_QUOTA);
        return FALSE;
    }
    return TRUE;
}

API(kernel32, BOOL, VirtualUnlock, (void *addr, SIZE_T size))
{
    uintptr_t lo = (uintptr_t)addr & ~(PG - 1), hi = ((uintptr_t)addr + size + PG - 1) & ~(PG - 1);
    if (!size) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (munlock((void *)lo, hi - lo) != 0) {
        aw_set_last_error(errno == ENOMEM ? ERR_INVALID_ADDRESS : aw_errno_to_win(errno));
        return FALSE;
    }
    return TRUE;
}

/* ---- hooks for VirtualQuery / VirtualProtect in kernel32.c --------------------- */
/* nonzero (and *out filled) when addr lies in a VirtualAlloc allocation */
int aw_vmem_query(uintptr_t addr, void *out)
{
    MBI *m = out;
    vl_lock();
    struct valloc *v = find_alloc(addr);
    if (!v) {
        vl_unlock();
        return 0;
    }
    /* as on Windows, the region starts at the page holding addr and runs forward over pages
     * with the same state (stack scanners take BaseAddress + RegionSize as the region's end) */
    size_t i = (addr - v->base) / PG, lo = i, hi = i;
    uint16_t st = v->pg[i];
    while (hi + 1 < v->npages && v->pg[hi + 1] == st)
        hi++;
    memset(m, 0, sizeof *m);
    m->BaseAddress = (void *)(v->base + lo * PG);
    m->AllocationBase = (void *)v->base;
    m->AllocationProtect = v->alloc_prot;
    m->RegionSize = (hi - lo + 1) * PG;
    m->State = st ? MEM_COMMIT : MEM_RESERVE;
    m->Protect = st;
    m->Type = MEM_PRIVATE;
    vl_unlock();
    return 1;
}

/* -1: not a VirtualAlloc address (caller handles it); 0: failed (last error set); 1: done */
int aw_vmem_protect(uintptr_t addr, size_t size, DWORD prot, DWORD *old)
{
    vl_lock();
    struct valloc *v = find_alloc(addr);
    if (!v) {
        vl_unlock();
        return -1;
    }
    int up = unix_prot_g(prot), res = 0;
    uintptr_t lo = addr & ~(PG - 1), hi = (addr + size + PG - 1) & ~(PG - 1);
    if (up < 0 || !size || addr + size < addr) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
    } else if (hi > v->base + v->npages * PG) {
        aw_set_last_error(ERR_INVALID_ADDRESS);
    } else {
        int ok = 1;
        for (uintptr_t p = lo; ok && p < hi; p += PG)
            ok = v->pg[(p - v->base) / PG] != 0;
        if (!ok) {
            aw_set_last_error(ERR_INVALID_ADDRESS);
        } else if (mprotect((void *)lo, hi - lo, up) != 0) {
            aw_set_last_error(aw_errno_to_win(errno));
        } else {
            if (old)
                *old = v->pg[(lo - v->base) / PG];
            for (uintptr_t p = lo; p < hi; p += PG)
                v->pg[(p - v->base) / PG] = (uint16_t)(prot & 0x7ff);
            res = 1;
        }
    }
    vl_unlock();
    return res;
}

/* ---- thread stacks (k32_stack.c) and guard pages ------------------------------------------- */
/* A thread stack is an allocation like any other, so VirtualQuery and VirtualProtect see its
 * reserved, guard and committed pages. Returns the page-state array, which stays where it is while
 * the allocation lives: the stack fault handler updates it without taking vlock. */
uint16_t *aw_vmem_register(uintptr_t base, size_t npages, DWORD alloc_prot)
{
    vl_lock();
    uint16_t *pg = add_alloc(base, npages, alloc_prot) == 0 ? vtab[vn - 1].pg : NULL;
    vl_unlock();
    return pg;
}

void aw_vmem_unregister(uintptr_t base)
{
    vl_lock();
    for (size_t i = 0; i < vn; i++)
        if (vtab[i].base == base) {
            free(vtab[i].pg);
            vtab[i] = vtab[--vn];
            break;
        }
    vl_unlock();
}

/* addr is in a VirtualAlloc allocation (generated code); -1 when unknown: this thread holds vlock */
int aw_vmem_contains(uintptr_t addr)
{
    if (vlock_held)
        return -1;
    vl_lock();
    int r = find_alloc(addr) != NULL;
    vl_unlock();
    return r;
}

/* Guard pages outside VirtualAlloc memory (the image, heap, a mapped view), set by VirtualProtect:
 * the protection each range returns to on its first touch. */
#define NGUARD 64
static struct {
    uintptr_t lo, hi;
    DWORD prot; /* Windows protection without PAGE_GUARD */
} gtab[NGUARD];
static size_t gn;

/* drop [lo, hi) from the guard list (the pages got a new protection); under vlock */
static void guard_drop(uintptr_t lo, uintptr_t hi)
{
    for (size_t i = 0; i < gn;) {
        if (gtab[i].hi <= lo || gtab[i].lo >= hi) {
            i++;
            continue;
        }
        if (gtab[i].lo < lo && gtab[i].hi > hi && gn < NGUARD) { /* split around [lo, hi) */
            gtab[gn] = gtab[i];
            gtab[gn++].lo = hi;
            gtab[i].hi = lo;
            i++;
        } else if (gtab[i].lo < lo) {
            gtab[i++].hi = lo;
        } else if (gtab[i].hi > hi) {
            gtab[i++].lo = hi;
        } else {
            gtab[i] = gtab[--gn];
        }
    }
}

/* VirtualProtect outside VirtualAlloc memory (kernel32.c): note or forget a guard range. 0: the
 * table is full. */
int aw_guard_note(uintptr_t lo, uintptr_t hi, DWORD prot)
{
    vl_lock();
    guard_drop(lo, hi);
    int ok = 1;
    if (prot & 0x100) {
        if (gn < NGUARD)
            gtab[gn++] = (typeof(gtab[0])){lo, hi, prot & ~0x100u};
        else
            ok = 0;
    }
    vl_unlock();
    return ok;
}

/* the protection with PAGE_GUARD if addr lies in a guard range outside VirtualAlloc memory, else 0; *end gets the end of the run
 * of pages that share the answer (bounded by the caller's region end) */
DWORD aw_guard_query(uintptr_t addr, uintptr_t *end)
{
    DWORD r = 0;
    vl_lock();
    for (size_t i = 0; i < gn; i++) {
        if (addr >= gtab[i].lo && addr < gtab[i].hi) {
            r = gtab[i].prot | 0x100;
            if (gtab[i].hi < *end)
                *end = gtab[i].hi;
        } else if (gtab[i].lo > addr && gtab[i].lo < *end) {
            *end = gtab[i].lo;
        }
    }
    vl_unlock();
    return r;
}

/* A fault on a guard page: the page loses PAGE_GUARD and gets its protection back, and the caller
 * raises STATUS_GUARD_PAGE_VIOLATION. Returns 1 when addr was on a guard page. Called from the
 * fault handler: gives up when the faulting thread holds vlock. */
int aw_vmem_guard_fault(uintptr_t addr)
{
    if (vlock_held)
        return 0;
    uintptr_t pg = addr & ~(PG - 1);
    int r = 0;
    vl_lock();
    struct valloc *v = find_alloc(addr);
    if (v) {
        uint16_t *st = &v->pg[(pg - v->base) / PG];
        if (*st & 0x100 && mprotect((void *)pg, PG, unix_prot(*st & ~0x100u)) == 0) {
            *st &= ~0x100u;
            r = 1;
        }
    } else {
        for (size_t i = 0; i < gn; i++)
            if (addr >= gtab[i].lo && addr < gtab[i].hi) {
                if (mprotect((void *)pg, PG, unix_prot(gtab[i].prot)) == 0) {
                    guard_drop(pg, pg + PG);
                    r = 1;
                }
                break;
            }
    }
    vl_unlock();
    return r;
}

/* ---- HeapQueryInformation ---------------------------------------------------------------- */
/* Heaps here are the malloc arena (GetProcessHeap) or NT heaps, and neither is a low-fragmentation
 * heap, so HeapCompatibilityInformation answers 0.  A NULL heap means the process heap. */
API(kernel32, BOOL, HeapQueryInformation, (HANDLE heap, int cls, void *info, SIZE_T len, SIZE_T *ret))
{
    (void)heap;
    if (!info || len < sizeof(ULONG)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (cls == 0 /* HeapCompatibilityInformation */) {
        *(ULONG *)info = 0;
        if (ret)
            *ret = sizeof(ULONG);
        return TRUE;
    }
    aw_set_last_error(ERR_INVALID_PARAMETER);
    return FALSE;
}

/* x86 keeps instruction fetch coherent with stores: nothing to flush. */
API(kernel32, BOOL, FlushInstructionCache, (HANDLE process, const void *addr, SIZE_T size))
{
    (void)process;
    (void)addr;
    (void)size;
    return TRUE;
}
