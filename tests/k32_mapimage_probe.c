/* kernel32 CreateFileMapping(SEC_IMAGE) and MapViewOfFile(Ex) of a PE DLL. argv[1] is the DLL
 * (imgtest.dll, built by tests/k32_mapimage.sh, which runs this probe in its own folder). A view
 * must be laid out as a loaded image: the headers at its start, each section at its
 * VirtualAddress, base relocations applied when the view is not at the preferred base, and
 * OptionalHeader.ImageBase set to the view's base. Prints "done fails=N". */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERR_BAD_EXE_FORMAT 193
#define ERR_INVALID_ADDRESS 487
#define ERR_MAPPED_ALIGNMENT 1132
#define RELOC_DIR64 10
#define PAGE 0x1000u
#define GRANULARITY 0x10000u

static int fails;

static void check(int ok, const char *what)
{
    if (ok) {
        printf("ok %s\n", what);
    } else {
        printf("FAIL %s (error %lu)\n", what, (unsigned long)GetLastError());
        fails++;
    }
}

/* the DLL file, read whole and parsed from its own bytes */
static uint8_t *raw;
static DWORD rawlen;
static uint32_t lfanew, opt, sects, nsects, image_size, hdr_size, exp_rva, reloc_rva, reloc_size;
static uint64_t pref;

struct sec {
    uint32_t vs, va, rs, ro, ch;
    char name[9];
};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static void get_sec(int i, struct sec *s)
{
    const uint8_t *p = raw + sects + 40 * i;
    memcpy(s->name, p, 8);
    s->name[8] = 0;
    s->vs = rd32(p + 8);
    s->va = rd32(p + 12);
    s->rs = rd32(p + 16);
    s->ro = rd32(p + 20);
    s->ch = rd32(p + 36);
}

/* file offset of an RVA that lies in a section's raw data, -1 when none does */
static int64_t rva_off(uint32_t rva)
{
    for (uint32_t i = 0; i < nsects; i++) {
        struct sec s;
        get_sec((int)i, &s);
        if (rva >= s.va && rva - s.va < s.rs)
            return (int64_t)s.ro + (rva - s.va);
    }
    return -1;
}

static int read_all(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    rawlen = GetFileSize(h, NULL);
    raw = rawlen ? malloc(rawlen) : NULL;
    int ok = raw != NULL;
    DWORD got = 0, n = 0;
    while (ok && got < rawlen) {
        if (!ReadFile(h, raw + got, rawlen - got, &n, NULL) || n == 0)
            ok = 0;
        else
            got += n;
    }
    CloseHandle(h);
    return ok;
}

static int parse_headers(void)
{
    if (rawlen < 0x40 || raw[0] != 'M' || raw[1] != 'Z')
        return 0;
    lfanew = rd32(raw + 0x3c);
    if ((uint64_t)lfanew + 24 > rawlen || memcmp(raw + lfanew, "PE\0\0", 4) != 0)
        return 0;
    const uint8_t *coff = raw + lfanew + 4;
    nsects = rd16(coff + 2);
    uint16_t optsize = rd16(coff + 16);
    opt = lfanew + 24;
    sects = opt + optsize;
    if (rd16(raw + opt) != 0x20b || optsize < 112 + 6 * 8 || (uint64_t)sects + 40 * nsects > rawlen)
        return 0; /* PE32+ only: the DLL is built for x86-64 */
    pref = rd64(raw + opt + 24);
    image_size = rd32(raw + opt + 56);
    hdr_size = rd32(raw + opt + 60);
    exp_rva = rd32(raw + opt + 112);
    reloc_rva = rd32(raw + opt + 112 + 5 * 8);
    reloc_size = rd32(raw + opt + 112 + 5 * 8 + 4);
    return exp_rva && reloc_rva && reloc_size && image_size && hdr_size <= image_size;
}

/* export RVA of a named export, read from the view (the export table is not relocated) */
static int find_export(const uint8_t *img, const char *name, uint32_t *rva)
{
    const uint8_t *ed = img + exp_rva;
    uint32_t nn = rd32(ed + 24), afn = rd32(ed + 28), anm = rd32(ed + 32), aord = rd32(ed + 36);
    for (uint32_t i = 0; i < nn; i++) {
        const char *nm = (const char *)img + rd32(img + anm + 4 * i);
        if (strcmp(nm, name) == 0) {
            *rva = rd32(img + afn + 4 * rd16(img + aord + 2 * i));
            return 1;
        }
    }
    return 0;
}

/* Everything a view of the DLL must hold. delta is the view base minus the preferred base. */
static void verify_image(const char *tag, uint8_t *img)
{
    char what[200];
    uint64_t base = (uint64_t)(uintptr_t)img, delta = base - pref;

    snprintf(what, sizeof what, "%s: starts with MZ", tag);
    check(img[0] == 'M' && img[1] == 'Z', what);
    snprintf(what, sizeof what, "%s: OptionalHeader.ImageBase is the view base 0x%llx", tag,
             (unsigned long long)base);
    check(rd64(img + opt + 24) == base, what);

    /* base relocations: each DIR64 site holds its file value moved by delta; the sites are
     * remembered so the section comparison below skips them */
    uint8_t *mask = calloc(image_size, 1);
    int sites = 0, bad = 0;
    int64_t roff = rva_off(reloc_rva);
    if (mask && roff >= 0) {
        for (uint32_t done = 0; done + 8 <= reloc_size;) {
            const uint8_t *b = raw + roff + done;
            uint32_t page = rd32(b), blk = rd32(b + 4);
            if (blk < 8 || done + blk > reloc_size)
                break;
            for (uint32_t k = 8; k + 2 <= blk; k += 2) {
                uint16_t e = rd16(b + k);
                if (e >> 12 != RELOC_DIR64)
                    continue;
                uint32_t site = page + (e & 0xfff);
                int64_t so = rva_off(site);
                if (so < 0 || site + 8 > image_size) {
                    bad++;
                    continue;
                }
                sites++;
                memset(mask + site, 1, 8);
                if (rd64(img + site) != rd64(raw + so) + delta)
                    bad++;
            }
            done += blk;
        }
    }
    snprintf(what, sizeof what, "%s: %d DIR64 base relocations applied for delta 0x%llx", tag, sites,
             (unsigned long long)delta);
    check(mask && roff >= 0 && sites > 0 && bad == 0, what);

    /* each section: its file bytes at base+VirtualAddress (relocation sites excepted), zero fill
     * up to VirtualSize */
    int secbad = 0, nsec = 0;
    for (uint32_t i = 0; mask && i < nsects; i++) {
        struct sec s;
        get_sec((int)i, &s);
        uint32_t n = (s.vs && s.vs < s.rs) ? s.vs : s.rs;
        nsec++;
        if (s.va + (uint64_t)(s.vs > n ? s.vs : n) > image_size) {
            secbad++;
            continue;
        }
        for (uint32_t k = 0; k < n; k++)
            if (!mask[s.va + k] && img[s.va + k] != raw[s.ro + k])
                secbad++;
        for (uint32_t k = n; k < s.vs; k++)
            if (img[s.va + k] != 0)
                secbad++;
    }
    snprintf(what, sizeof what, "%s: %d sections at base+VirtualAddress match the file", tag, nsec);
    check(mask && nsec == (int)nsects && secbad == 0, what);

    /* exports: aw_ptr holds the view address of aw_target, aw_text is the string, aw_fn runs */
    uint32_t prva = 0, trva = 0, xrva = 0, frva = 0;
    int have = find_export(img, "aw_ptr", &prva) && find_export(img, "aw_target", &trva) &&
               find_export(img, "aw_text", &xrva) && find_export(img, "aw_fn", &frva);
    snprintf(what, sizeof what, "%s: exports aw_ptr, aw_target, aw_text, aw_fn", tag);
    check(have, what);
    if (have) {
        snprintf(what, sizeof what, "%s: relocated pointer aw_ptr == base + RVA(aw_target)", tag);
        check(rd64(img + prva) == base + trva, what);
        snprintf(what, sizeof what, "%s: .rdata string through the view", tag);
        check(strcmp((const char *)img + xrva, "anywin image view") == 0, what);
        snprintf(what, sizeof what, "%s: code in the view runs (aw_fn returns aw_target)", tag);
        int (*fn)(void) = (int (*)(void))(void *)(img + frva);
        check(fn() == 42, what);
    }
    free(mask);
}

/* the protections of a view: header page read-only, .text executable and not writable, .data
 * writable and not executable */
static void check_protect(uint8_t *img)
{
    MEMORY_BASIC_INFORMATION mbi;
    int have_text = 0, have_data = 0;
    uint32_t text_va = 0, data_va = 0;
    for (uint32_t i = 0; i < nsects; i++) {
        struct sec s;
        get_sec((int)i, &s);
        if (strcmp(s.name, ".text") == 0) { have_text = 1; text_va = s.va; }
        if (strcmp(s.name, ".data") == 0) { have_data = 1; data_va = s.va; }
    }
    check(have_text && have_data, "image has .text and .data");
    check(VirtualQuery(img, &mbi, sizeof mbi) == sizeof mbi && mbi.Protect == PAGE_READONLY,
          "header page is PAGE_READONLY");
    if (have_text && VirtualQuery(img + text_va, &mbi, sizeof mbi) == sizeof mbi) {
        printf("  .text protect 0x%lx\n", (unsigned long)mbi.Protect);
        check((mbi.Protect & 0xF0) != 0 && (mbi.Protect & 0xCC) == 0,
              ".text page is executable and not writable");
    }
    if (have_data && VirtualQuery(img + data_va, &mbi, sizeof mbi) == sizeof mbi) {
        printf("  .data protect 0x%lx\n", (unsigned long)mbi.Protect);
        check((mbi.Protect & 0x0C) != 0 && (mbi.Protect & 0xF0) == 0, ".data page is writable, not executable");
    }
}

/* every page from base over size bytes is committed, and the first region is the view's allocation */
static int committed_span(uint8_t *base, uint64_t size)
{
    uint8_t *p = base, *end = base + size;
    int first = 1;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(p, &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT || !mbi.RegionSize)
            return 0;
        if (first && mbi.AllocationBase != base)
            return 0;
        first = 0;
        p = (uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2 || !read_all(argv[1]) || !parse_headers()) {
        printf("FAIL cannot read a PE32+ DLL from %s\n", argc > 1 ? argv[1] : "(no argument)");
        printf("done fails=1\n");
        return 1;
    }
    printf("ok image: preferred base 0x%llx, SizeOfImage 0x%lx\n", (unsigned long long)pref,
           (unsigned long)image_size);

    /* hold the preferred base, so that the first views are relocated (the file is not moved
     * to its preferred base by anything else in this process) */
    void *block = VirtualAlloc((void *)(uintptr_t)pref, GRANULARITY, MEM_RESERVE, PAGE_NOACCESS);
    check(block != NULL, "VirtualAlloc reserves the preferred base");

    HANDLE file = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    check(file != INVALID_HANDLE_VALUE, "CreateFileA opens the DLL");
    HANDLE map = file != INVALID_HANDLE_VALUE
                     ? CreateFileMappingA(file, NULL, PAGE_READONLY | SEC_IMAGE, 0, 0, NULL)
                     : NULL;
    check(map != NULL, "CreateFileMappingA(PAGE_READONLY|SEC_IMAGE) of the DLL");

    if (map) {
        /* two views while both are alive: the second lands elsewhere, both relocated */
        uint8_t *v1 = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        check(v1 != NULL, "MapViewOfFile: first view");
        uint8_t *v2 = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        check(v2 != NULL && v2 != v1, "MapViewOfFile: second view, while the first is alive, at another address");
        if (block)
            check((v1 != (uint8_t *)(uintptr_t)pref) && (v2 != (uint8_t *)(uintptr_t)pref),
                  "both views avoid the reserved preferred base");
        if (v1) {
            verify_image("view 1", v1);
            check_protect(v1);
            uint64_t span = ((uint64_t)image_size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
            check(committed_span(v1, span), "view 1: VirtualQuery shows SizeOfImage committed from the base");
        }
        if (v2)
            verify_image("view 2", v2);

        /* the preferred base is free again: the next view goes there, with no relocation */
        if (block)
            VirtualFree(block, 0, MEM_RELEASE);
        uint8_t *v3 = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        check(v3 == (uint8_t *)(uintptr_t)pref, "MapViewOfFile: at the preferred base once it is free");
        if (v3)
            verify_image("view 3 (preferred base)", v3);

        /* MapViewOfFileEx at an explicit free 64 KiB aligned address lands exactly there */
        /* a range as long as the image, free after the release (a 64 KiB one could sit under a view) */
        SIZE_T span = ((SIZE_T)image_size + GRANULARITY - 1) & ~(SIZE_T)(GRANULARITY - 1);
        void *want = VirtualAlloc(NULL, span, MEM_RESERVE, PAGE_NOACCESS);
        if (want)
            VirtualFree(want, 0, MEM_RELEASE);
        uint8_t *v4 = want ? MapViewOfFileEx(map, FILE_MAP_READ, 0, 0, 0, want) : NULL;
        check(v4 != NULL && v4 == (uint8_t *)want, "MapViewOfFileEx at a free 64K aligned address: exactly there");
        if (v4)
            verify_image("view 4 (explicit address)", v4);

        /* an explicit address that is taken, and one that is not 64 KiB aligned, fail */
        if (v1) {
            SetLastError(0);
            void *busy = MapViewOfFileEx(map, FILE_MAP_READ, 0, 0, 0, v1);
            check(busy == NULL && GetLastError() == ERR_INVALID_ADDRESS,
                  "MapViewOfFileEx at a taken range: ERROR_INVALID_ADDRESS");
            SetLastError(0);
            void *odd = MapViewOfFileEx(map, FILE_MAP_READ, 0, 0, 0, v1 + 0x1000);
            check(odd == NULL && GetLastError() == ERR_MAPPED_ALIGNMENT,
                  "MapViewOfFileEx at an unaligned address: ERROR_MAPPED_ALIGNMENT");
        }

        if (v1)
            check(UnmapViewOfFile(v1), "UnmapViewOfFile: first view");
        if (v2)
            check(UnmapViewOfFile(v2), "UnmapViewOfFile: second view");
        if (v3)
            check(UnmapViewOfFile(v3), "UnmapViewOfFile: preferred-base view");
        if (v4) {
            check(UnmapViewOfFile(v4), "UnmapViewOfFile: explicit-address view");
            MEMORY_BASIC_INFORMATION mbi;
            check(VirtualQuery(v4, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_FREE,
                  "after UnmapViewOfFile the address is free again");
        }
        CloseHandle(map);
    }
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);

    /* a text file is not an image: the mapping (or its view) fails with ERROR_BAD_EXE_FORMAT */
    static const char text[] = "This file is plain text, so it is not a PE image at all, and it is "
                               "long enough to pass a length check.\r\n";
    HANDLE t = CreateFileA("notpe.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD nw = 0;
    int wrote = t != INVALID_HANDLE_VALUE && WriteFile(t, text, sizeof text - 1, &nw, NULL) && nw == sizeof text - 1;
    if (t != INVALID_HANDLE_VALUE)
        CloseHandle(t);
    HANDLE tr = wrote ? CreateFileA("notpe.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)
                      : INVALID_HANDLE_VALUE;
    check(tr != INVALID_HANDLE_VALUE, "text file written for the non-PE case");
    if (tr != INVALID_HANDLE_VALUE) {
        SetLastError(0);
        HANDLE th = CreateFileMappingA(tr, NULL, PAGE_READONLY | SEC_IMAGE, 0, 0, NULL);
        int ok;
        if (!th) {
            ok = GetLastError() == ERR_BAD_EXE_FORMAT;
        } else {
            SetLastError(0);
            void *tv = MapViewOfFile(th, FILE_MAP_READ, 0, 0, 0);
            ok = tv == NULL && GetLastError() == ERR_BAD_EXE_FORMAT;
            if (tv)
                UnmapViewOfFile(tv);
            CloseHandle(th);
        }
        check(ok, "SEC_IMAGE of a non-PE file fails with ERROR_BAD_EXE_FORMAT (193)");
        CloseHandle(tr);
    }

    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
