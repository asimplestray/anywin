/*
 * anywin --sys-to-ko — translate a Windows kernel driver (.sys) into a Linux
 * loadable module (.ko) project, statically, at relink time. Ultra
 * experimental: loading the result requires the flag
 * --i-am-fully-aware-that-i-could-compromise-the-kernel, and everything about
 * it is tested in a virtual machine, never on the host.
 *
 * The translation is static and total. It does not execute, interpret or
 * recompile driver code: the image is copied verbatim and every memory
 * reference is expressed as an ELF relocation, exactly the way the Windows
 * loader would apply it at image load time:
 *
 *   - every IAT slot (an absolute pointer to an ntoskrnl.exe function)
 *     becomes an ELF reference to the same-named symbol exported by the
 *     runtime kernel shim (runtime/ntk);
 *   - every base relocation entry whose target lies in a writable section
 *     becomes an absolute ELF relocation to the writable copy of that byte
 *     (the rest keep their bytes: inside the image copy all read-only
 *     reference targets keep their Windows-relative addresses, so their
 *     bytes already encode the right values);
 *   - every rip-relative reference in executable code is found by decoding
 *     the executable sections instruction by instruction, and every one
 *     whose target lies in a writable section becomes a pc-relative ELF
 *     relocation.
 *
 * The rule of the translation is to refuse, never to guess: an instruction
 * that cannot be decoded, a segment-relative memory reference (KPCR/TEB on
 * Windows), port I/O, control register access, a delay import, an import of
 * a module other than ntoskrnl.exe or of a function the runtime shim does
 * not implement all stop the translation with the reason on stderr. A
 * driver that translates, loads and runs with the behavior the imported
 * functions provide; a driver the translator cannot vouch for does not
 * translate at all.
 *
 * x86-64 only for now (an x86 .sys is refused with a clear message).
 */

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* PE section characteristics */
#define PE_MEM_DISCARDABLE 0x02000000u
#define PE_MEM_EXECUTE     0x20000000u
#define PE_MEM_WRITE       0x80000000u
#define PE_CNT_CODE        0x00000020u
#define PE_CNT_UNINIT      0x00000080u

/* base relocation types */
#define RELOC_HIGHLOW 3
#define RELOC_DIR64   10

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "anywin: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static void *xalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p)
        die("out of memory");
    return p;
}

static void *xgrow(void *v, int *n, int *c, size_t el)
{
    if (*n == *c) {
        *c = *c ? *c * 2 : 16;
        v = realloc(v, *c * el);
        if (!v)
            die("out of memory");
    }
    return v;
}

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, v); wr32(p + 4, v >> 32); }

static int file_read(const char *path, uint8_t **out, size_t *outn)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        return -1;
    }
    uint8_t *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = b;
    *outn = (size_t)n;
    return 0;
}

static void refuse(const char *file, uint32_t rva, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "anywin: %s: translation refused", file);
    if (rva)
        fprintf(stderr, " (RVA 0x%x)", rva);
    fprintf(stderr, ": ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

/* ---------- the runtime kernel shim's API list ----------
 * The shim (runtime/ntk) exports every name below with the ntoskrnl name.
 * tests/sysko.sh checks that this list and the shim's EXPORT_SYMBOLs agree. */
static const char *const ntk_apis[] = {
    "DbgPrint",
    "DbgPrintEx",
    "ExAllocatePoolWithTag",
    "ExFreePoolWithTag",
    "RtlInitUnicodeString",
    "RtlInitAnsiString",
    "KeQuerySystemTime",
    "MmMapIoSpace",
    "MmUnmapIoSpace",
    "IoCreateDevice",
    "IoDeleteDevice",
    "IoCreateSymbolicLink",
    "IoDeleteSymbolicLink",
    "IofCompleteRequest",
    "KeBugCheckEx",
    "__C_specific_handler",
    "HalGetBusDataByOffset",
    "HalSetBusDataByOffset",
    NULL,
};

static int api_known(const char *name)
{
    for (int i = 0; ntk_apis[i]; i++)
        if (!strcmp(ntk_apis[i], name))
            return 1;
    return 0;
}

/* ---------- driver image ---------- */

typedef struct {
    char name[9];
    uint32_t rva, vsize, rawoff, rawsize, chars;
    int i_emit;      /* 1 emitted into the image copy, 0 skipped (discarded) */
} Sect;

typedef struct {
    uint32_t slot_rva; /* where the pointer lives */
    char *func;        /* ntoskrnl function name */
} Imp;

typedef struct {
    uint32_t site_rva;  /* where the pointer bytes live */
    int type;           /* RELOC_HIGHLOW or RELOC_DIR64 */
    uint64_t value;     /* stored value (a preferred-base VA); also the target RVA */
} Reloc;

typedef struct {
    uint32_t disp_rva; /* where the 32-bit displacement field lives */
    uint32_t site_rva; /* start of the instruction that holds it */
    uint32_t target;   /* target RVA in the image */
    int trail;         /* instruction bytes after the displacement (an immediate) */
    int w;             /* 1 when the target lies in writable memory (needs a relocation) */
} RipRel;

typedef struct {
    uint32_t rva;  /* first replaced byte */
    uint32_t size; /* 4 or 8 */
    int kind;      /* 0: IAT slot (imps index), 1: DIR64 pointer (rels index),
                    * 2: kernel shared data page literal (ksd index) */
    int idx;
} Site;

/* a read of the Windows kernel-mode shared data page: the 8-byte immediate
 * of the movabs that materializes the page address gets its value rewritten
 * to the shim's shadow of the page at link time */
typedef struct {
    uint32_t imm_rva;
} Ksd;


/* instruction boundary record of the scan (for --check and diagnostics) */
typedef struct {
    uint32_t rva;
    size_t len;
} Bnd;

/* an anchored run of code: the scan decodes linearly starting exactly at
 * run_beg; .pdata function extents and the gaps between them are both runs
 * (a gap holds padding, linker-appended constant strings or the leaves the
 * ABI may leave unregistered, and all of it gets swept like code) */
typedef struct {
    uint32_t beg, end;
    int code;             /* 1: a run that starts at a .pdata anchor */
    uint32_t cend;        /* when code: the end of its .pdata extent */
} Run;

typedef struct {
    const char *path;    /* the .sys file */
    const char *name;    /* module name (base of path, sanitized) */
    uint8_t *image;      /* SizeOfImage bytes, sections mapped at their RVAs */
    uint32_t image_size;
    uint32_t size_of_headers;
    uint32_t entry_rva;
    uint64_t pref_base;
    uint32_t section_align;
    uint16_t subsystem;
    uint32_t dd[16][2];
    Sect *sects;
    int nsects;
    Imp *imps;
    int nimps, cimps;
    Reloc *rels;
    int nrels, crels;
    RipRel *rips;
    int nrips, crips;
    Bnd *bnds;            /* instruction boundaries of the scan (for --check) */
    int nbnds, cbnds;
    Run *pd;              /* .pdata RUNTIME_FUNCTION extents, merged, sorted */
    Run *runs;            /* sweep runs of the current scan invocation */
    Run *skip;            /* PE-declared metadata ranges the code sweep skips */
    int npd, cpd, nruns, cruns, nskip, cskip;
    Site *sites;          /* replaced byte spans, sorted */
    int nsites;
    Ksd *ksd;             /* kernel shared data page reads, sorted by imm */
    int nksd, cksd;
    int ksd_reg;          /* scan state: register holding a pending page address, -1 none */
    uint32_t ksd_rva;     /* RVA of the pending literal's instruction */
    RipRel *wrips;        /* rip-relative sites whose target is writable, sorted */
    int nwrips, cwrips;
    /* emitted layout */
    uint32_t img_end;    /* RVA one past the image copy */
    uint32_t data_lo, data_hi; /* RVA span of the merged writable copy, 0/0 when empty */
} Sys;

static const uint8_t *rva_mem(const Sys *s, uint32_t rva, uint32_t len)
{
    if ((uint64_t)rva + len > s->image_size)
        die("%s: RVA 0x%x+%u beyond the image", s->path, rva, len);
    return s->image + rva;
}

static const char *rva_str(const Sys *s, uint32_t rva)
{
    if (rva >= s->image_size)
        return NULL;
    size_t n = strnlen((char *)s->image + rva, s->image_size - rva);
    if (n == s->image_size - rva)
        return NULL;
    return (const char *)s->image + rva;
}

static const Sect *sect_at(const Sys *s, uint32_t rva)
{
    for (int i = 0; i < s->nsects; i++) {
        const Sect *x = &s->sects[i];
        if (rva >= x->rva && rva < x->rva + x->vsize)
            return x;
    }
    return NULL;
}

static void add_imp(Sys *s, uint32_t slot, const char *func)
{
    for (int i = 0; i < s->nimps; i++)
        if (s->imps[i].slot_rva == slot)
            die("%s: two imports at IAT slot RVA 0x%x", s->path, slot);
    s->imps = xgrow(s->imps, &s->nimps, &s->cimps, sizeof *s->imps);
    s->imps[s->nimps++] = (Imp){slot, strdup(func)};
}

static void add_rel(Sys *s, uint32_t site, int type, uint64_t value)
{
    s->rels = xgrow(s->rels, &s->nrels, &s->crels, sizeof *s->rels);
    s->rels[s->nrels++] = (Reloc){site, type, value};
}

static void add_rip(Sys *s, uint32_t disp_rva, uint32_t site_rva, uint32_t target, int trail)
{
    s->rips = xgrow(s->rips, &s->nrips, &s->crips, sizeof *s->rips);
    s->rips[s->nrips++] = (RipRel){disp_rva, site_rva, target, trail, 0};
}

static int imp_cmp(const void *a, const void *b)
{
    const Imp *x = a, *y = b;
    return x->slot_rva < y->slot_rva ? -1 : x->slot_rva > y->slot_rva;
}

static int rip_cmp(const void *a, const void *b)
{
    const RipRel *x = a, *y = b;
    return x->disp_rva < y->disp_rva ? -1 : x->disp_rva > y->disp_rva;
}

/* Parse one import thunk pair (pe32+ only: every entry 8 bytes). thunk_base is
 * the RVA of the hint/name array (or of the IAT itself when the descriptor has
 * no names array); slot_base is the RVA of the parallel IAT the code calls
 * through. The entry of index i carries its name from the first array and its
 * slot (the address the code reads) from the second. */
static void add_ksd(Sys *s, uint32_t imm_rva)
{
    s->ksd = xgrow(s->ksd, &s->nksd, &s->cksd, sizeof *s->ksd);
    s->ksd[s->nksd++] = (Ksd){imm_rva};
}

static void add_skip(Sys *s, uint32_t beg, uint32_t end)
{
    if (beg >= end)
        return;
    if (end > s->image_size || beg > s->image_size)
        refuse(s->path, beg,
               "metadata extends to RVA 0x%x beyond the image size 0x%x",
               end, s->image_size);
    s->skip = xgrow(s->skip, &s->nskip, &s->cskip, sizeof *s->skip);
    s->skip[s->nskip++] = (Run){beg, end, 0};
}

static void parse_thunks(Sys *s, uint32_t thunk_base, uint32_t slot_base)
{
    add_skip(s, thunk_base, thunk_base + 8);
    add_skip(s, slot_base, slot_base + 8);
    uint32_t rva, slot;
    for (rva = thunk_base, slot = slot_base;; rva += 8, slot += 8) {
        if ((uint64_t)rva + 8 > s->image_size)
            break;
        uint64_t t = rd64(rva_mem(s, rva, 8));
        if (!t)
            break;
        if ((uint64_t)slot + 8 > s->image_size)
            refuse(s->path, rva,
                   "the import FirstThunk array is shorter than its hint/name array");
        uint64_t ftv = rd64(rva_mem(s, slot, 8));
        if (t != ftv && !(t & 0x8000000000000000ull) && !(ftv & 0x8000000000000000ull))
            /* bound imports store a resolved address, not a hint/name RVA:
             * refuse rather than guess which import the stale slot holds */
            refuse(s->path, slot,
                   "the import arrays disagree at RVA 0x%x (bound import or reordered table); "
                   "the translation refuses rather than guess", slot);
        if (t & 0x8000000000000000ull)
            refuse(s->path, rva, "import by ordinal %llu is not supported", (unsigned long long)(t & 0xffff));
        if (t >= s->image_size)
            refuse(s->path, rva, "import hint/name RVA 0x%llx outside the image", (unsigned long long)t);
        uint16_t hint = rd16(rva_mem(s, (uint32_t)t, 2));
        const char *fn = rva_str(s, (uint32_t)t + 2);
        if (!fn)
            refuse(s->path, rva, "import name not readable");
        /* the hint/name entry itself: hint, name, NUL and the alignment
         * pad byte; the sweep must not read it as code */
        uint32_t nl = (uint32_t)strlen(fn);
        add_skip(s, (uint32_t)t, (uint32_t)t + 2 + nl + 1 + ((nl + 1) & 1));
        /* the hint's low bits advertise code/data/const, but every loader
         * binds by NAME and some third-party toolchains emit unrelated hint
         * bits (WinRing0x64 marks known functions as data). The shim's
         * function-only surface still decides: an unknown name is refused
         * below no matter what the hint claims. */
        (void)hint;
        add_imp(s, slot, fn);
    }
    /* the walked part of both arrays, terminator entries included */
    add_skip(s, thunk_base, rva + 8);
    add_skip(s, slot_base, slot + 8);
}

static void load_pe(Sys *s)
{
    uint8_t *file;
    size_t fsize;
    if (file_read(s->path, &file, &fsize))
        die("cannot open %s: %s", s->path, strerror(errno));
    if (fsize < 0x40 + 4 + 20 || rd16(file) != 0x5a4d)
        die("%s: not an MZ executable", s->path);
    uint32_t pe = rd32(file + 0x3c);
    if (pe + 4 + 20 > fsize || rd32(file + pe) != 0x4550)
        die("%s: not a PE executable", s->path);
    const uint8_t *coff = file + pe + 4;
    uint16_t machine = rd16(coff);
    if (machine != 0x8664)
        refuse(s->path, 0, "machine 0x%x: only x86-64 ((0x8664)) drivers are supported", machine);
    /* a .sys is an image with IMAGE_FILE_DLL possibly set; nothing to check here */
    int nsects = rd16(coff + 2);
    uint16_t optsize = rd16(coff + 16);
    if (rd16(coff + 20) != 0x20b)
        refuse(s->path, 0, "not PE32+ (64-bit); x86-64 only");
    const uint8_t *opt = coff + 20;
    if (optsize < 112)
        die("%s: optional header too short", s->path);
    s->entry_rva = rd32(opt + 16);
    s->pref_base = rd64(opt + 24);
    uint32_t salign = rd32(opt + 32);
    s->image_size = rd32(opt + 56);
    s->size_of_headers = rd32(opt + 60);
    s->subsystem = rd16(opt + 68);
    if (s->subsystem != 1) /* IMAGE_SUBSYSTEM_NATIVE */
        fprintf(stderr, "anywin: %s: warning: subsystem %u is not IMAGE_SUBSYSTEM_NATIVE; continuing \n",
                s->path, s->subsystem);
    uint32_t ndirs = rd32(opt + 108);
    const uint8_t *dirs = opt + 112;
    for (uint32_t i = 0; i < ndirs && i < 16; i++) {
        s->dd[i][0] = rd32(dirs + 8 * i);
        s->dd[i][1] = rd32(dirs + 8 * i + 4);
        if (s->dd[i][1] && ((uint64_t)s->dd[i][0] > s->image_size ||
                            (uint64_t)s->dd[i][0] + s->dd[i][1] > s->image_size))
            die("%s: data directory %u extends beyond the image", s->path, i);
    }
    if (!s->image_size || s->image_size > 0x40000000u)
        die("%s: image size 0x%x is not sane", s->path, s->image_size);
    if ((uint64_t)s->size_of_headers > fsize)
        die("%s: SizeOfHeaders 0x%x beyond the file", s->path, s->size_of_headers);
    if (s->size_of_headers > s->image_size)
        die("%s: SizeOfHeaders 0x%x beyond SizeOfImage 0x%x",
            s->path, s->size_of_headers, s->image_size);
    if (nsects < 0 || nsects > 96)
        die("%s: %d section headers is not sane", s->path, nsects);
    if ((uint64_t)(optsize + 20) + (uint64_t)nsects * 40 > s->size_of_headers)
        die("%s: the section table extends beyond SizeOfHeaders", s->path);

    s->image = xalloc(s->image_size, 1);
    memcpy(s->image, file, s->size_of_headers);
    s->nsects = nsects;
    s->sects = xalloc(nsects, sizeof *s->sects);
    const uint8_t *sh = opt + optsize;
    for (int i = 0; i < nsects; i++, sh += 40) {
        Sect *x = &s->sects[i];
        memcpy(x->name, sh, 8);
        x->vsize = rd32(sh + 8);
        x->rva = rd32(sh + 12);
        x->rawsize = rd32(sh + 16);
        x->rawoff = rd32(sh + 20);
        x->chars = rd32(sh + 36);
        if (!x->vsize)
            x->vsize = x->rawsize;
        uint32_t n = x->rawsize < x->vsize ? x->rawsize : x->vsize;
        if (n && (uint64_t)x->rawoff + n > fsize)
            n = x->rawoff < fsize ? (uint32_t)(fsize - x->rawoff) : 0;
        if ((uint64_t)x->rva + x->vsize > s->image_size)
            die("%s: section %.8s exceeds the image", s->path, x->name);
        if (n)
            memcpy(s->image + x->rva, file + x->rawoff, n);
    }
    /* Sections must not overlap: the image is a flat copy. */
    for (int i = 0; i < nsects; i++)
        if (!s->sects[i].vsize)
            continue;
    for (int i = 0; i < nsects; i++)
        for (int j = i + 1; j < nsects; j++) {
            const Sect *a = &s->sects[i], *b = &s->sects[j];
            if (a->rva < b->rva + b->vsize && b->rva < a->rva + a->vsize)
                die("%s: sections %.8s and %.8s overlap", s->path, a->name, b->name);
        }
    s->section_align = salign;

    /* imports: regular only; delay imports are refused (they leave dynamic behavior).
     * descriptors are walked until an all-zero entry, bounded by the directory */
    uint32_t dir_end = s->dd[1][0] + s->dd[1][1];
    for (uint32_t rva = s->dd[1][0];
         s->dd[1][0] && rva + 20 <= s->image_size && rva < dir_end; rva += 20) {
        const uint8_t *d = rva_mem(s, rva, 20);
        uint32_t oft = rd32(d), name = rd32(d + 12), ft = rd32(d + 16);
        if (!oft && !name && !ft)
            break;
        const char *dll = rva_str(s, name);
        if (!dll)
            refuse(s->path, rva, "import descriptor DLL name not readable");
        /* kernel drivers link against ntoskrnl.exe (some build trees store the abbreviation
         * ntkrnlmp) and the legacy drivers also import HAL.dll; both modules are
         * fronts of the same linker kernel shim, whose names decide below */
        if (strcasecmp(dll, "ntoskrnl.exe") && strcasecmp(dll, "ntkrnlmp.exe") && strcasecmp(dll, "ntoskrnl") &&
            strcasecmp(dll, "ntkrnlmp") &&
            strcasecmp(dll, "hal.dll"))
            refuse(s->path, rva, "imports from module '%s': only ntoskrnl.exe (and hal.dll) is supported at this point "
                                 "(the translation refuses rather than guess)", dll);
        if (!ft)
            refuse(s->path, rva, "import descriptor without a FirstThunk array");
        /* the DLL name string next to the descriptor */
        const char *dlle = rva_str(s, name);
        if (dlle)
            add_skip(s, name, name + (uint32_t)strlen(dlle) + 1);
        parse_thunks(s, oft ? oft : ft, ft);
        add_skip(s, rva, rva + 20);
    }

    /* the PE-declared metadata the sweep must never read as code */
    if (s->dd[0][0])
        add_skip(s, s->dd[0][0], s->dd[0][0] + s->dd[0][1]);
    if (s->dd[1][0])
        add_skip(s, s->dd[1][0], s->dd[1][0] + s->dd[1][1]);
    if (s->dd[13][0])
        refuse(s->path, s->dd[13][0], "delay imports are not supported (the translation refuses dynamic behavior)");
    if (s->dd[9][0])
        refuse(s->path, s->dd[9][0], "a TLS directory is not supported in a translated driver");

    qsort(s->imps, s->nimps, sizeof *s->imps, imp_cmp);
    free(file);
}

/* base relocation tables: every writable-target absolute reference becomes a
 * relocation; everything else keeps its bytes (the image copy preserves the
 * image-relative distances of everything that is not writable). */
static void parse_relocs(Sys *s)
{
    uint32_t rva = s->dd[5][0], size = s->dd[5][1];
    if (!rva || !size)
        return; /* COFF relocations stripped: fine for a kernel image whose references are fixed */
    add_skip(s, rva, rva + size);
    if ((uint64_t)rva + size > s->image_size)
        die("%s: base relocation directory outside the image", s->path);
    uint32_t p = rva, end = rva + size;
    while (p + 8 <= end) {
        uint32_t page = rd32(rva_mem(s, p, 8));
        uint32_t blk = rd32(rva_mem(s, p + 4, 4));
        if (blk < 8 || (blk & 3) || p + blk > end)
            die("%s: bad base relocation block at RVA 0x%x", s->path, p);
        for (uint32_t k = 8; k < blk; k += 2) {
            uint16_t e = rd16(rva_mem(s, p + k, 2));
            uint32_t off = page + (e & 0xfff);
            uint32_t type = e >> 12;
            if (!type) /* ABSOLUTE: padding */
                continue;
            const uint8_t *q;
            uint64_t v;
            switch (type) {
            case 1: /* HIGH: 16 high bits of an address */
            case 2: /* LOW */
                refuse(s->path, off, "base relocation type %u is not supported in a translated driver", type);
                return;
            case RELOC_HIGHLOW:
                q = rva_mem(s, off, 4);
                v = rd32(q);
                break;
            case RELOC_DIR64:
                q = rva_mem(s, off, 8);
                v = rd64(q);
                break;
            default:
                refuse(s->path, off, "base relocation type %u is not supported in a translated driver", type);
                return;
            }
            /* the stored value is an absolute VA: subtract the preferred base to get the RVA */
            if (v < s->pref_base || v - s->pref_base >= s->image_size) {
                refuse(s->path, off,
                       "base relocation %s at an address outside the image (stored 0x%llx, base 0x%llx): the "
                       "translation refuses pointers it cannot vouch for",
                       type == RELOC_DIR64 ? "DIR64" : "HIGHLOW", (unsigned long long)v,
                       (unsigned long long)s->pref_base);
                return;
            }
            add_rel(s, off, type, v - s->pref_base);
        }
        p += blk;
    }
}

static int rel_cmp(const void *a, const void *b)
{
    const Reloc *x = a, *y = b;
    return x->site_rva < y->site_rva ? -1 : x->site_rva > y->site_rva;
}

/* ---------- x86-64 decoder (linear sweep) ----------
 *
 * The decoder exists to find every rip-relative reference in executable
 * sections. It must know instruction boundaries exactly: a wrong length
 * either misses a real reference (which then keeps stale bytes) or reads a
 * displacement out of the middle of an instruction (which then adds a
 * relocation that corrupts real code). It is therefore a complete decoder
 * for the non-VEX x86-64 instruction encodings, and refuses everything it
 * cannot vouch for. Coverage over a section is total: every byte is part of
 * a decoded instruction, an int3 padding run, or the decoder refuses.
 *
 * What is refused here (never guessed):
 *   - VEX (C4/C5/EVEX 62) encodings: drivers built with /arch:AVX;
 *   - fs/gs segment prefixes ([fs:]/[gs:]): on Windows those reach the TEB
 *     and the KPCR, absolute determinants of the image's semantics;
 *   - 32-bit addressing (prefix 67) and 32-bit absolute operands, which
 *     cannot carry a vmalloc address;
 *   - port I/O (IN/OUT), interrupts (INT n), CLI/STI/HLT, WBINVD/INVD,
 *     control/debug register moves, system table loads, RDMSR/WRMSR,
 *     SYSENTER/SYSCALL: control of the machine per se; LFENCE etc. accepted;
 *   - memory offsets (mov al,[moffs]) addressing absolute u64.
 */

/* per-opcode flags */
#define R__ FR

enum {
    FM     = 1u << 0, /* modrm follows */
    FI8    = 1u << 1,
    FI32   = 1u << 2, /* imm32, or imm16 with the operand-size 66 prefix */
    FI16   = 1u << 3,
    FR8    = 1u << 4,
    FR32   = 1u << 5,
    FIW    = 1u << 6, /* imm64 with REX.W, else imm32/imm16 (mov B8-BF) */
    FR     = 1u << 7, /* refuse */
    FPRI   = 1u << 8, /* privileged READ (IN, RDMSR): --allow-privileged-read */
    FPWR   = 1u << 9, /* privileged WRITE (OUT, WRMSR): --allow-privileged-write */
    FHALT  = 1u << 10, /* HLT: --allow-privileged-halt */
    FMO    = 1u << 11, /* moffs64 absolute form (A0-A3 with REX.W only) */
    FN     = 0u,
};

/* the operator's hardware-consent flags, set by sysko_main and read by the
 * sweep. Nothing here decides for the user: without the flags the sweep
 * reports a named refusal when it hits one of these opcodes */
static int g_allow_hw_read, g_allow_hw_write, g_allow_hw_halt;
#define HW_ALLOW_READ  (g_allow_hw_read)
#define HW_ALLOW_WRITE (g_allow_hw_write)

/* 1-byte opcodes, x86-64 (prefix bytes are consumed before the table). */
static const uint16_t tbl1[256] = {
    /* 00-0F add/or/adc/sbb/and/sub/xor/cmp: r/m,r and imm */
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    /* 10-1F */
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    /* 20-2F */
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    /* 30-3F */
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    FM,   FM,   FM,   FM,   FI8,  FI32, FR,   FR,
    /* 40-4F REX (the prefix loop consumes them; unreachable) */
    FR,   FR,   FR,   FR,   FR,   FR,   FR,   FR,
    FR,   FR,   FR,   FR,   FR,   FR,   FR,   FR,
    /* 50-5F push r / pop r */
    FN,   FN,   FN,   FN,   FN,   FN,   FN,   FN,
    FN,   FN,   FN,   FN,   FN,   FN,   FN,   FN,
    /* 60-6F: 62 EVEX, 63 movsxd, 64/65/66/67 prefixes, 68 push imm32,
     * 69 imul imm32, 6A push imm8, 6B imul imm8, 6C-6F ins/outs (ports) */
    FR,   FR,   FR,   FM,   FR,   FR,   FR,   FR,
    FI32, FM|FI32, FI8, FM|FI8, FR, FR, FR, FR,
    /* 70-7F jcc rel8 */
    FR8,  FR8,  FR8,  FR8,  FR8,  FR8,  FR8,  FR8,
    FR8,  FR8,  FR8,  FR8,  FR8,  FR8,  FR8,  FR8,
    /* 80-8F: group1 imm8 / imm32 / imm8sign; test/xchg/mov/seg/lea/pop */
    FM|FI8, FM|FI32, FR, FM|FI8, FM, FM, FM, FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 90-9F: nop/xchg, cwde, cdq, fwait, pushf/popf/sahf/lahf */
    FN,   FN,   FN,   FN,   FN,   FN,   FN,   FN,
    FN,   FN,   FR,   FN,   FN,   FN,   FN,   FN,
    /* A0-A3: mov al/eAX <-> [moffs]: the absolute 64-bit forms (REX.W) are
     * the compiler's other idiom for the kernel shared data page; without
     * REX.W the 32-bit moffs stays refused */
    FMO,  FMO,  FMO,  FMO,  FN,   FN,   FN,   FN,
    FI8,  FI32, FN,   FN,   FN,   FN,   FN,   FN,
    /* B0-BF: mov imm */
    FI8,  FI8,  FI8,  FI8,  FI8,  FI8,  FI8,  FI8,
    FIW,  FIW,  FIW,  FIW,  FIW,  FIW,  FIW,  FIW,
    /* C0-CF: shift imm; ret imm16; ret; VEX; mov imm; enter; leave; retf */
    FM|FI8, FM|FI8, FI16, FN, FR, FR, FM|FI8, FM|FI32,
    FI16|FI8, FN, FI16, FI16, FR,   FI8,  FR,   FR,
    /* D0-DF: shifts; x87 */
    FM,   FM,   FM,   FM,   FR,   FR,   FR,   FR,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* E0-EF: loop/jrcxz rel8; in/out ports; call/jmp rel32; jmp rel8.
     * E4-E5 = IN AL/EAX,imm8; E6-E7 = OUT imm8,AL/EAX; EC-EF = IN/OUT DX.
     * IN and RDMSR are privileged reads; OUT and WRMSR, privileged writes:
     * both are the operator's explicit consent, never a default */
    FR8,  FR8,  FR8,  FR8,  FPRI|FI8, FPRI|FI8, FPWR|FI8, FPWR|FI8,
    FR32, FR32, FR,   FR8,  FPRI,     FPRI,     FPWR,     FPWR,
    /* F0-F2 patterns are prefixes; F1 icebp; F4 hlt; F5 cmc; F6/F7 grp3.
     * FA/FB = CLI/STI are accepted without a consent flag: interrupt
     * control is a legitimate ring-0 instruction a Windows driver may use,
     * unlike port/MSR access and HLT, which touch the machine outside the
     * driver's normal reach and stay behind the flags */
    FN,   FN,   FN,   FN,   FHALT, FN,  FM,   FM,
    FN,   FN,   FN,   FN,   FN,   FN,   FM,   FM,
};

/* two-byte opcodes (0F xx) */
static const uint16_t tbl2[256] = {
    /* 00-0F */
    FM,   FR,   FM,   FM,   FR,   FR,   FR,   FR,
    FR,   FR,   FR,   FN,   FR,   FM,   FR,   FR,
    /* 10-1F: SSE moves; hint nops / endbr */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 20-2F: CR/DR refused */
    FR,   FR,   FR,   FR,   FR,   FR,   FR,   FR,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 30-3F: WRMSR(30) RDTSCP? no: 31 RDTSC accepted, RDMSR(32) privileged
     * read, RDPMC(33) accepted, sysenter/sysexit/getsec; escapes */
    FPWR, FN,   FPRI, FN,   FR,   FR,   FR,   FR,
    FN,   FN,   FR,   R__,  R__,  R__,  R__,  R__,
    /* 40-4F: cmov */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 50-5F */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 60-6F */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* 70-7F: pshuf + imm; group shifts; 78/79 vmread/write; 7C-7F SSE */
    FM|FI8, FM|FI8, FM|FI8, FM|FI8, FM, FM, FM, FM,
    FR,   FR,   FR,   FR,   FM,   FM,   FM,   FM,
    /* 80-8F: jcc rel32 */
    FR32, FR32, FR32, FR32, FR32, FR32, FR32, FR32,
    FR32, FR32, FR32, FR32, FR32, FR32, FR32, FR32,
    /* 90-9F: setcc */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* A0-AF */
    FN,   FN,   FN,   FM,   FM|FI8, FM, R__, R__,
    FN,   FN,   R__,  FM,   FM|FI8, FM, FM, FM,
    /* B0-BF */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FR,   FR,   FM|FI8, FM, FM, FM, FM,   FM,
    /* C0-CF */
    FM,   FM,   FM|FI8, FM, FM|FI8, FM|FI8, FM|FI8, FM,
    FN,   FN,   FN,   FN,   FN,   FN,   FN,   FN,
    /* D0-DF */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* E0-EF */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    /* F0-FF */
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FM,
    FM,   FM,   FM,   FM,   FM,   FM,   FM,   FR,
};

/* 0F 71/72/73: modrm-with-imm8 group shifts (pshufw/shuffle/srl/sra/sll) */
static const uint16_t *tbl2_fixed(void)
{
    static uint16_t t[256];
    static int once;
    if (!once) {
        memcpy(t, tbl2, sizeof t);
        t[0x71] = t[0x72] = t[0x73] = FM | FI8;
        t[0xA6] = t[0xA7] = FR;
        once = 1;
    }
    return t;
}

/* three-byte 0F 38 xx: everything has modrm; SHA1/SHA2 (C8-CF) adds imm8 */
static const uint16_t tbl38[256] = {
    [0x00 ... 0xFF] = FM,
    [0xC8 ... 0xCF] = FM | FI8,
};

/* three-byte 0F 3A xx: everything has modrm and imm8 */
static const uint16_t tbl3a[256] = {
    [0x00 ... 0xFF] = FM | FI8,
};

static void hexctx(const uint8_t *p, size_t n, char *out, size_t outn)
{
    size_t k = 0;
    for (size_t i = 0; i < n && k + 3 < outn; i++)
        k += (size_t)snprintf(out + k, outn - k, "%s%02x", i ? " " : "", p[i]);
    out[k] = 0;
}

/* failure helper of dec64: prints the context when asked to */
#define BADRET do { \
    if (getenv("ANYWIN_SYSKO_DBG")) \
        fprintf(stderr, "dec64 bad L%d +%zu: %02x %02x %02x %02x %02x\n", (int)__LINE__, \
                (size_t)(long)(p - start), start[0], start[1], start[2], start[3], start[4]); \
    return -1; \
} while (0)

/* decode one instruction at p (avail bytes available).
 * fills: *lenp (length), *disp_off (byte offset within the instruction of a
 * rip-relative or branch displacement field, -1 when none) and *disp_size
 * (1 or 4). Returns 0 (decoded), 1 (= int3: the sweep stops here) or -1
 * (undecodable: the translation must refuse). */

static int dec64(const uint8_t *p, size_t avail, size_t *lenp, long *disp_off, size_t *disp_size)
{
    const uint8_t *start = p;
    int rex_w = 0, rex_b = 0, rex = 0, osz = 0, was_f3 = 0;
    uint8_t m = 0, b2 = 0;
    long disp = -1;
    size_t dsize = 0;
    unsigned short flags;

    /* prefixes: legacy + one REX */
    for (;;) {
        if (!avail)
            BADRET;
        uint8_t b = *p;
        if (b >= 0x40 && b <= 0x4F) {
            if (rex)
                BADRET;
            rex = 1;
            rex_w = b & 8;
            rex_b = b & 1;
            p++;
            avail--;
            if (avail && (*p == 0x2E || *p == 0x26 || *p == 0x36 || *p == 0x3E || *p == 0x66 || *p == 0x67 ||
                          *p == 0x64 || *p == 0x65 || *p == 0xF0 || *p == 0xF2 || *p == 0xF3))
                BADRET; /* nothing may follow the REX prefix but the opcode */;
            continue;
        }
        if (b == 0x66) {
            osz = 1;
        } else if (b == 0xF3) {
            was_f3 = 1;
        } else if (b == 0x2E || b == 0x26 || b == 0x36 || b == 0x3E || b == 0xF0 || b == 0xF2) {
            /* branch hints and cs/ds/ss/es overrides: no-ops on x86-64 */
        } else if (b == 0x64 || b == 0x65) {
            BADRET; /* fs:[...] / gs:[...]: TEB and KPCR on Windows */;
        } else if (b == 0x67) {
            BADRET; /* 32-bit addressing */;
        } else if (b == 0xC4 || b == 0xC5 || b == 0x62) {
            BADRET; /* VEX / EVEX */;
        } else {
            break;
        }
        p++;
        avail--;
    }
    if (!avail)
        BADRET;
    uint8_t b1 = *p++;
    avail--;

    if (b1 == 0x0F) {
        if (!avail)
            BADRET;
        b2 = *p++;
        avail--;
        if (b2 == 0x38 || b2 == 0x3A) {
            if (!avail)
                BADRET;
            uint8_t b3 = *p++;
            avail--;
            flags = (b2 == 0x38 ? tbl38 : tbl3a)[b3];
        } else {
            flags = tbl2_fixed()[b2];
            if (b2 == 0xB8 && was_f3)
                flags = FM; /* popcnt */
        }
    } else {
        flags = tbl1[b1];
    }
    if (flags & (FPRI | FPWR | FHALT)) {
        /* the operator's explicit hardware consent, decided HERE with a
         * named refusal instead of a decode failure */
        int wr = (flags & FPWR) != 0;
        int ha = (flags & FHALT) != 0;
        if ((wr && !g_allow_hw_write) || (ha && !g_allow_hw_halt) ||
            (!wr && !ha && !g_allow_hw_read))
            return -2;
    }
    if (flags & FR)
        BADRET;
    if (b1 == 0xCC) { /* int3: MSVC pads with runs of them; stop and resume after */
        *lenp = 1;
        *disp_off = -1;
        *disp_size = 0;
        return 1;
    }

    /* 0F 71/72/73 are the whole-modrm group shifts with an imm8: the ISA
     * encodes them REGISTER-ONLY (psrlw xmm, imm8). A mod field below 3 is
     * not an instruction the processor ever executes, and a decoder that
     * swallows it would translate bytes it cannot vouch for; capstone
     * rejects them, so the check would disagree with the sweep later. */
    if (b1 == 0x0F && (flags & FI8) && (b2 == 0x71 || b2 == 0x72 || b2 == 0x73) &&
        avail && (*p >> 6) != 3)
        BADRET;

    if (flags & FMO) {
        /* the absolute moffs64 forms exist only with REX.W */
        if (!rex_w)
            BADRET;
        if (avail < 8)
            BADRET;
        disp = (long)(p - start);
        dsize = 8;
        p += 8;
        avail -= 8;
    } else if (flags & FM) {
        if (!avail)
            BADRET;
        m = *p++;
        avail--;
        uint8_t mod = m >> 6, rm = m & 7;
        if (mod == 3) {
            /* register form: no displacement */;
        } else if (rm == 4) { /* SIB byte */
            if (!avail)
                BADRET;
            uint8_t sib = *p++;
            avail--;
            uint8_t base = sib & 7;
            if (mod == 0 && base == 5) {
                /* base absent (absolute disp32) unless REX.B selects r13 */
                if (!rex_b)
                    BADRET; /* absolute 32-bit */
                dsize = 4;
                disp = -2; /* a plain disp32 follows; not rip-relative */
            }
            if (mod == 1) {
                if (!avail)
                    BADRET;
                p++;
                avail--;
            } else if (mod == 2 || ((mod == 0 && base == 5))) {
                if (avail < 4)
                    BADRET;
                p += 4;
                avail -= 4;
            }
        } else if (rm == 5) {
            if (mod == 0) {
                /* rip-relative disp32. REX.B is redundant on this encoding:
                 * the mod=00/rm=101 form is the disp32 slot itself, and a
                 * bare [r13] without a displacement is not encodable, so a
                 * prefixed rm=101 still resolves relative to RIP. */
                if (avail < 4)
                    BADRET;
                disp = (long)(p - start);
                dsize = 4;
                p += 4;
                avail -= 4;
            } else if (mod == 1) {
                if (!avail)
                    BADRET;
                p++;
                avail--;
            } else {
                if (avail < 4)
                    BADRET;
                p += 4;
                avail -= 4;
            }
        } else { /* rm 0-3, 6-7: register base form */
            if (mod == 1) {
                if (!avail)
                    BADRET;
                p++;
                avail--;
            } else if (mod == 2) {
                if (avail < 4)
                    BADRET;
                p += 4;
                avail -= 4;
            }
        }
    }
    (void)rex_w, (void)rex, (void)osz;

    /* branch displacements and immediates */
    if (flags & FR8) {
        if (!avail)
            BADRET;
        disp = (long)(p - start);
        dsize = 1;
        p++;
        avail--;
    } else if (flags & FR32) {
        if (avail < 4)
            BADRET;
        disp = (long)(p - start);
        dsize = 4;
        p += 4;
        avail -= 4;
    } else {
        if (flags & FI8) {
            if (!avail)
                BADRET;
            p++;
            avail--;
        }
        if (flags & FI16) {
            if (avail < 2)
                BADRET;
            p += 2;
            avail -= 2;
        }
        if (flags & FI32) {
            size_t n = osz ? 2 : 4;
            if (avail < n)
                BADRET;
            p += n;
            avail -= n;
        }
        if (flags & FIW) {
            size_t n = rex_w ? 8 : (osz ? 2 : 4);
            if (avail < n)
                BADRET;
            p += n;
            avail -= n;
        }
    }
    /* group 3 (F6/F7): TEST r/m carries an immediate for reg 0 and 1 */
    if (b1 == 0xF6 || b1 == 0xF7) {
        uint8_t reg = (m >> 3) & 7;
        if (reg == 0 || reg == 1) {
            size_t n = b1 == 0xF6 ? 1 : (osz ? 2 : 4);
            if (avail < n)
                BADRET;
            p += n;
            avail -= n;
        }
    }
    *lenp = (size_t)(p - start);
    *disp_off = disp;
    *disp_size = disp >= 0 ? dsize : 0;
    return 0;
}

/* ---------- executable scan ----------
 * Linear sweep of every executable, non-discarded section. Every
 * rip-relative or branch displacement is resolved to an image RVA;
 * references whose target lies in writable memory are recorded for
 * relocation there. Coverage is complete and refusing. */

/* classification of a reference target:
 * 0: inside the image copy (read-only bytes, headers or padding; the
 *    Windows distance is preserved by construction, no relocation needed)
 * 1: inside writable memory (the merged writable copy; needs a relocation)
 * 2: inside a section the translation does not emit (refuse) */
static int target_kind(const Sys *s, uint32_t rva)
{
    /* the owning section decides: only truly writable bytes live at a
     * translated RVA; the merged writable span may carry read-only sections
     * between two writable ones, and those stay in the image copy */
    for (int i = 0; i < s->nsects; i++) {
        const Sect *x = &s->sects[i];
        if (rva >= x->rva && rva < x->rva + x->vsize) {
            if (!x->i_emit)
                return 2;
            return (x->chars & PE_MEM_WRITE) ? 1 : 0;
        }
    }
    /* one past the end of a writable section is a legitimate C pointer
     * (a loop limit reached, a NULL-check tail): its address must be the
     * writable copy's own one-past slot, so it relocates like writable
     * memory. It is never dereferenced; a section end is exactly where the
     * merged copy's slot arithmetic lands one element past the last byte. */
    for (int i = 0; i < s->nsects; i++) {
        const Sect *x = &s->sects[i];
        if (rva == x->rva + x->vsize && x->i_emit && (x->chars & PE_MEM_WRITE))
            return 1;
    }
    /* the headers and the padding between sections are part of the image copy */
    return 0;
}

static void add_bnd(Sys *s, uint32_t rva, size_t len)
{
    s->bnds = xgrow(s->bnds, &s->nbnds, &s->cbnds, sizeof *s->bnds);
    s->bnds[s->nbnds++] = (Bnd){rva, len};
}

static void add_run(Sys *s, uint32_t beg, uint32_t end, int anchor)
{
    s->runs = xgrow(s->runs, &s->nruns, &s->cruns, sizeof *s->runs);
    uint32_t cend = end;
    if (anchor)
        for (int q = 0; q < s->npd; q++)
            if (s->pd[q].beg == beg) {
                cend = s->pd[q].end;
                break;
            }
    s->runs[s->nruns++] = (Run){beg, end, anchor, cend};
}

static int run_cmp(const void *a, const void *b)
{
    const Run *x = a, *y = b;
    return x->beg < y->beg ? -1 : x->beg > y->beg;
}

/* Parse the exception directory (.pdata): each RUNTIME_FUNCTION names the
 * exact byte extent of one function. The Windows loader itself decides
 * what is code from these extents, so the sweep anchors on them: every
 * extent restarts the linear decode at its own start, which cannot be
 * poisoned by whatever the junk decode does in the gaps between extents. */
static void parse_pdata(Sys *s)
{
    s->npd = 0;
    uint32_t rva = s->dd[3][0], size = s->dd[3][1];
    if (!rva || !size)
        return;
    if ((uint64_t)rva + size > s->image_size)
        die("%s: exception directory outside the image", s->path);
    if (size % 12)
        refuse(s->path, rva, "exception directory size %u is not a multiple of the "
                             "12-byte RUNTIME_FUNCTION", size);
    for (uint32_t n = 0; n < size / 12; n++) {
        uint32_t beg = rd32(rva_mem(s, rva + n * 12, 4));
        uint32_t end = rd32(rva_mem(s, rva + n * 12 + 4, 4));
        if (!beg || !end || end <= beg || beg >= s->image_size || end > s->image_size)
            refuse(s->path, rva + n * 12, "RUNTIME_FUNCTION extent 0x%x..0x%x is not a "
                                          "sane image range", beg, end);
        s->pd = xgrow(s->pd, &s->npd, &s->cpd, sizeof *s->pd);
        s->pd[s->npd++] = (Run){beg, end};
    }
    qsort(s->pd, s->npd, sizeof *s->pd, run_cmp);
    int j = 0;
    for (int i = 0; i < s->npd; i++) {
        if (j && s->pd[i].beg <= s->pd[j - 1].end) {
            if (s->pd[i].end > s->pd[j - 1].end)
                s->pd[j - 1].end = s->pd[i].end;
        } else {
            s->pd[j++] = s->pd[i];
        }
    }
    s->npd = j;
}

/* the Windows kernel-mode shared data page (KUSER_SHARED_DATA) and the range
 * of addresses inside it the rewrite accepts */
#define KSD_BASE 0xfffff78000000000ull
#define KSD_END  0xfffff78000001000ull

/* Sweep one run of code from run_beg to run_end. Returns 0 after a refusal. */
static int sweep_run(Sys *s, uint32_t o, uint32_t end)
{
    char hex[80];
    uint32_t beg = o;
    while (o < end) {
        const uint8_t *p = s->image + o;
        if (*p == 0x00) {
            /* a run of zero bytes ending exactly at the run's end is
             * alignment padding, as legitimate as the int3 runs */
            uint32_t e = o;
            while (e < end && s->image[e] == 0)
                e++;
            if (e == end) {
                add_bnd(s, o, 1);
                return 1;
            }
        }
        if (*p == 0xCC) { /* int3 padding: each byte is its own boundary */
            add_bnd(s, o, 1);
            o++;
            continue;
        }
        size_t len, dsize;
        long dispoff;
        int r = dec64(p, end - o, &len, &dispoff, &dsize);
        if (r < 0) {
            hexctx(s->image + o, end - o < 8 ? end - o : 8, hex, sizeof hex);
            if (r == -2)
                refuse(s->path, o, "privileged hardware instruction (IN/OUT/RDMSR/WRMSR/HLT) "
                                   "refused: a translated driver owning real ports and MSRs "
                                   "is the operator's explicit choice; pass "
                                   "--allow-privileged-read, --allow-privileged-write and/or "
                                   "--allow-privileged-halt; bytes %s", hex);
            else
                refuse(s->path, o, "instruction bytes %s cannot be decoded; the translation "
                                   "refuses rather than guess", hex);
            return 0;
        }
        if (getenv("ANYWIN_SYSKO_BOUNDS"))
            fprintf(stderr, "bnd 0x%x len %zu\n", o, len);
        add_bnd(s, o, len);
        /* the shared data idiom: movabs reg,<page address> immediately
         * followed by a load through that same register. Only this exact
         * adjacency is translated; anything else that keeps the page
         * address in play is refused at the end of the scan. */
        if ((p[0] & 0xfe) == 0x48 && (p[1] & 0xf8) == 0xb8 && len == 10) {
            uint64_t imm = rd64(p + 2);
            if (imm >= KSD_BASE && imm < KSD_END) {
                s->ksd_reg = (p[1] & 7) + ((p[0] & 1) << 3);
                s->ksd_rva = o;
            } else
                s->ksd_reg = -1;
        } else if (s->ksd_reg >= 0 &&
                   (p[0] == 0x8b || ((p[0] & 0xf0) == 0x40 && p[1] == 0x8b))) {
            size_t oplen = (p[0] & 0xf0) == 0x40 ? 2 : 1;
            const uint8_t *m = p + oplen; /* the ModRM byte */
            unsigned mod = m[0] >> 6, rm = m[0] & 7;
            int hit = 0;
            size_t expect = oplen + 1;
            if (mod != 3) {
                if (rm == 4) {
                    /* SIB byte: the base register must be the literal's
                     * register and there must be no index */
                    expect++;
                    hit = oplen + 2 <= len && (m[1] & 7) == (unsigned)s->ksd_reg &&
                          ((m[1] >> 3) & 7) == 4;
                } else if (mod == 0 && rm == 5)
                    hit = 0; /* a rip-relative load: not this register */
                else
                    hit = rm + ((p[0] & 1) << 3) == (unsigned)s->ksd_reg;
                if (hit && mod == 1)
                    expect++;
                else if (hit && mod == 2)
                    expect += 4;
                if (hit && expect == len) {
                    if (s->ksd_rva < beg)
                        refuse(s->path, o, "the kernel shared data literal at RVA 0x%x and the "
                                           "load through its register sit in different "
                                           "functions; the translation refuses rather than "
                                           "assume they belong together", s->ksd_rva);
                    add_ksd(s, s->ksd_rva + 2);
                }
            }
            s->ksd_reg = -1;
        } else
            s->ksd_reg = -1;
        if (dsize == 8) {
            /* a moffs64 form: the field is an absolute address, not a
             * displacement; the only absolute 64-bit addresses a translated
             * driver may carry are reads of the kernel shared data page */
            uint64_t imm = rd64(s->image + o + (uint32_t)dispoff);
            if (imm < KSD_BASE || imm >= KSD_END)
                refuse(s->path, o + (uint32_t)dispoff,
                       "an absolute 64-bit address (0x%llx) outside the kernel shared data page "
                       "cannot be relocated; the translation refuses rather than guess",
                       (unsigned long long)imm);
            if (p[1] == 0xa2 || p[1] == 0xa3)
                refuse(s->path, o, "a driver writes to the kernel shared data page; the "
                                   "translation refuses rather than corrupt the shim's copy");
            add_ksd(s, o + (uint32_t)dispoff);
            o += (uint32_t)len;
            continue;
        }
        if (dsize) {
            /* RIP is the end of the whole instruction: the disp32 of a
             * rip-relative form is not always the last field (mov r/m, imm
             * carries the immediate after the displacement) */
            uint32_t disprva = o + (uint32_t)dispoff;
            int64_t d = dsize == 1 ? (int8_t)s->image[disprva] : (int32_t)rd32(s->image + disprva);
            int64_t t64 = (int64_t)o + (int64_t)len + d;
            if (dsize == 1 && (int64_t)disprva + 1 != o + (int64_t)len) {
                refuse(s->path, disprva, "a rel8 displacement is not the last field of its "
                                         "instruction: not encodable as a relocation");
                return 0;
            }
            if (t64 < 0 || t64 >= (int64_t)s->image_size) {
                hexctx(s->image + o, end - o < 8 ? end - o : 8, hex, sizeof hex);
                refuse(s->path, disprva,
                       "reference target RVA 0x%llx outside the image (instruction bytes %s); "
                       "not a real instruction as decoded",
                       t64 < 0 ? 0ull : (unsigned long long)t64, hex);
                return 0;
            }
            uint32_t target = (uint32_t)t64;
            int k = target_kind(s, target);
            if (k == 2) {
                refuse(s->path, disprva,
                       "reference targets RVA 0x%x in section %.8s, which the translation does "
                       "not emit (discarded data the driver still references)", target,
                       sect_at(s, target)->name);
                return 0;
            }
            if (dsize == 4 && len < dispoff + 4) {
                refuse(s->path, o, "decoder inconsistency: the displacement runs past the "
                                   "instruction end");
                return 0;
            }
            add_rip(s, disprva, o, target, dsize == 4 ? (int)(len - (size_t)dispoff - dsize) : 0);
            s->rips[s->nrips - 1].w = k == 1;
        }
        o += (uint32_t)len;
    }
    return 1;
}

static void scan_code(Sys *s)
{
    /* the skip list: sorted and merged */
    qsort(s->skip, s->nskip, sizeof *s->skip, run_cmp);
    int j = 0;
    for (int i = 0; i < s->nskip; i++) {
        if (j && s->skip[i].beg <= s->skip[j - 1].end) {
            if (s->skip[i].end > s->skip[j - 1].end)
                s->skip[j - 1].end = s->skip[i].end;
        } else {
            s->skip[j++] = s->skip[i];
        }
    }
    s->nskip = j;
    for (int k = 0; k < s->nskip; k++)
        for (int q = 0; q < s->npd; q++)
            if (s->pd[q].beg >= s->skip[k].beg && s->pd[q].beg < s->skip[k].end)
                refuse(s->path, s->pd[q].beg,
                       "a .pdata function extent starts inside metadata the PE declares "
                       "(imports/pdata/reloc/export); the translation refuses the overlap");

    unsigned char *fl = calloc(1, s->image_size);
    if (!fl)
        die("out of memory");
    for (int k = 0; k < s->nskip; k++) {
        memset(fl + s->skip[k].beg, 1, s->skip[k].end - s->skip[k].beg);
    }
    for (int q = 0; q < s->npd; q++) {
        if (!fl[s->pd[q].beg])
            fl[s->pd[q].beg] = 2;
    }

    for (int i = 0; i < s->nsects; i++) {
        Sect *x = &s->sects[i];
        if (!(x->chars & PE_MEM_EXECUTE) || !x->i_emit)
            continue;
        if (x->chars & PE_MEM_WRITE)
            refuse(s->path, x->rva,
                   "section %.8s is writable and executable; a translated module is never given "
                   "executable writable memory", x->name);
        uint32_t base = x->rva, end = x->rva + x->vsize;
        uint32_t o = base;
        while (o < end) {
            if (fl[o] == 1) {
                o++;
                continue;
            }
            uint32_t runb = o;
            while (o < end && fl[o] != 1) {
                if (fl[o] == 2 && o != runb) {
                    add_run(s, runb, o, fl[runb] == 2 || !s->npd);
                    runb = o;
                }
                o++;
            }
            add_run(s, runb, o, fl[runb] == 2 || !s->npd);
        }
    }
    free(fl);

    if (getenv("ANYWIN_SYSKO_BOUNDS"))
        for (int k = 0; k < s->nruns; k++)
            fprintf(stderr, "run %d: 0x%x..0x%x cend=0x%x code=%d\n", k, s->runs[k].beg,
                    s->runs[k].end, s->runs[k].cend, s->runs[k].code);
    s->ksd_reg = -1;
    for (int k = 0; k < s->nruns; k++)
        if (!sweep_run(s, s->runs[k].beg, s->runs[k].end))
            return;
    if (s->ksd_reg >= 0)
        refuse(s->path, s->ksd_rva,
               "a kernel shared data page address (0xfffff780%08x) is materialized but never "
               "consumed by the recognized movabs+load idiom; the translation refuses rather "
               "than guess where the pointer is used", (unsigned)(s->ksd_rva & 0xffff));
}

/* ---------- layout ---------- */

/* classify every section: image copy / merged writable copy / discarded.
 * Everything allocated and not discardable is emitted. Executable and
 * read-only bytes go into the image copy (.aw_img); writable bytes also go
 * into the merged writable copy (.aw_data), whose initial contents are a
 * copy of the section bytes. */
static void layout(Sys *s)
{
    s->img_end = s->image_size;
    uint32_t lo = 0, hi = 0;
    int have_w = 0;
    for (int i = 0; i < s->nsects; i++) {
        Sect *x = &s->sects[i];
        if (x->chars & 0x08000000u ? 0 : 0)
            ; /* IMAGE_SCN_MEM_DISCARDABLE is the only skip reason below */
        /* discardable CODE (WinDDK's INIT sections) is emitted: a driver's
         * entry point frequently lives there and our loader does not
         * discard; only discardable DATA (e.g. a .rsrc blob) may go */
        x->i_emit = ((x->chars & PE_MEM_EXECUTE) || !(x->chars & PE_MEM_DISCARDABLE)) &&
                    x->vsize;
        if ((x->chars & PE_MEM_WRITE) && (x->chars & PE_MEM_EXECUTE)) {
            if ((x->chars & PE_MEM_DISCARDABLE) && (x->chars & PE_CNT_CODE)) {
                /* pre-Windows-8 toolchains mark the discarded initialization
                 * code writable (the Windows loader of that era mapped
                 * driver pages RWX); nothing legitimately writes that code
                 * after init, and the shim never writes it, so the write
                 * bit is dropped as an era artifact instead of excusing a
                 * driver class. Any other W+X section is refused below. */
                fprintf(stderr, "anywin: %s: dropping the era write bit on discardable "
                        "initialization code\n", s->path);
                x->chars &= ~PE_MEM_WRITE;
            } else {
                x->i_emit = 0;
                refuse(s->path, x->rva, "section %.8s is writable and executable: the loader of "
                                        "translated modules refuses W+X memory", x->name);
            }
        }
        if (x->i_emit && (x->chars & PE_MEM_WRITE)) {
            uint32_t e = x->rva + x->vsize;
            if (!have_w || x->rva < lo)
                lo = x->rva;
            if (!have_w || e > hi)
                hi = e;
            have_w = 1;
        }
    }
    if (have_w) {
        s->data_lo = lo;
        s->data_hi = hi;
    }
    (void)0;
}

/* ---------- unified replacement sites ----------
 * One sorted stream of every byte span the emitted .S replaces inside the
 * image copy and inside the writable copy: IAT slots (.quad api), and every
 * base-relocated pointer (DIR64; its target decides between aw_img and
 * aw_data). Rip-relative references need a relocation only when their target
 * lies in writable memory; image-internal references keep their bytes, since
 * the image copy preserves every image-relative distance of the bytes it
 * carries. */

static int site_cmp(const void *a, const void *b)
{
    const Site *x = a, *y = b;
    return x->rva < y->rva ? -1 : x->rva > y->rva;
}

static int rip_w_cmp(const void *a, const void *b)
{
    const RipRel *x = a, *y = b;
    return x->disp_rva < y->disp_rva ? -1 : x->disp_rva > y->disp_rva;
}

static void resolve_sites(Sys *s)
{
    /* IAT slots must live in emitted memory */
    for (int i = 0; i < s->nimps; i++) {
        const Sect *x = sect_at(s, s->imps[i].slot_rva);
        if (!x || !x->i_emit)
            refuse(s->path, s->imps[i].slot_rva,
                   "IAT slot of import %s lies in %.8s, which the translation does not emit",
                   s->imps[i].func, x ? x->name : "?");
    }
    /* base relocations: DIR64 always becomes a reference (the stored absolute
     * value is preferred-base specific); HIGHLOW is refused; fixups that live
     * in discarded memory are skipped, as Windows discards the memory too */
    s->nsites = 0;
    s->sites = NULL;
    int cap = 0;
    for (int i = 0; i < s->nrels; i++) {
        Reloc *r = &s->rels[i];
        const Sect *x = sect_at(s, r->site_rva);
        if (!x || !x->i_emit)
            continue;
        uint32_t target = (uint32_t)r->value;
        int k = target_kind(s, target);
        if (k == 2)
            refuse(s->path, r->site_rva,
                   "pointer at RVA 0x%x targets RVA 0x%x in section %.8s, which the translation "
                   "does not emit", r->site_rva, target, sect_at(s, target)->name);
        if (r->type == RELOC_HIGHLOW)
            refuse(s->path, r->site_rva,
                   "HIGHLOW (32-bit absolute) pointer at RVA 0x%x: on x86-64 the rebased value does "
                   "not fit its 32-bit slot; the translation refuses rather than truncate",
                   r->site_rva);
        if (cap == s->nsites) {
            cap = cap ? cap * 2 : 64;
            s->sites = realloc(s->sites, cap * sizeof *s->sites);
            if (!s->sites)
                die("out of memory");
        }
        s->sites[s->nsites++] = (Site){r->site_rva, 8, 1, i};
    }
    int has_iat = s->nimps;
    for (int i = 0; i < has_iat; i++) {
        if (cap == s->nsites) {
            cap = cap ? cap * 2 : 64;
            s->sites = realloc(s->sites, cap * sizeof *s->sites);
            if (!s->sites)
                die("out of memory");
        }
        s->sites[s->nsites++] = (Site){s->imps[i].slot_rva, 8, 0, i};
    }
    for (int i = 0; i < s->nksd; i++) {
        if (cap == s->nsites) {
            cap = cap ? cap * 2 : 64;
            s->sites = realloc(s->sites, cap * sizeof *s->sites);
            if (!s->sites)
                die("out of memory");
        }
        s->sites[s->nsites++] = (Site){s->ksd[i].imm_rva, 8, 2, i};
    }
    qsort(s->sites, s->nsites, sizeof *s->sites, site_cmp);
    for (int i = 1; i < s->nsites; i++)
        if (s->sites[i].rva < s->sites[i - 1].rva + s->sites[i - 1].size)
            refuse(s->path, s->sites[i].rva,
                   "two replacement byte spans collide at RVA 0x%x: the decoder disagrees with "
                   "the relocation tables", s->sites[i].rva);

    /* rip-relative sites whose target is writable, sorted, non-colliding */
    s->nwrips = 0;
    s->wrips = NULL;
    int wcap = 0;
    for (int i = 0; i < s->nrips; i++)
        if (s->rips[i].w) {
            if (wcap == s->nwrips) {
                wcap = wcap ? wcap * 2 : 64;
                s->wrips = realloc(s->wrips, wcap * sizeof *s->wrips);
                if (!s->wrips)
                    die("out of memory");
            }
            s->wrips[s->nwrips++] = s->rips[i];
        }
    qsort(s->wrips, s->nwrips, sizeof *s->wrips, rip_w_cmp);
    {
        int i = 0, j = 0;
        while (i < s->nwrips && j < s->nsites) {
            uint32_t a = s->wrips[i].disp_rva;
            uint32_t b = s->sites[j].rva;
            if (a + 4 <= b)
                i++;
            else if (b + s->sites[j].size <= a)
                j++;
            else
                refuse(s->path, a,
                       "a rip-relative reference lands on a replaced pointer at RVA 0x%x: the "
                       "decoder disagrees with the relocation tables", b);
        }
    }

    /* imports: every name must be implemented by the runtime kernel shim */
    for (int i = 0; i < s->nimps; i++)
        if (!api_known(s->imps[i].func))
            refuse(s->path, s->imps[i].slot_rva,
                   "import %s(): the runtime kernel shim (runtime/ntk) does not provide it; the "
                   "translation refuses rather than produce silent failures", s->imps[i].func);
}

/* ---------- emission ---------- */

static void emit_quoted(FILE *o, const char *s)
{
    fputc('"', o);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            fputc('\\', o);
        fputc(*s, o);
    }
    fputc('"', o);
}

/* one emission stream: write image bytes [lo,hi), breaking at replacement
 * sites (whose bytes the expressions overwrite) and at writable-target
 * rip-relative disps (only in code) */
static void emit_span(FILE *o, const Sys *s, const char *binfile, uint32_t lo, uint32_t hi)
{
    /* first site and first writable rip site at or past lo */
    int i = 0;
    while (i < s->nsites && s->sites[i].rva < lo)
        i++;
    int w = 0;
    while (w < s->nwrips && s->wrips[w].disp_rva < lo)
        w++;
    uint32_t p = lo;
    while (p < hi) {
        uint32_t next = hi;
        int kind = 0, idx = -1; /* 0 none, 1 site, 2 rip */
        if (i < s->nsites && s->sites[i].rva < next) {
            next = s->sites[i].rva;
            kind = 1;
            idx = i;
        }
        if (w < s->nwrips && s->wrips[w].disp_rva < next) {
            next = s->wrips[w].disp_rva;
            kind = 2;
            idx = w;
        }
        if (kind == 0)
            break;
        if (next > p) {
            uint32_t q = next;
            while (q > p && s->image[q - 1] == 0)
                q--;
            if (q > p)
                fprintf(o, "\t.incbin \"%s\", %u, %u\n", binfile, p, q - p);
            if (next > q)
                fprintf(o, "\t.zero %u\n", next - q);
            p = next;
        }
        if (kind == 1) {
            const Site *v = &s->sites[idx];
            if (v->kind == 0) {
                fprintf(o, "\t.quad %s\n", s->imps[v->idx].func);
            } else if (v->kind == 2) {
                /* the movabs immediate becomes the shim's shadow of the
                 * Windows kernel shared data page */
                uint64_t imm = rd64(rva_mem(s, v->rva, 8));
                fprintf(o, "\t.quad awnt_ksd_shadow+%u\n", (unsigned)(imm - 0xfffff78000000000ull));
            } else {
                uint32_t tb = (uint32_t)s->rels[v->idx].value;
                int k = target_kind(s, tb);
                fprintf(o, "\t.quad %s+%u\n", k == 1 ? "aw_data" : "aw_img",
                        k == 1 ? tb - s->data_lo : tb);
            }
            p += v->size;
            i++;
        } else {
            const RipRel *wr = &s->wrips[idx];
            /* the RIP the instruction uses is the end of the whole instruction;
             * when the displacement is not its last field (an immediate follows
             * it) the relocation must compensate for those bytes too */
            long addend = (long)wr->target - (long)s->data_lo - (long)wr->trail;
            if (addend >= 0)
                fprintf(o, "\t.long aw_data+%lu-.-4\n", (unsigned long)addend);
            else
                fprintf(o, "\t.long aw_data-%lu-.-4\n", (unsigned long)-addend);
            p += 4;
            w++;
        }
    }
    if (p < hi) {
        uint32_t q = hi;
        while (q > p && s->image[q - 1] == 0)
            q--;
        if (q > p)
            fprintf(o, "\t.incbin \"%s\", %u, %u\n", binfile, p, q - p);
        if (hi > q)
            fprintf(o, "\t.zero %u\n", hi - q);
    }
}

/* the .S: the image copy (.aw_img), the merged writable copy (.aw_data) and
 * the init/cleanup stubs (.aw_stub) */
static void gen_assembly(const Sys *s, const char *bindir, const char *binfile)
{
    char path[16384];
    snprintf(path, sizeof path, "%s/%s.S", bindir, s->name);
    FILE *o = fopen(path, "w");
    if (!o)
        die("cannot write %s: %s", path, strerror(errno));
    fprintf(o, "/* generated by anywin --sys-to-ko from %s: do not edit */\n\n", s->path);

    fprintf(o, "\t.section .aw_img,\"ax\",@progbits\n\t.globl aw_img\naw_img:\n");
    emit_span(o, s, binfile, 0, s->image_size);

    fprintf(o, "\t.section .aw_data,\"aw\",@progbits\n\t.globl aw_data\n\t.p2align 4\naw_data:\n");
    if (s->data_hi > s->data_lo)
        emit_span(o, s, binfile, s->data_lo, s->data_hi);

    fprintf(o, "\t.section .aw_stub,\"ax\",@progbits\n\t.p2align 6\n");
    fprintf(o, "\t.globl init_module\n\t.type init_module,@function\ninit_module:\n");
    /* SysV and MS agree that rbx and rbp are callee-saved. The kernel calls
     * init_module/cleanup_module with the Linux stack preference of 8 bytes
     * (-mpreferred-stack-boundary=3), not the SysV/images 16: whether the
     * entry is 16-aligned depends on the caller, so the stub must establish
     * the alignment the MS-ABI image expects by itself (save rsp in rbp,
     * force rsp to 16). If not, the first movaps in MSVC prologues faults
     * and the kernel panics (seen on 7.0.0-generic). The 32 bytes below the
     * frame are the MS-ABI shadow space the DriverEntry call needs.
     * awnt_driver_claim serializes translated drivers: the shim keeps one
     * emulated DRIVER_OBJECT, so a second concurrent driver must fail its
     * init instead of racing the first one.	Return -EBUSY = -16. */
    fprintf(o, "\t/* DriverEntry(image+entry, registry path) with the emulated DRIVER_OBJECT */\n");
    fprintf(o, "\tendbr64\n"); /* IBT: the kernel calls this entry indirectly */
    fprintf(o, "\tpushq %%rbp\n\tmovq %%rsp, %%rbp\n\tandq $-16, %%rsp\n");
    fprintf(o, "\tpushq %%rbx\n\tpushq %%r12\n");
    /* the full MS-ABI shadow space (32 bytes); the pushes keep rsp 16-byte
     * aligned for the calls and sit above it, outside the callee's home area */
    fprintf(o, "\tsubq $32, %%rsp\n");
    fprintf(o, "\tcall awnt_driver_claim\n\ttestl %%eax, %%eax\n\tjne 2f\n");
    fprintf(o, "\tmovabsq $aw_img+%u, %%rbx\n", s->entry_rva);
    fprintf(o, "\tcall awnt_fpu_enter\n");
    fprintf(o, "\tcall awnt_driver_object\n\tmovq %%rax, %%r12\n");
    fprintf(o, "\tcall awnt_regpath\n\tmovq %%rax, %%rdx\n");
    fprintf(o, "\tmovq %%r12, %%rcx\n"); /* rcx is caller-saved across the regpath call */
    fprintf(o, "\tcall *%%rbx\n");
    fprintf(o, "\tmovl %%eax, %%edi\n");
    fprintf(o, "\tcall awnt_fpu_leave\n");
    /* success: severity 0 */
    fprintf(o, "\ttestl %%edi, %%edi\n\tjs 1f\n\txorl %%eax, %%eax\n\tjmp 3f\n");
    fprintf(o, "1:\tcall awnt_driver_release\n\tmovl $-5, %%eax\n\tjmp 3f\n");
    fprintf(o, "2:\tmovl $-16, %%eax\n\tjmp 3f\n");
    fprintf(o, "3:\taddq $32, %%rsp\n\tpopq %%r12\n\tpopq %%rbx\n\tmovq %%rbp, %%rsp\n\tpopq %%rbp\n\tret\n");
    fprintf(o, "\t.size init_module,.-init_module\n");
    fprintf(o, "\t.globl cleanup_module\n\t.type cleanup_module,@function\ncleanup_module:\n");
    fprintf(o, "\tendbr64\n"); /* IBT: the kernel calls this entry indirectly */
    fprintf(o, "\tpushq %%rbp\n\tmovq %%rsp, %%rbp\n\tandq $-16, %%rsp\n");
    fprintf(o, "\tsubq $32, %%rsp\n"); /* the MS-ABI shadow space for the unload call */
    fprintf(o, "\tcall awnt_fpu_enter\n");
    fprintf(o, "\tcall awnt_driver_unload\n");
    fprintf(o, "\tcall awnt_fpu_leave\n");
    fprintf(o, "\tcall awnt_driver_release\n");
    fprintf(o, "\txorl %%eax, %%eax\n\tmovq %%rbp, %%rsp\n\tpopq %%rbp\n\tret\n\t.size cleanup_module,.-cleanup_module\n");
    /* module metadata: proprietary, honest about what the image is, so
     * modpost taints the kernel instead of pretending the driver is free
     * software (the shim, which is ours, claims GPL itself) */
    fprintf(o, "\t.section .modinfo,\"aMS\",@progbits,1\n");
    fprintf(o, "\t.asciz \"license=Proprietary\"\n");
    fprintf(o, "\t.asciz \"description=%s translated by anywin --sys-to-ko\"\n", s->name);
    fprintf(o, "\t.asciz \"author=anywin --sys-to-ko\"\n");
    if (fclose(o))
        die("write error on %s", path);
}

static void gen_makefile(const Sys *s, const char *bindir)
{
    char path[16384];
    snprintf(path, sizeof path, "%s/Makefile", bindir);
    FILE *o = fopen(path, "w");
    if (!o)
        die("cannot write %s: %s", path, strerror(errno));
    fprintf(o, "# generated by anywin --sys-to-ko from %s: do not edit\n", s->path);
    fprintf(o, "obj-m += %s.o\n", s->name);
    /* one object: the assembly is the module. objtool disassembles
     * executable sections and the image copy carries data bytes the tool
     * already vouched for; the per-file opt-out is the supported way */
    fprintf(o, "OBJECT_FILES_NON_STANDARD_%s.o := y\n", s->name);
    /* the image the assembly .incbin's lives in this directory; kbuild runs
     * the assembler with the kernel tree as cwd, so the directory must come
     * from the include path */
    fprintf(o, "asflags-y += -I$(src)\n");
    fprintf(o, "# the stubs call awnt_* from the anywin ntk shim; set NTSHIM to the\n");
    fprintf(o, "# directory the shim was built in so modpost resolves those symbols\n");
    fprintf(o, "# (without it modpost warns about undefined symbols and insmod fails)\n");
    fprintf(o, "NTSHIM ?= $(src)/../ntk\n");
    fprintf(o, "export KBUILD_EXTRA_SYMBOLS = $(NTSHIM)/Module.symvers\n");
    fprintf(o, "all:\n\t$(MAKE) -C /lib/modules/$$(uname -r)/build M=$$PWD modules\n");
    fprintf(o, "clean:\n\t$(MAKE) -C /lib/modules/$$(uname -r)/build M=$$PWD clean\n");
    fclose(o);
}

static void emit_bin(const Sys *s, const char *bindir)
{
    char path[16384];
    snprintf(path, sizeof path, "%s/%s_image.bin", bindir, s->name);
    FILE *o = fopen(path, "wb");
    if (!o)
        die("cannot write %s: %s", path, strerror(errno));
    if (fwrite(s->image, 1, s->image_size, o) != s->image_size)
        die("write error on %s", path);
    fclose(o);
}

static void emit(Sys *s, const char *bindir)
{
    parse_pdata(s);
    layout(s);
    scan_code(s);
    resolve_sites(s);
    /* sites and writable rip spans must not straddle the boundary of the
     * writable copy inside the image stream */
    for (int i = 0; i < s->nsites; i++)
        if (s->data_lo && s->data_lo > s->sites[i].rva && s->data_lo < s->sites[i].rva + s->sites[i].size)
            refuse(s->path, s->sites[i].rva, "a relocated pointer straddles the start of the "
                                             "writable copy (RVA 0x%x)", s->data_lo);
    emit_bin(s, bindir);
    /* the assembly embeds the image by its bare file name and the Makefile
     * hands the module's own directory to the assembler (-I$(src)): the
     * generated module then builds anywhere, from any path, because kbuild
     * runs the assembler from the kernel tree but gas searches .incbin in
     * the -I paths too */
    char binfile[64];
    snprintf(binfile, sizeof binfile, "%s_image.bin", s->name);
    gen_assembly(s, bindir, binfile);
    gen_makefile(s, bindir);
    printf("anywin: %s: %u imports, %u relocated pointers, %u rip-relative references (%u to "
           "writable memory), %u shared-data reads, %u bytes of image, module dir %s\n",
           s->path, s->nimps, s->nsites, s->nrips, s->nwrips, s->nksd, s->image_size, bindir);
}

/* path of tests/sysko/check_dis.py, found next to the tool binary */
static void helper_path(char *out, size_t outn)
{
    /* The verifier ships with the source tree, but the executable may be
     * built anywhere (make BUILD=...), so its own directory cannot be used
     * to find the script. The Makefile bakes the source-tree path in at
     * build time; ANYWIN_CHECK_DIS overrides it for an installed tree. */
    const char *env = getenv("ANYWIN_CHECK_DIS");
#ifdef ANYWIN_CHECK_DIS_DEFAULT
    const char *built = ANYWIN_CHECK_DIS_DEFAULT;
#else
    const char *built = NULL;
#endif

    if (!env) {
        if (built && !access(built, R_OK)) {
            snprintf(out, outn, "%s", built);
            return;
        }
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n <= 0)
            die("check: cannot locate the tool binary");
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (!slash)
            die("check: cannot locate the tool binary");
        *slash = 0;
        snprintf(out, outn, "%s/../tests/sysko/check_dis.py", exe);
        char real[4096];
        if (!realpath(out, real))
            die("check: %s not found (the --check verifier needs it; pip install capstone)", out);
        snprintf(out, outn, "%s", real);
        return;
    }
    snprintf(out, outn, "%s", env);
}

/* ---------- host-side check (--check): never the kernel ----------
 * The generated assembly is compiled and link-checked, then the module's
 * relocations are applied exactly as the kernel would apply them (val = S + A,
 * pc-relative types subtract the relocation address) at simulated bases, and
 * the result is disassembled with objdump, an independent decoder. The check
 * refuses when
 *   - objdump's instruction boundaries disagree with the scan, over any
 *     executable section, or
 *   - any rip-relative reference of the relocated image resolves into the
 *     stale bytes of a writable section (a site the scan missed) or outside
 *     the image. */

/* an ELF section of the object the check reads */
typedef struct {
    uint32_t type, link, entsize, size, info;
    uint64_t off;
} ESec;

typedef struct {
    uint8_t *f;
    size_t n;
    ESec *sh;
    uint16_t nsh, shstrndx;
    char **names;
} EObj;

static void e_load(EObj *e, const char *path)
{
    if (file_read(path, &e->f, &e->n))
        die("check: cannot read %s", path);
    if (e->n < 64 || memcmp(e->f, "\177ELF\2\1", 6) || rd16(e->f + 16) != 1)
        die("check: %s: not a relocatable x86-64 ELF object", path);
    e->nsh = rd16(e->f + 0x3c);
    e->shstrndx = rd16(e->f + 0x3e);
    uint64_t shoff = rd64(e->f + 0x28);
    uint16_t entsz = rd16(e->f + 0x3a);
    if (!e->nsh || shoff + (uint64_t)e->nsh * entsz > e->n)
        die("check: %s: corrupt section table", path);
    e->sh = xalloc(e->nsh, sizeof *e->sh);
    for (int i = 0; i < e->nsh; i++) {
        const uint8_t *h = e->f + shoff + (size_t)i * entsz;
        /* layout: name(4) type(4) flags(8) addr(8) off(8) size(8) link(4) info(4) align(8) entsz(8) */
        e->sh[i].type = rd32(h + 4);
        e->sh[i].off = rd64(h + 24);
        e->sh[i].size = rd32(h + 32);
        e->sh[i].link = rd32(h + 40);
        e->sh[i].info = rd32(h + 44);
        e->sh[i].entsize = rd32(h + 56);
    }
    e->names = xalloc(e->nsh, sizeof *e->names);
    if (e->shstrndx < e->nsh && e->sh[e->shstrndx].off + e->sh[e->shstrndx].size <= e->n) {
        const char *tbl = (const char *)e->f + e->sh[e->shstrndx].off;
        size_t tbln = e->sh[e->shstrndx].size;
        for (int i = 0; i < e->nsh; i++) {
            uint32_t no = rd32(e->f + shoff + (size_t)i * entsz);
            if (no >= tbln)
                die("check: symbol name out of the string table");
            e->names[i] = strndup(tbl + no, tbln - no);
            if (!e->names[i])
                die("out of memory");
        }
    } else {
        for (int i = 0; i < e->nsh; i++)
            e->names[i] = strdup("");
    }
}

static void e_content(const EObj *e, int i, uint8_t **out, size_t *outn)
{
    if (i < 0 || i >= (int)e->nsh)
        die("check: bad section index");
    if (e->sh[i].type == 8) { /* SHT_NOBITS */
        *out = NULL;
        *outn = 0;
        return;
    }
    if (e->sh[i].off + e->sh[i].size > e->n)
        die("check: section beyond the file");
    *out = e->f + e->sh[i].off;
    *outn = e->sh[i].size;
}

static int e_find(const EObj *e, const char *nm)
{
    for (int i = 0; i < (int)e->nsh; i++)
        if (e->names[i] && !strcmp(e->names[i], nm))
            return i;
    return -1;
}

/* count of reloc entries of a .rela section */
static size_t e_nrela(const EObj *e, int i)
{
    if (e->sh[i].entsize != 24)
        die("check: unexpected Rela entry size");
    return e->sh[i].size / 24;
}

/* an int3 padding byte or a nop: single 0x90/0xCC, or a multi-byte nop
 * (0f 1f /r with any byte of 66/2e/3e/26/36/40-4f prefixes) */
static int is_padding(const uint8_t *b, size_t len)
{
    if (len == 1)
        return b[0] == 0x90 || b[0] == 0xCC;
    size_t k = 0;
    while (k < len && b[k] >= 0x40 && b[k] <= 0x4F)
        k++;
    while (k < len && (b[k] == 0x66 || b[k] == 0x2E || b[k] == 0x26 || b[k] == 0x36 ||
                       b[k] == 0x3E || b[k] == 0x3F))
        k++;
    if (k < len && b[k] == 0x0F) {
        k++;
        if (k < len && b[k] == 0x1F) {
            k++;
            return 1; /* modrm and displacement follow; objdump may split them */
        }
    }
    return 0;
}

/* a single-quoted shell word; paths from the operator may contain quotes */
static void sh_quote(char *out, size_t cap, const char *in)
{
    size_t o = 0;
    if (o + 1 < cap)
        out[o++] = '\'';
    for (size_t i = 0; in[i] && o + 5 < cap; i++) {
        if (in[i] == '\'') {
            memcpy(out + o, "'\\''", 4);
            o += 4;
        } else
            out[o++] = in[i];
    }
    if (o + 1 < cap)
        out[o++] = '\'';
    out[o] = 0;
}

static void check(Sys *s, const char *bindir)
{
    char cmd[16384], path[16384], qdir[8192], qhlp[8192], qimg[8192];
    char helper[8192];
    helper_path(helper, sizeof helper);
    sh_quote(qdir, sizeof qdir, bindir);
    sh_quote(qhlp, sizeof qhlp, helper);
    snprintf(cmd, sizeof cmd, "cd %s && cc -c -o awgencheck.o %s.S && ld -r -o awgencheck.ko awgencheck.o",
             qdir, s->name);
    if (system(cmd))
        die("%s: --check: the generated assembly does not assemble cleanly", s->path);
    snprintf(path, sizeof path, "%s/awgencheck.ko", bindir);
    EObj e;
    e_load(&e, path);

    /* simulated bases, far apart, exactly one section each. The gap between
     * .aw_img and .aw_data is derived from the image size: a fixed gap lets
     * the writable-copy window [dboff, dboff+dlen] overlap valid image RVAs
     * once SizeOfImage exceeds it, and a stale reference to an RVA inside
     * that overlap then passes as "a reference into the copy". */
    enum { IMG = 1, DATA = 2, STUB = 3, UND = 0 };
    uint64_t gap = ((uint64_t)s->image_size + 0xfffffull) & ~0xfffffull; /* 1 MiB aligned */
    if (gap < 0x100000ull)
        gap = 0x100000ull;
    uint64_t sim[4] = {0x100000000000ull, /* UND (no such symbol may exist) */
                      0x100000000000ull,            /* .aw_img */
                      0x100000000000ull + gap,      /* .aw_data, past the whole image */
                      0x100000000000ull + 2 * gap}; /* .aw_stub, another gap later */
    int *bcls = xalloc(e.nsh, sizeof *bcls);
    uint64_t *base = xalloc(e.nsh, sizeof *base);
    const char *anm[3] = {".aw_img", ".aw_data", ".aw_stub"};
    for (int i = 0; i < (int)e.nsh; i++) {
        bcls[i] = UND;
        for (int k = 0; k < 3; k++)
            if (!strcmp(e.names[i], anm[k]))
                bcls[i] = k + 1;
        base[i] = sim[bcls[i]];
    }

    /* symbols */
    int sym_i = e_find(&e, ".symtab");
    if (sym_i < 0)
        die("check: no symbol table in the object");
    uint8_t *syms;
    size_t symn;
    e_content(&e, sym_i, &syms, &symn);
    int nsym = (int)(symn / 24);
    uint64_t *sval = xalloc(nsym, sizeof *sval);
    for (int k = 0; k < nsym; k++) {
        const uint8_t *p = syms + (size_t)k * 24;
        uint16_t ndx = rd16(p + 6);
        sval[k] = ndx < e.nsh ? base[ndx] + rd64(p + 8) : sim[UND];
    }

    /* copy the emitted sections and apply the relocations, kernel-style */
    uint8_t *copy[4] = {NULL, NULL, NULL, NULL};
    size_t csize[4] = {0, 0, 0, 0};
    for (int i = 0; i < (int)e.nsh; i++)
        if (bcls[i]) {
            uint8_t *c;
            size_t n;
            e_content(&e, i, &c, &n);
            copy[bcls[i]] = xalloc(n ? n : 1, 1);
            csize[bcls[i]] = n;
            if (n)
                memcpy(copy[bcls[i]], c, n);
        }
    for (int i = 0; i < (int)e.nsh; i++) {
        if (e.sh[i].type != 4) /* SHT_RELA */
            continue;
        if (bcls[e.sh[i].info] == 0 && strcmp(e.names[i], ".rela.aw_img") &&
            strcmp(e.names[i], ".rela.aw_data") && strcmp(e.names[i], ".rela.aw_stub"))
            continue;
        int tcls = bcls[e.sh[i].info];
        if (!tcls)
            die("check: relocation section %s targets an unexpected section", e.names[i]);
        uint8_t *rela;
        size_t relan;
        e_content(&e, i, &rela, &relan);
        size_t cnt = relan / 24;
        for (size_t k = 0; k < cnt; k++) {
            const uint8_t *r = rela + k * 24;
            uint64_t roff = rd64(r);
            uint64_t info = rd64(r + 8);
            int64_t addend = (int64_t)rd64(r + 16);
            uint32_t sym = (uint32_t)(info >> 32);
            uint32_t type = (uint32_t)(info & 0xffffffff);
            if (sym >= (uint32_t)nsym)
                die("check: relocation against a bad symbol index");
            uint64_t s = sval[sym];
            int und = rd16(syms + (size_t)sym * 24 + 6) == 0; /* SHN_UNDEF */
            uint64_t P = base[e.sh[i].info] + roff;
            size_t rsize = type == 1 ? 8 : 4;
            if (roff + rsize > csize[tcls])
                die("check: relocation offset outside %s", e.names[i]);
            uint64_t val;
            switch (type) {
            case 0: /* NONE */
                continue;
            case 1: /* 64 */
                val = s + (uint64_t)addend;
                wr64(copy[tcls] + roff, val);
                break;
            case 2:   /* PC32 */
            case 4:   /* PLT32: the kernel treats it as PC32 */
                val = s + (uint64_t)addend - P;
                if (!und && (int64_t)val != (int32_t)(uint32_t)val)
                    die("check: PC32 relocation overflows (-EIO in the kernel)");
                wr32(copy[tcls] + roff, (uint32_t)val);
                break;
            case 10: /* 32 */
                val = s + (uint64_t)addend;
                if (val > 0xffffffffull)
                    die("check: R_X86_64_32 overflows (the kernel rejects the load)");
                wr32(copy[tcls] + roff, (uint32_t)val);
                break;
            case 11: /* 32S */
                val = s + (uint64_t)addend;
                if ((int64_t)val != (int32_t)val)
                    die("check: R_X86_64_32S overflows (the kernel rejects the load)");
                wr32(copy[tcls] + roff, (uint32_t)val);
                break;
            default:
                die("check: relocation type %u is not accepted by the kernel's module loader", type);
            }
        }
    }

    /* dump the relocated image copy and sweep every executable section with
     * the independent decoder (capstone) */
    static char imgpath[4096];
    snprintf(imgpath, sizeof imgpath, "%s/.check_img.bin", bindir);
    FILE *f = fopen(imgpath, "wb");
    if (!f)
        die("check: cannot write %s", path);
    if (csize[IMG] != s->image_size)
        die("check: image copy is %zu bytes, the PE image is %u", csize[IMG], s->image_size);
    if (fwrite(copy[IMG], 1, csize[IMG], f) != csize[IMG])
        die("check: write error");
    fclose(f);
    int fails = 0;
    for (int q = 0; q < s->nruns; q++) {
        /* every run is verified, not only the .pdata-anchored ones: the
         * sweep decodes the gaps linearly from the run start, so the
         * independent decoder can replay exactly those bytes. Leaf functions
         * outside .pdata live in these runs and deserve the same check. */
        uint32_t rbeg = s->runs[q].beg, rend = s->runs[q].cend;
        if (rend <= rbeg)
            continue;
        snprintf(path, sizeof path, "%s/.check_run%d.bin", bindir, q);
        f = fopen(path, "wb");
        if (!f)
            die("check: cannot write %s", path);
        fwrite(s->image + rbeg, 1, rend - rbeg, f);
        fclose(f);
        snprintf(cmd, sizeof cmd, "python3 '%s' bounds '%s' 0x%x", helper, path, rbeg);
        FILE *pp = popen(cmd, "r");
        if (!pp)
            die("check: cannot run the independent decoder");
        uint64_t *theirs = NULL;
        size_t *tlens = NULL;
        int n_theirs = 0, cap_theirs = 0;
        char line[256];
        while (fgets(line, sizeof line, pp)) {
            uint64_t a;
            size_t l;
            if (sscanf(line, "%lx %zu", &a, &l) == 2) {
                if (n_theirs == cap_theirs) {
                    cap_theirs = cap_theirs ? cap_theirs * 2 : 256;
                    theirs = realloc(theirs, cap_theirs * sizeof *theirs);
                    tlens = realloc(tlens, cap_theirs * sizeof *tlens);
                    if (!theirs || !tlens)
                        die("out of memory");
                }
                theirs[n_theirs] = a; /* the helper prints absolute image RVAs */
                tlens[n_theirs] = l;
                n_theirs++;
            }
        }
        if (pclose(pp) != 0)
            die("%s: --check: the independent decoder refused run 0x%x..0x%x", s->path, rbeg, rend);
        /* ours: the scan boundaries inside this code run */
        Bnd **ours = xalloc((size_t)s->nbnds + 1, sizeof *ours);
        int n_ours = 0;
        for (int bi = 0; bi < s->nbnds; bi++)
            if (s->bnds[bi].rva >= rbeg && s->bnds[bi].rva < rend)
                ours[n_ours++] = &s->bnds[bi];
        int u = 0, v = 0, missing = 0;
        while (u < n_ours && v < n_theirs) {
            if (ours[u]->rva == theirs[v]) {
                u++;
                v++;
                continue;
            }
            if (ours[u]->rva > theirs[v]) {
                /* a capstone start inside one of our instructions: allowed only
                 * inside padding (it should not happen at all) */
                if (u > 0 && theirs[v] < ours[u - 1]->rva + ours[u - 1]->len &&
                    is_padding(s->image + ours[u - 1]->rva, ours[u - 1]->len)) {
                    v++;
                    continue;
                }
                missing = 1;
                fprintf(stderr, "anywin: %s: --check: the independent decoder starts an instruction "
                                "at RVA 0x%llx inside ours in run 0x%x..0x%x\n",
                        s->path, (unsigned long long)theirs[v], rbeg, rend);
                break;
            }
            missing = 1;
            fprintf(stderr, "anywin: %s: --check: our boundary RVA 0x%x is missing in the independent "
                            "decoder in run 0x%x..0x%x\n", s->path, ours[u]->rva, rbeg, rend);
            break;
        }
        while (u < n_ours && !missing && v >= n_theirs) {
            if (!is_padding(s->image + ours[u]->rva, ours[u]->len)) {
                missing = 1;
                fprintf(stderr, "anywin: %s: --check: our boundary RVA 0x%x missing in the independent "
                                "decoder in run 0x%x..0x%x\n", s->path, ours[u]->rva, rbeg, rend);
            }
            u++;
        }
        free(ours);
        free(theirs);
        free(tlens);
        if (missing) {
            fails++;
            break;
        }
    }
    if (!fails) {
        /* every rip-relative reference of the relocated image must resolve
         * inside the image and never into the stale writable span.
         *
         * The arguments grow with the section and run counts, and a section's
         * RVA is printed in full, so a fixed estimate per pair is not a bound:
         * the buffer grows instead of appending past its end. */
        size_t spancap = 256, spanlen = 0;
        char *spanbuf = xalloc((int)spancap, 1);
        spanbuf[0] = 0;
        int nspan = 0;
        sh_quote(qimg, sizeof qimg, imgpath);
        snprintf(cmd, sizeof cmd,
                 "python3 %s staleruns %s 0x%llx 0x%llx 0x%llx 0x%x '", qhlp, qimg,
                 (unsigned long long)(sim[DATA] - sim[IMG]),
                 (unsigned long long)s->data_lo,
                 (unsigned long long)(s->data_hi - s->data_lo), s->image_size);
        for (int i = 0; i < s->nsects; i++) {
            if (!(s->sects[i].i_emit && (s->sects[i].chars & PE_MEM_WRITE)))
                continue;
            char pair[64];
            int pn = snprintf(pair, sizeof pair, "%s0x%x,0x%x", nspan ? ";" : "",
                     s->sects[i].rva, s->sects[i].rva + s->sects[i].vsize);
            if (pn < 0 || (size_t)pn >= sizeof pair)
                die("check: section span does not fit its buffer");
            if (spanlen + (size_t)pn + 1 > spancap) {
                spancap = (spanlen + (size_t)pn + 1) * 2;
                char *nb = realloc(spanbuf, spancap);
                if (!nb)
                    die("out of memory");
                spanbuf = nb;
            }
            memcpy(spanbuf + spanlen, pair, (size_t)pn + 1);
            spanlen += (size_t)pn;
            nspan++;
        }
        if (spanlen + 3 + 8 > spancap) {
            spancap = (spanlen + 3 + 8) * 2;
            char *nb = realloc(spanbuf, spancap);
            if (!nb)
                die("out of memory");
            spanbuf = nb;
        }
        strcat(spanbuf, "' '");
        spanlen += 3;
        int nrun = 0;
        for (int k = 0; k < s->nruns; k++) {
            char rpair[64];
            int pn = snprintf(rpair, sizeof rpair, "%s0x%x,0x%x", nrun++ ? ";" : "",
                     s->runs[k].beg, s->runs[k].cend);
            if (pn < 0 || (size_t)pn >= sizeof rpair)
                die("check: code run does not fit its buffer");
            if (spanlen + (size_t)pn + 1 > spancap) {
                spancap = (spanlen + (size_t)pn + 1) * 2;
                char *nb = realloc(spanbuf, spancap);
                if (!nb)
                    die("out of memory");
                spanbuf = nb;
            }
            memcpy(spanbuf + spanlen, rpair, (size_t)pn + 1);
            spanlen += (size_t)pn;
        }
        if (spanlen + 5 + 8 > spancap) {
            spancap = (spanlen + 5 + 8) * 2;
            char *nb = realloc(spanbuf, spancap);
            if (!nb)
                die("out of memory");
            spanbuf = nb;
        }
        strcat(spanbuf, "' 2>&1");
        if (strlen(spanbuf) + strlen(cmd) >= sizeof cmd)
            die("check: command too long");
        strcat(cmd, spanbuf);
        free(spanbuf);
        if (getenv("ANYWIN_SYSKO_DBG"))
            fprintf(stderr, "CMD: %s\n", cmd);
        snprintf(path, sizeof path, "%s/.check_stale.out", bindir);
        int helper_bad = system(cmd) != 0;
        FILE *pf = fopen(path, "r");
        if (pf) {
            char line2[512];
            while (fgets(line2, sizeof line2, pf))
                fputs(line2, stderr);
            fclose(pf);
        }
        if (helper_bad)
            die("%s: --check: the independent decoder found a fault", s->path);
    }
    if (fails)
        die("%s: --check failed: the translation is not impeccable, refusing", s->path);
    printf("anywin: %s: --check ok: the capstone sweep agrees with the scan and no rip-relative "
           "reference falls into stale writable bytes\n", s->path);
}

/* ---------- main ---------- */

/* mkdir -p of path (mode 0777) */
static void mkpath(const char *path)
{
    char tmp[2048];
    size_t n = strlen(path);
    if (n >= sizeof tmp)
        die("path too long");
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0777) && errno != EEXIST)
                die("cannot create %s: %s", tmp, strerror(errno));
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) && errno != EEXIST)
        die("cannot create %s: %s", tmp, strerror(errno));
}
/* ---------- main ---------- */

static void sanitize_name(const char *src, char *out, size_t outn)
{
    const char *b = src;
    for (const char *p = src; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    size_t n = strlen(b);
    if (n > 4 && !strcasecmp(b + n - 4, ".sys"))
        n -= 4;
    if (n > 32)
        n = 32;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = b[i];
        out[k++] = (isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.') ? c : '_';
        if (k + 1 >= outn)
            break;
    }
    out[k] = 0;
    if ((!out[0] || isdigit((unsigned char)out[0])) && k + 3 < outn) {
        memmove(out + 3, out, k + 1);
        memcpy(out, "aw_", 3);
    }
    if (!strcmp(out, "init_module") || !strcmp(out, "cleanup_module") || !strcmp(out, "module")) {
        size_t l = strlen(out);
        memmove(out + 3, out, l + 1);
        memcpy(out, "aw_", 3);
    }
}

static void usage(void)
{
    fprintf(stderr,
            "usage: anywin --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel\n"
            "              [options] driver.sys...\n"
            "  Translates a Windows kernel driver (.sys, x86-64) into a Linux module project (a\n"
            "  directory with <name>.S, <name>_image.bin and a kbuild Makefile): the image is copied\n"
            "  verbatim, every memory reference is an ELF relocation the kernel applies at insmod,\n"
            "  the entry becomes init_module/cleanup_module calling DriverEntry and DriverUnload.\n"
            "  Static translation: nothing interpreted or generated at run time. The runtime kernel\n"
            "  shim (runtime/ntk) provides the ntoskrnl functions; anything it does not provide,\n"
            "  and anything the decoder cannot vouch for, stops the translation loudly.\n"
            "  -o DIR         output directory (default: <driver>.ko); one subdirectory per driver\n"
            "  --check        host-side verification: assemble, apply the relocations the way the\n"
            "                 kernel does and re-sweep the code with capstone\n"
            "  --allow-privileged-read\n"
            "                 permit IN and RDMSR in the swept code: the driver will read real\n"
            "                 processor MSRs and I/O ports when it runs (read side effects count)\n"
            "  --allow-privileged-write\n"
            "                 permit OUT and WRMSR in the swept code: the driver will write real\n"
            "                 I/O ports and MSRs; an invalid MSR write can corrupt the system\n"
            "  --allow-privileged-halt\n"
            "                 permit HLT in the swept code: a HALT sleeps the core that runs it\n"
            "                 until the next interrupt (kernel-legal, rarely what a driver means)\n"
            "  -v             verbose\n");
    exit(2);
}

static const char **used_names;
static int nused_names, cused_names;

int sysko_main(int argc, char **argv)
{
    static const char guard[] = "--i-am-fully-aware-that-i-could-compromise-the-kernel";
    int see_guard = 0, do_check = 0;
    const char *outdir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sys-to-ko") || !strcmp(argv[i], "-v"))
            continue;
        else if (!strcmp(argv[i], guard))
            see_guard = 1;
        else if (!strcmp(argv[i], "--check"))
            do_check = 1;
        else if (!strcmp(argv[i], "--allow-privileged-read"))
            g_allow_hw_read = 1;
        else if (!strcmp(argv[i], "--allow-privileged-write"))
            g_allow_hw_write = 1;
        else if (!strcmp(argv[i], "--allow-privileged-halt"))
            g_allow_hw_halt = 1;
        else if (!strcmp(argv[i], "-o") && i + 1 < argc)
            outdir = argv[++i];
        else if (argv[i][0] == '-') {
            fprintf(stderr, "anywin: --sys-to-ko: unknown option %s\n", argv[i]);
            usage();
        }
    }
    if (!see_guard) {
        fprintf(stderr,
                "anywin: --sys-to-ko refuses to run without\n"
                "  --i-am-fully-aware-that-i-could-compromise-the-kernel\n"
                "The translated driver runs with full kernel privilege and a bug in it can corrupt or\n"
                "crash the host kernel. Test it only inside a virtual machine.\n");
        exit(1);
    }
    int nfiles = 0;
    const char **files = calloc((size_t)argc, sizeof *files);
    if (!files)
        die("out of memory");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sys-to-ko") || !strcmp(argv[i], guard) || !strcmp(argv[i], "--check") ||
            !strcmp(argv[i], "--allow-privileged-read") || !strcmp(argv[i], "--allow-privileged-write") ||
            !strcmp(argv[i], "--allow-privileged-halt"))
            continue;
        if (!strcmp(argv[i], "-o")) {
            i++;
            continue;
        }
        if (argv[i][0] == '-')
            continue;
        files[nfiles++] = argv[i];
    }
    if (!nfiles)
        usage();
    for (int i = 0; i < nfiles; i++) {
        Sys sys;
        memset(&sys, 0, sizeof sys);
        sys.path = files[i];
        char namebuf[64];
        sanitize_name(files[i], namebuf, sizeof namebuf);
        sys.name = strdup(namebuf);
        if (!sys.name)
            die("out of memory");
        load_pe(&sys);
        parse_relocs(&sys);
        char dirbuf[2048];
        char *base = outdir ? (char *)outdir : dirbuf;
        if (!outdir)
            snprintf(dirbuf, sizeof dirbuf, "%s", sys.name);
        char bindir[4096];
        snprintf(bindir, sizeof bindir, "%s/%s", base, sys.name);
        /* two input files can sanitize to the same project name; the second
         * would silently overwrite the first */
        for (int k = 0; k < nused_names; k++)
            if (!strcmp(used_names[k], sys.name))
                refuse(sys.path, 0,
                       "two input files map to the same output name '%s'; translate them "
                       "separately with -o", sys.name);
        if (nused_names == cused_names)
            used_names = realloc(used_names, (cused_names = cused_names ? cused_names * 2 : 8) *
                                                       sizeof *used_names);
        if (!used_names)
            die("out of memory");
        used_names[nused_names++] = sys.name;
        if (do_check) {
            /* publish only a verified project: build in a staging directory
             * and move it into place after --check ok; on a refusal the
             * staging directory is left behind for inspection */
            char stagedir[4200];
            snprintf(stagedir, sizeof stagedir, "%s.tmp", bindir);
            mkpath(stagedir);
            emit(&sys, stagedir);
            check(&sys, stagedir);
            if (rename(stagedir, bindir)) {
                if (errno != EEXIST && errno != ENOTEMPTY)
                    die("cannot move %s into place as %s: %s", stagedir, bindir, strerror(errno));
                /* a previous project of the same name: replace it wholesale,
                 * only after --check ok, so a stale .ko can never sit beside
                 * a fresh .S */
                char q[8192], rm[17000];
                sh_quote(q, sizeof q, bindir);
                snprintf(rm, sizeof rm, "rm -rf %s", q);
                if (system(rm))
                    die("cannot replace the previous project at %s", bindir);
                if (rename(stagedir, bindir))
                    die("cannot move %s into place as %s: %s", stagedir, bindir, strerror(errno));
            }
        } else {
            mkpath(bindir);
            emit(&sys, bindir);
        }
    }
    return 0;
}
