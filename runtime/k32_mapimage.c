/* kernel32: image views, CreateFileMapping(SEC_IMAGE) + MapViewOfFile(Ex).
 *
 * A SEC_IMAGE mapping of a PE file is mapped the way the Windows memory manager maps an image: the
 * view is SizeOfImage bytes long, the headers sit at its start and every section at its
 * VirtualAddress (raw data copied, the rest zero), each with the protection its characteristics
 * ask for. A view placed anywhere but the preferred base has its base relocations applied and the
 * ImageBase field of its optional header set to the new base, as Windows does; a view goes to the
 * preferred base when that range is free and no address was asked for. Writable sections are private
 * to the view (copy-on-write on Windows): the view is built in anonymous memory, never written back.
 * Nothing is loaded: no imports are bound, no entry point or TLS callback runs. This is what a
 * runtime that loads code images itself (a managed runtime mapping its assemblies) relies on. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#define ERR_INVALID_ADDRESS 487
#define ERR_BAD_EXE_FORMAT 193
#define ERR_NOT_ENOUGH_MEMORY 8
#define IMAGE_FILE_RELOCS_STRIPPED 0x0001
#define SCN_EXECUTE 0x20000000u
#define SCN_READ 0x40000000u
#define SCN_WRITE 0x80000000u
#define GRANULARITY 0x10000u

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

struct pe_hdr {
    uint32_t pe;        /* offset of "PE\0\0" */
    uint16_t nsects, chars;
    uint32_t opt;       /* offset of the optional header */
    uint32_t sects;     /* offset of the section table */
    int pe32;
    uint64_t pref_base;
    uint32_t salign, image_size, hdr_size;
    uint32_t reloc_rva, reloc_size;
};

/* Reads and checks the headers of the PE file open on fd; 0 when it is no image */
static int read_hdr(int fd, uint8_t *buf, size_t cap, size_t *got, struct pe_hdr *h)
{
    ssize_t n = pread(fd, buf, cap, 0);
    if (n < 0x40 || rd16(buf) != 0x5a4d)
        return 0;
    *got = (size_t)n;
    h->pe = rd32(buf + 0x3c);
    if ((uint64_t)h->pe + 24 > (uint64_t)n || rd32(buf + h->pe) != 0x4550)
        return 0;
    const uint8_t *coff = buf + h->pe + 4;
    h->nsects = rd16(coff + 2);
    uint16_t optsize = rd16(coff + 16);
    h->chars = rd16(coff + 18);
    h->opt = h->pe + 24;
    h->sects = h->opt + optsize;
    if ((uint64_t)h->sects + 40ull * h->nsects > (uint64_t)n || optsize < 96)
        return 0;
    const uint8_t *opt = buf + h->opt;
    uint16_t magic = rd16(opt);
    if (magic != 0x10b && magic != 0x20b)
        return 0;
    h->pe32 = magic == 0x10b;
    if (optsize < (h->pe32 ? 96 : 112))
        return 0;
    h->pref_base = h->pe32 ? rd32(opt + 28) : rd64(opt + 24);
    h->salign = rd32(opt + 32);
    h->image_size = rd32(opt + 56);
    h->hdr_size = rd32(opt + 60);
    uint32_t ndirs = rd32(opt + (h->pe32 ? 92 : 108));
    uint32_t dirs = h->pe32 ? 96 : 112;
    h->reloc_rva = h->reloc_size = 0;
    if (ndirs > 5 && dirs + 6 * 8 <= optsize) {
        h->reloc_rva = rd32(opt + dirs + 5 * 8);
        h->reloc_size = rd32(opt + dirs + 5 * 8 + 4);
    }
    if (!h->image_size || !h->salign || h->hdr_size > h->image_size)
        return 0;
    return 1;
}

/* CreateFileMapping(SEC_IMAGE): the view size of the image open on fd, 0 when it is no PE image */
uint64_t aw_image_mapping_size(int fd)
{
    uint8_t buf[4096];
    size_t got;
    struct pe_hdr h;
    return read_hdr(fd, buf, sizeof buf, &got, &h) ? h.image_size : 0;
}

static int apply_relocs(uint8_t *img, const struct pe_hdr *h, uint64_t delta)
{
    uint32_t rva = h->reloc_rva, end = h->reloc_rva + h->reloc_size;
    if (end < rva || end > h->image_size)
        return 0;
    while (rva + 8 <= end) {
        uint32_t page = rd32(img + rva), blk = rd32(img + rva + 4);
        if (blk < 8 || rva + blk > end)
            return 0;
        for (uint32_t k = 8; k + 2 <= blk; k += 2) {
            uint16_t e = rd16(img + rva + k);
            uint64_t off = (uint64_t)page + (e & 0xfff);
            int type = e >> 12;
            int sz = type == 10 ? 8 : type == 3 ? 4 : type == 1 || type == 2 ? 2 : 0;
            if (type == 0)
                continue;
            if (!sz || off + (uint64_t)sz > h->image_size)
                return 0;
            uint8_t *q = img + off;
            if (type == 10) {
                uint64_t v;
                memcpy(&v, q, 8);
                v += delta;
                memcpy(q, &v, 8);
            } else if (type == 3) {
                uint32_t v;
                memcpy(&v, q, 4);
                v += (uint32_t)delta;
                memcpy(q, &v, 4);
            } else {
                uint16_t v;
                memcpy(&v, q, 2);
                v += type == 1 ? (uint16_t)(delta >> 16) : (uint16_t)delta;
                memcpy(q, &v, 2);
            }
        }
        rva += blk;
    }
    return 1;
}

/* address space for an image view of `len` bytes: at `want` exactly, else at `pref` when free,
 * else anywhere 64 KiB aligned; MAP_FAILED with the Win32 error set */
static void *reserve(size_t len, void *want, uint64_t pref)
{
    int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (want) {
        void *p = mmap(want, len, PROT_NONE, fl | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED && p != want) {
            munmap(p, len);
            p = MAP_FAILED;
            errno = EEXIST;
        }
        if (p == MAP_FAILED)
            fail(errno == EEXIST ? ERR_INVALID_ADDRESS : aw_errno_to_win(errno));
        return p;
    }
    if (pref && !(pref & (GRANULARITY - 1)) && pref == (uintptr_t)pref) {
        void *p = mmap((void *)(uintptr_t)pref, len, PROT_NONE, fl | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED && (uintptr_t)p == pref)
            return p;
        if (p != MAP_FAILED)
            munmap(p, len);
    }
    uint8_t *p = mmap(NULL, len + GRANULARITY, PROT_NONE, fl, -1, 0);
    if (p == MAP_FAILED) {
        fail(aw_errno_to_win(errno));
        return MAP_FAILED;
    }
    uintptr_t a = ((uintptr_t)p + GRANULARITY - 1) & ~(uintptr_t)(GRANULARITY - 1);
    if (a > (uintptr_t)p)
        munmap(p, a - (uintptr_t)p);
    uintptr_t tail = (uintptr_t)p + len + GRANULARITY - (a + len);
    if (tail)
        munmap((void *)(a + len), tail);
    return (void *)a;
}

/* MapViewOfFile(Ex) of a SEC_IMAGE mapping: the view's address (its length in *len), or NULL with
 * the Win32 error set */
void *aw_image_view(int fd, void *want, size_t *len)
{
    uint8_t buf[4096];
    size_t got;
    struct pe_hdr h;
    if (!read_hdr(fd, buf, sizeof buf, &got, &h))
        return fail(ERR_BAD_EXE_FORMAT), NULL;
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    size_t size = ((size_t)h.image_size + pg - 1) & ~(pg - 1);
    uint8_t *img = reserve(size, want, h.pref_base);
    if (img == MAP_FAILED)
        return NULL;
    if (mprotect(img, size, PROT_READ | PROT_WRITE) != 0) {
        munmap(img, size);
        return fail(ERR_NOT_ENOUGH_MEMORY), NULL;
    }
    /* headers, then each section's raw data at its RVA */
    uint32_t hs = h.hdr_size ? h.hdr_size : (uint32_t)got;
    if (pread(fd, img, hs, 0) < 0)
        goto bad;
    for (int i = 0; i < h.nsects; i++) {
        const uint8_t *s = img + h.sects + 40 * i;
        if ((size_t)(s - img) + 40 > hs)
            goto bad;
        uint32_t vs = rd32(s + 8), va = rd32(s + 12), rs = rd32(s + 16), ro = rd32(s + 20);
        uint32_t n = rs < vs || !vs ? rs : vs;
        if ((uint64_t)va + n > h.image_size)
            goto bad;
        if (n && pread(fd, img + va, n, ro) < 0)
            goto bad;
    }
    uint64_t base = (uintptr_t)img;
    if (base != h.pref_base) {
        if (h.reloc_rva && h.reloc_size) {
            if (!apply_relocs(img, &h, base - h.pref_base))
                goto bad;
        } else if (h.chars & IMAGE_FILE_RELOCS_STRIPPED) {
            munmap(img, size);
            return fail(ERR_INVALID_ADDRESS), NULL; /* cannot move it, and its base is taken */
        }
        if (h.pe32) {
            uint32_t b = (uint32_t)base;
            memcpy(img + h.opt + 28, &b, 4);
        } else {
            memcpy(img + h.opt + 24, &base, 8);
        }
    }
    /* protections: headers read-only, sections as their characteristics say; an image whose
     * sections are not page aligned keeps one protection for all of it, as on Windows */
    if (h.salign >= pg) {
        mprotect(img, ((size_t)hs + pg - 1) & ~(pg - 1), PROT_READ);
        for (int i = 0; i < h.nsects; i++) {
            const uint8_t *s = img + h.sects + 40 * i;
            uint32_t vs = rd32(s + 8), va = rd32(s + 12), rs = rd32(s + 16), ch = rd32(s + 36);
            size_t span = (((size_t)(vs ? vs : rs)) + h.salign - 1) & ~((size_t)h.salign - 1);
            if (!span || va % pg || (uint64_t)va + span > size)
                continue;
            int prot = (ch & SCN_READ ? PROT_READ : 0) | (ch & SCN_WRITE ? PROT_WRITE : 0) |
                       (ch & SCN_EXECUTE ? PROT_EXEC | PROT_READ : 0);
            mprotect(img + va, span, prot);
        }
    } else {
        mprotect(img, size, PROT_READ | PROT_WRITE | PROT_EXEC);
    }
    *len = size;
    return img;
bad:
    munmap(img, size);
    return fail(ERR_BAD_EXE_FORMAT), NULL;
}
