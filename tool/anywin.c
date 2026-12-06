/*
 * anywin - static Windows (PE32+ x86-64 or PE32 x86) to Linux (ELF x86-64 or i386) relinker.
 *
 * A 64-bit exe becomes an x86-64 ELF linked with libanywin.o; a 32-bit exe becomes an i386 ELF
 * linked with libanywin32.o (the same runtime sources built with -m32). Its DLLs must match it.
 *
 * The exe and the non-system DLLs it uses are "modules". Each module keeps its
 * preferred image base when that range is free, otherwise it is rebased to a
 * free slot (its base relocations are applied here, at build time). Every IAT
 * slot becomes a link-time reference: a system DLL function is the symbol
 * __aw_<module>_<func> provided by libanywin.o, an embedded DLL export is its
 * absolute address. Imports the runtime does not implement are bound to generated
 * weak stubs that report the missing function when (and only if) they are called.
 * A module table (runtime/modtab.h) describes the modules to the runtime.
 *
 * Nothing of the PE loader survives at runtime: no import resolution and no
 * relocation processing.  The output is an ordinary static ELF executable.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../runtime/modmap.h"
#include "x86_argbytes.h"

/*
 * Constants of runtime/modtab.h. The header is not included: its comments contain
 * a star-slash sequence in the middle of a word list, which closes the comment early,
 * so it does not compile as C. The emitted table (emit_table) follows the aw_module
 * layout there: 80 bytes, cls at 0, flags at 4, base at 8, size at 16, entry_rva at 20,
 * name at 24, export at 32, pdata at 40, tls at 48, why at 56, ndeps at 60, deps at 64,
 * reserved at 72.
 */
enum { MOD_APP = 0 };
enum { AW_MODF_EXE = 1, AW_MODF_DLL = 2, AW_MODF_STATIC = 4 };
enum { AW_WHY_EXE = 0, AW_WHY_IMPORT = 1, AW_WHY_STRING = 2, AW_WHY_BUNDLE = 3, AW_WHY_BUNDLE_ALL = 4 };

#define RT_SPAN 0x10000000ull    /* address range reserved for the runtime ELF */
#define SLOT_ALIGN 0x10000ull    /* rebased modules start on 64 KiB */
/* first slot for rebased modules and the top of their range: x86-64, and x86 (below the area where
 * the kernel places mmaps and the stack of a 32-bit process) */
#define FIRST_SLOT (pe32 ? 0x40000000ull : 0x180000000ull)
#define USER_TOP (pe32 ? 0xc0000000ull : 0x7f0000000000ull)

static int verbose;
static int pe32;              /* the exe is PE32 (x86): every module must be, the output is i386 */
static uint16_t want_machine; /* 0x8664 or 0x14c, from the exe */
/* link mode: -1 auto (dynamic when a module references a DLL backed by a system shared
 * library the runtime dlopens, e.g. opengl32 -> libGL), 0 static, 1 dynamic */
static int link_dynamic = -1;
static int needs_dynamic;
/* A module imported opengl32 or vulkan-1: those present through the host GPU driver, which needs an
 * X drawable (GLX, or the child window the Vulkan path makes) -- on Wayland there is neither, so the
 * runtime should pick X11 first for such a program even when a compositor answers.  Emitted into the
 * program as __aw_gpu_needs_x11. */
static int needs_gpu_x11;
static int saw_steam; /* the program embeds steam_api64/steam_api (--steam) */
static const char *needs_dynamic_why;
static int opt_steam;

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

static char *fmtstr(const char *fmt, ...)
{
    char *s;
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0)
        die("out of memory");
    va_end(ap);
    return s;
}

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, v); wr32(p + 4, v >> 32); }

static const char *base_of(const char *p)
{
    const char *b = p;
    for (; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    return b;
}

static int has_dll_ext(const char *s)
{
    size_t n = strlen(s);
    return n > 4 && !strcasecmp(s + n - 4, ".dll");
}

/* file names of loadable PE modules found in the program's folders: DLLs and Python
 * extension modules (.pyd, which are DLLs loaded by computed path) */
static int has_mod_ext(const char *s)
{
    size_t n = strlen(s);
    return has_dll_ext(s) || (n > 4 && !strcasecmp(s + n - 4, ".pyd"));
}

static char *real_of(const char *p)
{
    char *r = realpath(p, NULL);
    return r ? r : strdup(p);
}

/* identity of a DLL: lower-case basename without ".dll" */
static char *dll_key(const char *name)
{
    const char *b = base_of(name);
    size_t n = strlen(b);
    if (has_dll_ext(b))
        n -= 4;
    char *k = malloc(n + 1);
    for (size_t i = 0; i < n; i++)
        k[i] = tolower((unsigned char)b[i]);
    k[n] = 0;
    return k;
}

typedef struct {
    char name[9];
    uint32_t vaddr, vsize, rawoff, rawsize, chars;
} Section;

/* One import address table slot of a module. */
typedef struct {
    uint32_t slot_rva;
    char *dll;          /* DLL as imported */
    char *func;         /* function name, or "#ordinal" */
    int ord;            /* import by ordinal, else -1 */
    int delay;          /* delay-load descriptor */
    int bound;          /* 0: embedded delay-load target, the PE's own thunk stays */
    int abs;            /* 1: slot = address of an embedded export (target, rva) */
    int target;         /* module index of that export */
    uint32_t rva;       /* export RVA inside target */
    char *dsym;         /* default symbol __aw_<ns>_<func> */
    char *sym;          /* resolved symbol when !abs */
    char *tdll, *tfunc; /* final DLL and function (messages) */
    char *err;          /* link-time error: the import cannot be resolved */
} Import;

typedef struct {
    char *path, *name, *key; /* key: see dll_key(); name: path relative to the exe's folder */
    char *real, *dir;        /* canonical path (identity) and canonical folder (import search) */
    int why;                 /* AW_WHY_* (the best reason found) */
    int is_exe, processed, is_static;
    uint8_t *image;          /* SizeOfImage bytes, relocated in place when rebased */
    uint32_t image_size, size_of_headers, entry_rva;
    uint16_t subsystem;
    uint64_t pref_base, base;
    uint32_t dd[16][2];      /* data directories: RVA, size */
    uint16_t coff_chars;     /* COFF header Characteristics (IMAGE_FILE_*) */
    Section *sects;
    int nsects;
    Import *imps;
    int nimps, cimps;
    char **dlls;            /* import descriptor DLL names, in file order */
    int *dll_delay;
    int ndlls, cdlls;
    int *deps;              /* embedded modules statically imported (module table) */
    int ndeps, cdeps;
} Module;

typedef struct {
    char *path, *name;
    char *real, *dir; /* canonical path and folder */
    int dirno;        /* 0: the exe's folder tree, then --dll-path DIR */
    int x64;          /* a PE image for the exe's machine; other files are never used */
    int warned;       /* the "not an image for this machine" note was printed for it */
    int managed;      /* an IL-only .NET assembly: the CLR maps it from disk, never embedded */
} DllFile;

static Module *mods;
static int nmods, cmods;
static char *provided;      /* "__aw_..." symbols of the runtime, one per line */
static char *provided_code; /* the subset that is code (nm type T/t/W/i), one per line */
static int opt_count_calls; /* --count-calls: route runtime imports through counting thunks */
static char **cc_syms;      /* --count-calls: one counter per distinct runtime symbol */
static int ncc_syms, ccc_syms;
static char **dll_dirs;     /* [0] = the exe's folder, then --dll-path DIR */
static int ndll_dirs;
static char *exe_dir_real;  /* canonical folder of the exe: module names are relative to it */
static DllFile *dllfiles;
static int ndllfiles, cdllfiles;
static int saw_managed; /* discovery met a .NET assembly: the program runs managed code */
static char **bundles;
static int nbundles;
static int opt_no_dlls, opt_bundle_all;
static uint64_t rtbase;

/* ---------- runtime symbols ---------- */
/* MSVC decorated C++ names contain '@'. GNU ld reads a symbol name with '@' as a versioned
 * symbol, so two overloads that share the prefix before the first '@' (the narrow and wide
 * variants of a stream method, say) are a "multiple definition" error. The runtime object is
 * copied with every such name rewritten to "$at$"; the relinker builds the same names. */
static char *sanitize_sym(const char *s)
{
    size_t n = strlen(s), extra = 0;
    for (const char *p = s; *p; p++)
        if (*p == '@')
            extra += 3; /* "$at$" is four bytes for one */
    char *out = malloc(n + extra + 1);
    if (!out)
        die("out of memory");
    char *q = out;
    for (const char *p = s; *p; p++) {
        if (*p == '@') {
            memcpy(q, "$at$", 4);
            q += 4;
        } else {
            *q++ = *p;
        }
    }
    *q = 0;
    return out;
}


static int runtime_has(const char *sym)
{
    size_t n = strlen(sym);
    for (const char *s = provided; s && *s;) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == n && !memcmp(s, sym, n))
            return 1;
        if (!e)
            break;
        s = e + 1;
    }
    return 0;
}

static int list_has(const char *list, const char *sym)
{
    size_t n = strlen(sym);
    for (const char *s = list; s && *s;) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == n && !memcmp(s, sym, n))
            return 1;
        if (!e)
            break;
        s = e + 1;
    }
    return 0;
}

/* --count-calls: index of the counter of a runtime function import, or -1 (data, stub, ...) */
static int count_index(const char *sym)
{
    if (!opt_count_calls)
        return -1;
    for (int i = 0; i < ncc_syms; i++)
        if (!strcmp(cc_syms[i], sym))
            return i;
    if (!list_has(provided_code, sym))
        return -1;
    if (ncc_syms == ccc_syms) {
        ccc_syms = ccc_syms ? ccc_syms * 2 : 256;
        cc_syms = realloc(cc_syms, ccc_syms * sizeof *cc_syms);
    }
    cc_syms[ncc_syms] = (char *)sym;
    return ncc_syms++;
}

static int ns_has_symbols(const char *ns)
{
    char pre[300];
    snprintf(pre, sizeof pre, "__aw_%s_", ns);
    size_t pl = strlen(pre);
    for (const char *s = provided; s && *s;) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len > pl && !strncmp(s, pre, pl))
            return 1;
        if (!e)
            break;
        s = e + 1;
    }
    return 0;
}

/* a "system DLL" is one the runtime emulates (the namespace has symbols) */
static int is_system_dll(const char *name)
{
    char ns[256];
    snprintf(ns, sizeof ns, "%s", aw_normalize_module(name));
    return ns_has_symbols(ns);
}

/* ---------- PE parsing ---------- */

static uint8_t *rva_ptr(const Module *m, uint32_t rva, uint32_t len)
{
    if ((uint64_t)rva + len > m->image_size)
        die("%s: RVA 0x%x out of range", m->name, rva);
    return m->image + rva;
}

static const char *rva_str(const Module *m, uint32_t rva)
{
    if (rva >= m->image_size)
        die("%s: string RVA 0x%x out of range", m->name, rva);
    const uint8_t *p = m->image + rva;
    if (!memchr(p, 0, m->image_size - rva))
        die("%s: unterminated string at RVA 0x%x", m->name, rva);
    return (const char *)p;
}

static void add_import(Module *m, uint32_t slot, const char *dll, const char *func, int ord, int delay)
{
    if (m->nimps == m->cimps) {
        m->cimps = m->cimps ? m->cimps * 2 : 64;
        m->imps = realloc(m->imps, m->cimps * sizeof *m->imps);
    }
    Import *im = &m->imps[m->nimps++];
    memset(im, 0, sizeof *im);
    im->slot_rva = slot;
    im->dll = strdup(dll);
    im->func = strdup(func);
    im->ord = ord;
    im->delay = delay;
    im->bound = 1;
    im->dsym = sanitize_sym(fmtstr("__aw_%s_%s", aw_normalize_module(dll), func));
    im->sym = im->dsym;
    im->tdll = im->dll;
    im->tfunc = im->func;
}

static void add_dll_desc(Module *m, const char *dll, int delay)
{
    if (m->ndlls == m->cdlls) {
        m->cdlls = m->cdlls ? m->cdlls * 2 : 16;
        m->dlls = realloc(m->dlls, m->cdlls * sizeof *m->dlls);
        m->dll_delay = realloc(m->dll_delay, m->cdlls * sizeof *m->dll_delay);
    }
    m->dlls[m->ndlls] = strdup(dll);
    m->dll_delay[m->ndlls++] = delay;
}

static void parse_thunks(Module *m, const char *dll, uint32_t lookup_rva, uint32_t iat_rva, int delay)
{
    const uint32_t ts = pe32 ? 4 : 8; /* IMAGE_THUNK_DATA32 / 64 */
    for (uint32_t i = 0;; i++) {
        uint64_t v = pe32 ? rd32(rva_ptr(m, lookup_rva + i * 4, 4)) : rd64(rva_ptr(m, lookup_rva + i * 8, 8));
        if (!v)
            break;
        char fn[512];
        int ord = -1;
        if (v >> (pe32 ? 31 : 63)) {
            ord = (int)(v & 0xffff);
            const char *n = aw_ordinal_name(aw_normalize_module(dll), ord);
            if (n)
                snprintf(fn, sizeof fn, "%s", n);
            else
                snprintf(fn, sizeof fn, "#%d", ord);
        } else {
            snprintf(fn, sizeof fn, "%s", rva_str(m, (uint32_t)(v & 0x7fffffff) + 2));
        }
        add_import(m, iat_rva + i * ts, dll, fn, ord, delay);
    }
}

static int imp_cmp(const void *a, const void *b)
{
    uint32_t x = ((const Import *)a)->slot_rva, y = ((const Import *)b)->slot_rva;
    return x < y ? -1 : x > y;
}

static void load_pe(Module *m, const char *path, int is_exe)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        die("cannot open %s: %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    size_t file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc(file_size + 16);
    if (fread(file, 1, file_size, f) != file_size)
        die("read error");
    fclose(f);

    if (file_size < 0x40 || rd16(file) != 0x5a4d)
        die("%s: not an MZ executable", path);
    uint32_t pe = rd32(file + 0x3c);
    if (pe + 24 > file_size || rd32(file + pe) != 0x4550)
        die("%s: not a PE executable", path);
    const uint8_t *coff = file + pe + 4;
    uint16_t machine = rd16(coff);
    if (machine != 0x8664 && machine != 0x14c)
        die("%s: unsupported machine 0x%x (x86-64 and x86 are supported)", path, machine);
    if (is_exe) {
        want_machine = machine;
        pe32 = machine == 0x14c;
    } else if (machine != want_machine)
        die("%s: a %s image, but the exe is %s", path, machine == 0x14c ? "32-bit (x86)" : "64-bit (x86-64)",
            pe32 ? "32-bit (x86)" : "64-bit (x86-64)");
    int nsects = rd16(coff + 2);
    uint16_t optsize = rd16(coff + 16);
    uint16_t chars = rd16(coff + 18);
    if (is_exe && (chars & 0x2000))
        die("%s: is a DLL, not an executable", path);
    const uint8_t *opt = coff + 20;
    if (rd16(opt) != (pe32 ? 0x10b : 0x20b))
        die("%s: not %s", path, pe32 ? "PE32" : "PE32+");
    m->coff_chars = chars;
    m->entry_rva = rd32(opt + 16);
    m->pref_base = pe32 ? rd32(opt + 28) : rd64(opt + 24);
    m->base = m->pref_base;
    uint32_t salign = rd32(opt + 32);
    m->image_size = rd32(opt + 56);
    m->size_of_headers = rd32(opt + 60);
    m->subsystem = rd16(opt + 68);
    uint32_t ndirs = rd32(opt + (pe32 ? 92 : 108));
    const uint8_t *dirs = opt + (pe32 ? 96 : 112);
    if (salign < 0x1000)
        die("%s: section alignment 0x%x below page size is not supported", path, salign);
    for (uint32_t i = 0; i < ndirs && i < 16; i++) {
        m->dd[i][0] = rd32(dirs + 8 * i);
        m->dd[i][1] = rd32(dirs + 8 * i + 4);
    }

    m->image = calloc(1, m->image_size);
    memcpy(m->image, file, m->size_of_headers < file_size ? m->size_of_headers : file_size);
    m->nsects = nsects;
    m->sects = calloc(nsects, sizeof *m->sects);
    const uint8_t *sh = opt + optsize;
    for (int i = 0; i < nsects; i++, sh += 40) {
        Section *s = &m->sects[i];
        memcpy(s->name, sh, 8);
        s->vsize = rd32(sh + 8);
        s->vaddr = rd32(sh + 12);
        s->rawsize = rd32(sh + 16);
        s->rawoff = rd32(sh + 20);
        s->chars = rd32(sh + 36);
        if (!s->vsize)
            s->vsize = s->rawsize;
        uint32_t n = s->rawsize < s->vsize ? s->rawsize : s->vsize;
        if (n && (uint64_t)s->rawoff + n > file_size)
            n = s->rawoff < file_size ? file_size - s->rawoff : 0;
        if ((uint64_t)s->vaddr + s->vsize > m->image_size)
            die("%s: section %s exceeds image", path, s->name);
        if (n)
            memcpy(m->image + s->vaddr, file + s->rawoff, n);
    }
    free(file);

    /* imports, regular and delay-load (both are discovered; binding is decided later) */
    if (m->dd[1][0]) {
        for (uint32_t rva = m->dd[1][0];; rva += 20) {
            const uint8_t *d = rva_ptr(m, rva, 20);
            uint32_t oft = rd32(d), name = rd32(d + 12), ft = rd32(d + 16);
            if (!name && !ft)
                break;
            const char *dll = rva_str(m, name);
            add_dll_desc(m, dll, 0);
            parse_thunks(m, dll, oft ? oft : ft, ft, 0);
        }
    }
    if (m->dd[13][0]) {
        for (uint32_t rva = m->dd[13][0];; rva += 32) {
            const uint8_t *d = rva_ptr(m, rva, 32);
            uint32_t attr = rd32(d), name = rd32(d + 4), iat = rd32(d + 12), int_ = rd32(d + 16);
            if (!name)
                break;
            if (!(attr & 1))
                die("%s: old-style (VA based) delay import descriptors are not supported", path);
            const char *dll = rva_str(m, name);
            add_dll_desc(m, dll, 1);
            parse_thunks(m, dll, int_, iat, 1);
        }
    }
    /* emit_range walks the slots in address order; descriptors need not be in IAT order */
    qsort(m->imps, m->nimps, sizeof *m->imps, imp_cmp);
}

/* ---------- modules ---------- */

static int add_module(const char *path, int why, int is_exe)
{
    if (nmods == cmods) {
        cmods = cmods ? cmods * 2 : 8;
        mods = realloc(mods, cmods * sizeof *mods);
    }
    int idx = nmods++;
    Module *m = &mods[idx];
    memset(m, 0, sizeof *m);
    m->path = strdup(path);
    m->real = real_of(path);
    m->dir = strdup(m->real);
    char *sl = strrchr(m->dir, '/');
    if (sl)
        sl[sl == m->dir] = 0;
    /* a DLL below the exe's folder is named by its relative path ("sub/x.pyd"): the runtime
     * maps LoadLibrary paths and GetModuleFileName onto it */
    size_t el = exe_dir_real ? strlen(exe_dir_real) : 0;
    if (!is_exe && el && !strncmp(m->real, exe_dir_real, el) && m->real[el] == '/')
        m->name = strdup(m->real + el + 1);
    else
        m->name = strdup(base_of(path));
    m->key = dll_key(path);
    m->why = why;
    m->is_exe = is_exe;
    load_pe(m, path, is_exe);
    if (verbose)
        fprintf(stderr, "anywin: module %s (%s)\n", m->name, path);
    return idx;
}

/* index of the embedded module for a DLL name, or -1 (module 0 is never a DLL) */
static int find_loaded(const char *name)
{
    char *k = dll_key(name);
    int r = -1;
    for (int i = 1; i < nmods && r < 0; i++)
        if (!strcmp(mods[i].key, k))
            r = i;
    free(k);
    return r;
}

/* index of the embedded DLL loaded from this file, or -1 */
static int find_path(const char *path)
{
    char *r = real_of(path);
    int idx = -1;
    for (int i = 1; i < nmods && idx < 0; i++)
        if (!strcmp(mods[i].real, r))
            idx = i;
    free(r);
    return idx;
}

/* load a DLL file, or upgrade the reason of a module already loaded */
static int want_file(const char *path, int why)
{
    int i = find_path(path);
    if (i >= 0) {
        if (why < mods[i].why)
            mods[i].why = why;
        return i;
    }
    return add_module(path, why, 0);
}

/* is the file a PE image for the exe's machine? A game folder can hold a copy of a runtime DLL
 * for the other one (e.g. a 32-bit msvcp140.dll next to a 64-bit exe); it must not stop the relink */
/* machine field of a PE file, 0 when it is not one */
static uint16_t pe_machine(const char *path)
{
    uint8_t b[6];
    uint16_t m = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fread(b, 1, 2, f) == 2 && rd16(b) == 0x5a4d && !fseek(f, 0x3c, SEEK_SET) && fread(b, 1, 4, f) == 4) {
        uint32_t pe = rd32(b);
        if (!fseek(f, (long)pe, SEEK_SET) && fread(b, 1, 6, f) == 6 && rd32(b) == 0x4550)
            m = rd16(b + 4);
    }
    fclose(f);
    return m;
}

static int pe_is_x64(const char *path) /* "x64": the exe's machine */
{
    uint8_t b[6];
    int ok = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fread(b, 1, 2, f) == 2 && rd16(b) == 0x5a4d && !fseek(f, 0x3c, SEEK_SET) && fread(b, 1, 4, f) == 4) {
        uint32_t pe = rd32(b);
        if (!fseek(f, (long)pe, SEEK_SET) && fread(b, 1, 6, f) == 6)
            ok = rd32(b) == 0x4550 && rd16(b + 4) == want_machine;
    }
    fclose(f);
    return ok;
}

/* Is the file a .NET assembly the CLR loads itself: a CLR header (data directory 14) with
 * COMIMAGE_FLAGS_ILONLY, or with COMIMAGE_FLAGS_IL_LIBRARY, which ReadyToRun images carry
 * instead (crossgen clears ILONLY because they hold precompiled code)? The CLR opens and maps
 * such a file from disk and never calls LoadLibrary on it, so the relinker leaves it there as
 * a data file next to the program. A mixed-mode (C++/CLI) image has neither flag, is loaded
 * with LoadLibrary, and is not matched. */
static int pe_is_managed(const char *path)
{
    uint8_t h[0x1000];
    int r = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(h, 1, sizeof h, f);
    if (n < 0x40 || rd16(h) != 0x5a4d)
        goto out;
    uint32_t pe = rd32(h + 0x3c);
    if ((uint64_t)pe + 24 > n || rd32(h + pe) != 0x4550)
        goto out;
    const uint8_t *coff = h + pe + 4, *opt = coff + 20;
    uint16_t optsize = rd16(coff + 16), nsects = rd16(coff + 2);
    if ((size_t)(opt - h) + optsize > n || optsize < 2)
        goto out;
    int is32 = rd16(opt) == 0x10b;
    if (!is32 && rd16(opt) != 0x20b)
        goto out;
    uint32_t dirs = is32 ? 96 : 112, ndirs = rd32(opt + (is32 ? 92 : 108));
    if (ndirs <= 14 || dirs + 15 * 8 > optsize)
        goto out;
    uint32_t clr = rd32(opt + dirs + 14 * 8), clrsize = rd32(opt + dirs + 14 * 8 + 4);
    if (!clr || clrsize < 72)
        goto out;
    const uint8_t *sh = opt + optsize;
    for (int i = 0; i < nsects; i++, sh += 40) {
        if ((size_t)(sh - h) + 40 > n)
            break;
        uint32_t va = rd32(sh + 12), vs = rd32(sh + 8), raw = rd32(sh + 20), rs = rd32(sh + 16);
        if (!vs)
            vs = rs;
        if (clr < va || clr - va + 20 > (vs < rs ? vs : rs))
            continue;
        uint8_t cor[20];
        if (!fseek(f, (long)(raw + (clr - va)), SEEK_SET) && fread(cor, 1, 20, f) == 20)
            r = rd32(cor) >= 72 && (rd32(cor + 16) & 5); /* cb; Flags: ILONLY | IL_LIBRARY */
        break;
    }
out:
    fclose(f);
    return r;
}

/* the exe's folder is indexed with its subfolders (programs keep DLLs and extension modules
 * there and add them to the search path at run time); --dll-path folders are not */
#define INDEX_MAX_DEPTH 8
#define INDEX_MAX_FILES 20000

static void index_dir(const char *dir, int dirno, int depth)
{
    DIR *d = opendir(dir);
    if (!d) {
        if (depth)
            return;
        die("cannot open directory %s: %s", dir, strerror(errno));
    }
    struct dirent *e;
    while ((e = readdir(d)) && ndllfiles < INDEX_MAX_FILES) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2])))
            continue;
        char *p = fmtstr("%s/%s", dir, e->d_name);
        struct stat st;
        if (dirno == 0 && depth < INDEX_MAX_DEPTH && !lstat(p, &st) && S_ISDIR(st.st_mode)) {
            index_dir(p, dirno, depth + 1); /* real subfolders only: symlinks could loop */
            free(p);
            continue;
        }
        if (!has_mod_ext(e->d_name) || stat(p, &st) || !S_ISREG(st.st_mode)) {
            free(p);
            continue;
        }
        if (ndllfiles == cdllfiles) {
            cdllfiles = cdllfiles ? cdllfiles * 2 : 64;
            dllfiles = realloc(dllfiles, cdllfiles * sizeof *dllfiles);
        }
        dllfiles[ndllfiles].path = p;
        dllfiles[ndllfiles].name = strdup(e->d_name);
        dllfiles[ndllfiles].real = real_of(p);
        dllfiles[ndllfiles].dir = real_of(dir);
        dllfiles[ndllfiles].dirno = dirno;
        dllfiles[ndllfiles].x64 = pe_is_x64(p);
        dllfiles[ndllfiles].warned = 0;
        dllfiles[ndllfiles].managed = pe_is_managed(p);
        ndllfiles++;
    }
    closedir(d);
}

/* first match in search order, case-insensitive: the importing module's own folder (Windows'
 * altered search path, which LoadLibraryEx and Python use for extension modules), the exe's
 * folder, the --dll-path folders, then, with --bundle-all, the rest of the exe's folder tree
 * (folders a program adds with AddDllDirectory/SetDllDirectory at run time). `from` is a
 * canonical folder or NULL. */
static char *find_dll_file_from(const char *from, const char *name)
{
    const char *b = base_of(name);
    char cand[2][300];
    int nc = 0;
    snprintf(cand[nc++], sizeof cand[0], "%s", b);
    if (!has_dll_ext(b))
        snprintf(cand[nc++], sizeof cand[0], "%s.dll", b);
    for (int pass = 0; pass < 4; pass++)
        for (int i = 0; i < ndllfiles; i++) {
            DllFile *f = &dllfiles[i];
            int ok = pass == 0   ? from && !strcmp(f->dir, from)
                     : pass == 1 ? f->dirno == 0 && !strcmp(f->dir, exe_dir_real)
                     : pass == 2 ? f->dirno > 0
                                 : opt_bundle_all;
            if (ok)
                for (int c = 0; c < nc; c++)
                    if (!strcasecmp(f->name, cand[c])) {
                        if (f->managed) {
                            /* a .NET assembly: the program's CLR maps it from disk at run time,
                             * so it is no DLL to embed, and the search goes on */
                            saw_managed = 1;
                            if (verbose && !f->warned) {
                                f->warned = 1;
                                fprintf(stderr, "anywin: %s: a .NET assembly, left on disk for the CLR\n", f->path);
                            }
                            break;
                        }
                        if (f->x64)
                            return f->path;
                        /* a 32-bit copy is not used, and the search goes on (a 64-bit copy
                         * elsewhere still wins); say so once, since the import then stays missing */
                        if (!f->warned) {
                            f->warned = 1;
                            fprintf(stderr, "anywin: note: ignoring %s: not an %s PE image\n", f->path,
                                    pe32 ? "x86 (32-bit)" : "x86-64");
                        }
                        break;
                    }
        }
    return NULL;
}


/* The embedded module that module `from` gets for DLL name `dll`, or -1 (system, not loaded
 * yet, or not found). When the file is found but not loaded yet, *pathp is set to it. */
static int lookup_dep(int from, const char *dll, char **pathp)
{
    if (pathp)
        *pathp = NULL;
    if (is_system_dll(dll))
        return -1;
    char *path = find_dll_file_from(mods[from].dir, dll);
    if (path) {
        int i = find_path(path);
        if (i < 0 && pathp)
            *pathp = path;
        return i;
    }
    return find_loaded(dll); /* e.g. --bundle FILE from outside the search folders */
}

/* Steam is opt-in. The game's own steam_api64.dll is embedded like any DLL; with --steam the
 * runtime's steamclient64 (libanywin_steam.o) is linked too, which that DLL loads to reach the
 * running native client. steamclient.so exists only as a host shared library, so this makes the
 * ELF dynamic. Without --steam the program stays static and Steam reports that it is not running,
 * as on a Windows machine without Steam. */
static void note_steam(const char *name)
{
    if (!opt_steam)
        return;
    const char *ns = aw_normalize_module(name);
    if (strcmp(ns, "steam_api64") && strcmp(ns, "steam_api"))
        return;
    saw_steam = 1;
    if (!needs_dynamic) {
        needs_dynamic = 1;
        needs_dynamic_why = strdup("--steam");
    }
}

/* embedded module for an import/reference of module `from` by name, or -1 when it is
 * system or unknown */
static int want_dll(int from, const char *dll, int why)
{
    /* DLLs implemented on top of system shared libraries (dlopen): a static glibc
     * executable cannot dlopen them reliably, so their users are linked dynamically (opengl32 -> libGL,
     * vulkan-1 -> libvulkan; see the dynamic exceptions in AGENTS.md) */
    static const char *dyn_ns[] = {"opengl32", "vulkan_1", NULL};
    const char *ns = aw_normalize_module(dll);
    for (int k = 0; dyn_ns[k]; k++) {
        if (!strcmp(ns, dyn_ns[k]) && !needs_dynamic) {
            needs_dynamic = 1;
            needs_dynamic_why = strdup(dll);
        }
        if (!strcmp(ns, dyn_ns[k])) needs_gpu_x11 = 1;
    }
    note_steam(dll);
    char *path;
    int i = lookup_dep(from, dll, &path);
    if (i >= 0)
        return want_file(mods[i].path, why);
    if (!path)
        return -1;
    return want_file(path, why);
}

static int name_char(int c)
{
    return isalnum(c) || c == '_' || c == '.' || c == '-' || c == '$' || c == '@';
}

static int run_char(int c)
{
    return name_char(c) || c == ' ' || c == '\\' || c == '/' || c == ':';
}

static const char *scan_self; /* name of the module being scanned: its own export name is no reference */
static int scan_from;         /* its index */

static void try_name(const char *s, size_t n)
{
    size_t start = 0;
    for (size_t k = 0; k < n; k++)
        if (s[k] == '\\' || s[k] == '/' || s[k] == ':')
            start = k + 1;
    s += start;
    n -= start;
    while (n && *s == ' ') {
        s++;
        n--;
    }
    if (n <= 4 || n > 255)
        return;
    char name[256];
    memcpy(name, s, n);
    name[n] = 0;
    if (strcasecmp(name, scan_self))
        want_dll(scan_from, name, AW_WHY_STRING);
    const char *sp = strrchr(name, ' ');
    if (sp && sp[1] && strcasecmp(sp + 1, scan_self))
        want_dll(scan_from, sp + 1, AW_WHY_STRING);
}

/* *.dll literals in a run of text */
static void scan_text(const char *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (!run_char((unsigned char)p[i])) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < n && run_char((unsigned char)p[j]))
            j++;
        for (size_t k = i; k + 4 <= j; k++) {
            if (p[k] != '.' || strncasecmp(p + k, ".dll", 4))
                continue;
            if (k + 4 < j && name_char((unsigned char)p[k + 4]))
                continue;
            size_t s0 = k;
            while (s0 > i && run_char((unsigned char)p[s0 - 1]))
                s0--;
            try_name(p + s0, k + 4 - s0);
        }
        i = j;
    }
}

/* UTF-16LE text: runs of (char, 0) pairs, decoded to ASCII and scanned */
static void scan_wide(const uint8_t *p, size_t n)
{
    char *buf = malloc(n / 2 + 2);
    size_t i = 0;
    while (i + 1 < n) {
        if (p[i + 1] || !run_char(p[i])) {
            i++;
            continue;
        }
        size_t len = 0, j = i;
        while (j + 1 < n && !p[j + 1] && run_char(p[j])) {
            buf[len++] = p[j];
            j += 2;
        }
        scan_text(buf, len);
        i = j;
    }
    free(buf);
}

/* ---------- native DLLs named by managed code ----------
 * A .NET program reaches native DLLs through P/Invoke, whose module names live in the assemblies'
 * metadata, often without the ".dll" (ModuleRef "SDL2"), or as strings it passes to
 * NativeLibrary.Load. The assemblies are not embedded, so their literals are never scanned as a
 * module's are. Once discovery has met an assembly, every assembly in the exe's folder tree is
 * read for tokens (ASCII and UTF-16) equal to the name of a native DLL for the exe's machine in
 * that tree, with or without its extension; each match is wanted like a string reference of the
 * exe. Only names of files that exist are looked for, so identifiers that are not DLL names cost
 * nothing. A DLL the search folders do not hold (e.g. runtimes/win-x64/native/x.dll, which the
 * CLR probes) is taken from anywhere in the tree. */
typedef struct {
    char *stem; /* lower-case basename without its extension */
    int file;   /* index in dllfiles */
} DllStem;
static DllStem *stems;
static int nstems;

static int stem_cmp(const void *a, const void *b)
{
    return strcmp(((const DllStem *)a)->stem, ((const DllStem *)b)->stem);
}

static void build_stems(void)
{
    stems = calloc(ndllfiles + 1, sizeof *stems);
    for (int j = 0; j < ndllfiles; j++) {
        DllFile *f = &dllfiles[j];
        if (f->dirno != 0 || !f->x64 || f->managed || !has_dll_ext(f->name) || is_system_dll(f->name))
            continue;
        char *st = strdup(f->name);
        char *dot = strrchr(st, '.');
        if (dot)
            *dot = 0;
        for (char *c = st; *c; c++)
            *c = (char)tolower((unsigned char)*c);
        stems[nstems].stem = st;
        stems[nstems].file = j;
        nstems++;
    }
    qsort(stems, nstems, sizeof *stems, stem_cmp);
}

/* a token from an assembly: when it names a native DLL of the tree, want that DLL */
static void managed_token(const char *t, size_t n)
{
    char key[256];
    if (n < 2 || n >= sizeof key)
        return;
    for (size_t k = 0; k < n; k++)
        key[k] = (char)tolower((unsigned char)t[k]);
    key[n] = 0;
    if (n > 4 && !strcmp(key + n - 4, ".dll"))
        key[n - 4] = 0;
    DllStem probe = {key, 0}, *hit = bsearch(&probe, stems, nstems, sizeof *stems, stem_cmp);
    if (!hit)
        return;
    /* several files can share a stem (sub/x.dll, runtimes/win-x64/native/x.dll): the search order
     * decides first, then any of them */
    if (want_dll(0, dllfiles[hit->file].name, AW_WHY_STRING) >= 0)
        return;
    for (DllStem *a = hit; a > stems && !strcmp(a[-1].stem, key); a--)
        hit = a - 1;
    if (find_path(dllfiles[hit->file].path) < 0) {
        if (verbose)
            fprintf(stderr, "anywin: %s: named by managed code\n", dllfiles[hit->file].path);
        want_file(dllfiles[hit->file].path, AW_WHY_STRING);
    }
}

static int token_char(int c)
{
    return isalnum(c) || c == '_' || c == '.' || c == '-';
}

static void scan_managed_buf(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n;) { /* ASCII runs (#Strings, #US is UTF-16) */
        if (!token_char(p[i])) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < n && token_char(p[j]))
            j++;
        managed_token((const char *)p + i, j - i);
        i = j;
    }
    char tok[256];
    for (size_t i = 0; i + 1 < n;) { /* UTF-16LE runs */
        if (p[i + 1] || !token_char(p[i])) {
            i++;
            continue;
        }
        size_t len = 0, j = i;
        while (j + 1 < n && !p[j + 1] && token_char(p[j])) {
            if (len < sizeof tok)
                tok[len] = (char)p[j];
            len++;
            j += 2;
        }
        if (len < sizeof tok)
            managed_token(tok, len);
        i = j;
    }
}

static void scan_managed_assemblies(void)
{
    build_stems();
    if (!nstems)
        return;
    for (int j = 0; j < ndllfiles; j++) {
        if (dllfiles[j].dirno != 0 || !dllfiles[j].managed)
            continue;
        FILE *f = fopen(dllfiles[j].path, "rb");
        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = sz > 0 ? malloc((size_t)sz) : NULL;
        if (buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz)
            scan_managed_buf(buf, (size_t)sz);
        free(buf);
        fclose(f);
    }
}

/* ---------- managed P/Invokes (--list) ----------
 * A method of a managed assembly that calls a native function (P/Invoke) names its library in the
 * ImplMap table (ECMA-335 II.22.22), and the library in the ModuleRef table (II.22.31) of the same
 * metadata. The CLR resolves each one at run time by GetProcAddress on the library's exports, under
 * the name or, unless the method is ExactSpelling, under the name with the "W" or "A" suffix of its
 * charset. --list reports those whose library the runtime emulates (as it does for native imports),
 * from every managed assembly in the exe's folder tree. Layout: II.24.2 (metadata root, streams,
 * #~ header) and II.22 (row sizes, which depend on heap and table row counts). Every read is
 * bounds-checked: a damaged assembly is noted and contributes nothing. */
typedef struct {
    char *assembly, *dll, *func;
    int flags;  /* ImplMap MappingFlags: ExactSpelling (0x1) and the charset (0x6) */
    int ok;     /* the runtime implements it under a name the CLR would try */
} Pinvoke;
static Pinvoke *pinvs;
static int npinvs, cpinvs;
static int npinv_asm;   /* managed assemblies read */

/* A coded index (II.24.2.6): tag bits, then the tables it can point into. */
typedef struct {
    int bits, n;
    uint8_t tab[22];
} Coded;

static const Coded CI_RESSCOPE = {2, 4, {0x00, 0x1a, 0x23, 0x01}};
static const Coded CI_TYPEDEFORREF = {2, 3, {0x02, 0x01, 0x1b}};
static const Coded CI_HASCONST = {2, 3, {0x04, 0x08, 0x17}};
static const Coded CI_HASCUSTATTR = {5, 22, {0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0a, 0x00, 0x0e, 0x17, 0x14, 0x11,
                                             0x1a, 0x1b, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2a, 0x2c, 0x2b}};
static const Coded CI_HASFIELDMARSHAL = {1, 2, {0x04, 0x08}};
static const Coded CI_HASDECLSEC = {2, 3, {0x02, 0x06, 0x20}};
static const Coded CI_MEMBERREFPARENT = {3, 5, {0x02, 0x01, 0x1a, 0x06, 0x1b}};
static const Coded CI_HASSEMANTICS = {1, 2, {0x14, 0x17}};
static const Coded CI_METHODDEFORREF = {1, 2, {0x06, 0x0a}};
static const Coded CI_MEMBERFORWARDED = {1, 2, {0x04, 0x06}};
static const Coded CI_CUSTATTRTYPE = {3, 2, {0x06, 0x0a}};

/* The #~ stream: row counts and heap index widths decide every row's size. */
typedef struct {
    const uint8_t *t, *s; /* #~ and #Strings */
    size_t tn, sn;
    uint32_t rows[64];
    int wstr, wguid, wblob; /* 2 or 4 bytes */
    uint64_t data;          /* offset of the first table inside the #~ stream */
} Meta;

/* little-endian value of w bytes at off in a buffer of n bytes; 0 when that is out of range */
static int mrd(const uint8_t *b, size_t n, uint64_t off, int w, uint32_t *v)
{
    if (off > n || (uint64_t)w > n - off)
        return 0;
    uint32_t x = 0;
    for (int i = w - 1; i >= 0; i--)
        x = x << 8 | b[off + i];
    *v = x;
    return 1;
}

static int simple_w(const Meta *m, int table)
{
    return m->rows[table] < 1u << 16 ? 2 : 4;
}

static int coded_w(const Meta *m, const Coded *c)
{
    uint64_t max = 0;
    for (int i = 0; i < c->n; i++)
        if (m->rows[c->tab[i]] > max)
            max = m->rows[c->tab[i]];
    return max < 1ull << (16 - c->bits) ? 2 : 4;
}

/* bytes per row of a table (II.22), -1 for a table this reader has no layout for */
static int row_bytes(const Meta *m, int t)
{
    int s = m->wstr, g = m->wguid, b = m->wblob;
    switch (t) {
    case 0x00: return 2 + s + 3 * g;                                             /* Module */
    case 0x01: return coded_w(m, &CI_RESSCOPE) + 2 * s;                         /* TypeRef */
    case 0x02: return 4 + 2 * s + coded_w(m, &CI_TYPEDEFORREF) + simple_w(m, 0x04) + simple_w(m, 0x06); /* TypeDef */
    case 0x03: return simple_w(m, 0x04);                                         /* FieldPtr */
    case 0x04: return 2 + s + b;                                                 /* Field */
    case 0x05: return simple_w(m, 0x06);                                         /* MethodPtr */
    case 0x06: return 4 + 2 + 2 + s + b + simple_w(m, 0x08);                     /* MethodDef */
    case 0x07: return simple_w(m, 0x08);                                         /* ParamPtr */
    case 0x08: return 2 + 2 + s;                                                 /* Param */
    case 0x09: return simple_w(m, 0x02) + coded_w(m, &CI_TYPEDEFORREF);          /* InterfaceImpl */
    case 0x0a: return coded_w(m, &CI_MEMBERREFPARENT) + s + b;                  /* MemberRef */
    case 0x0b: return 1 + 1 + coded_w(m, &CI_HASCONST) + b;                      /* Constant */
    case 0x0c: return coded_w(m, &CI_HASCUSTATTR) + coded_w(m, &CI_CUSTATTRTYPE) + b; /* CustomAttribute */
    case 0x0d: return coded_w(m, &CI_HASFIELDMARSHAL) + b;                       /* FieldMarshal */
    case 0x0e: return 2 + coded_w(m, &CI_HASDECLSEC) + b;                        /* DeclSecurity */
    case 0x0f: return 2 + 4 + simple_w(m, 0x02);                                 /* ClassLayout */
    case 0x10: return 4 + simple_w(m, 0x04);                                     /* FieldLayout */
    case 0x11: return b;                                                         /* StandAloneSig */
    case 0x12: return simple_w(m, 0x02) + simple_w(m, 0x14);                    /* EventMap */
    case 0x13: return simple_w(m, 0x14);                                         /* EventPtr */
    case 0x14: return 2 + s + coded_w(m, &CI_TYPEDEFORREF);                      /* Event */
    case 0x15: return simple_w(m, 0x02) + simple_w(m, 0x17);                    /* PropertyMap */
    case 0x16: return simple_w(m, 0x17);                                         /* PropertyPtr */
    case 0x17: return 2 + s + b;                                                 /* Property */
    case 0x18: return 2 + simple_w(m, 0x06) + coded_w(m, &CI_HASSEMANTICS);      /* MethodSemantics */
    case 0x19: return simple_w(m, 0x02) + 2 * coded_w(m, &CI_METHODDEFORREF);    /* MethodImpl */
    case 0x1a: return s;                                                         /* ModuleRef */
    case 0x1b: return b;                                                         /* TypeSpec */
    case 0x1c: return 2 + coded_w(m, &CI_MEMBERFORWARDED) + s + simple_w(m, 0x1a); /* ImplMap */
    }
    return -1;
}

/* offset (inside the #~ stream) of the first row of table `target` */
static int table_at(const Meta *m, int target, uint64_t *off)
{
    uint64_t o = m->data;
    for (int t = 0; t < target; t++) {
        int rb = row_bytes(m, t);
        if (rb < 0)
            return 0;
        o += (uint64_t)m->rows[t] * (uint64_t)rb;
    }
    *off = o;
    return 1;
}

/* the #Strings entry at idx (a NUL-terminated copy; index 0 is ""), NULL when damaged */
static char *heap_str(const uint8_t *h, size_t hn, uint32_t idx)
{
    if (idx == 0)
        return strdup("");
    if (idx >= hn)
        return NULL;
    const uint8_t *e = memchr(h + idx, 0, hn - idx);
    if (!e)
        return NULL;
    return strndup((const char *)h + idx, (size_t)(e - (h + idx)));
}

/* the file offset of `len` bytes at RVA rva, which must lie in the raw data of one section;
 * the section table starts at sh */
static int pe_off(const uint8_t *f, size_t n, uint64_t sh, uint32_t nsec, uint32_t rva, uint32_t len, uint64_t *off)
{
    for (uint32_t i = 0; i < nsec; i++, sh += 40) {
        uint32_t vs, va, rs, raw;
        if (!mrd(f, n, sh + 8, 4, &vs) || !mrd(f, n, sh + 12, 4, &va) || !mrd(f, n, sh + 16, 4, &rs) ||
            !mrd(f, n, sh + 20, 4, &raw))
            return 0;
        if (!vs)
            vs = rs;
        uint32_t lim = vs < rs ? vs : rs;
        if (rva < va || (uint64_t)(rva - va) + len > lim)
            continue;
        *off = (uint64_t)raw + (rva - va);
        return *off + len <= n;
    }
    return 0;
}

/* does the runtime implement namespace ns's function func under name func + suffix? */
static int runtime_has_fn(const char *ns, const char *func, const char *suffix)
{
    char *raw = fmtstr("__aw_%s_%s%s", ns, func, suffix);
    char *sym = sanitize_sym(raw);
    int r = runtime_has(sym);
    free(sym);
    free(raw);
    return r;
}

/* Appends the P/Invokes of one managed image (the whole file, f/n) whose library the runtime
 * emulates. Returns 0 when the metadata is damaged; then none of the image's rows are kept. */
static int read_pinvokes(const uint8_t *f, size_t n, const char *asmname)
{
    int start = npinvs;
    char **refs = NULL;
    uint32_t nrefs = 0;
    uint32_t pe, v, nsec, optsize, magic, ndirs, cli, cli_size, mdrva, mdsize, nstreams;
    uint64_t opt, dirs, sh, cor, md, after, hdr, maps_at, refs_at;
    const uint8_t *tp = NULL, *sp = NULL;
    size_t tn = 0, sn = 0;
    Meta M;
    memset(&M, 0, sizeof M);

    if (!mrd(f, n, 0x3c, 4, &pe) || !mrd(f, n, pe, 4, &v) || v != 0x4550)
        return 0;
    if (!mrd(f, n, pe + 6, 2, &nsec) || !mrd(f, n, pe + 20, 2, &optsize))
        return 0;
    opt = pe + 24;
    if (!mrd(f, n, opt, 2, &magic) || (magic != 0x10b && magic != 0x20b))
        return 0;
    int is32 = magic == 0x10b;
    if (!mrd(f, n, opt + (is32 ? 92 : 108), 4, &ndirs) || ndirs <= 14)
        return 0;
    dirs = opt + (is32 ? 96 : 112);
    if (!mrd(f, n, dirs + 14 * 8, 4, &cli) || !mrd(f, n, dirs + 14 * 8 + 4, 4, &cli_size) || !cli)
        return 0;
    sh = opt + optsize;
    /* CLI header (II.25.3.3): MetaData directory at offset 8 */
    if (!pe_off(f, n, sh, nsec, cli, 72, &cor) || !mrd(f, n, cor + 8, 4, &mdrva) || !mrd(f, n, cor + 12, 4, &mdsize) ||
        !mdrva || !pe_off(f, n, sh, nsec, mdrva, mdsize, &md))
        return 0;

    /* metadata root (II.24.2.1): BSJB, version string (padded), Flags, Streams, then the headers */
    const uint8_t *mb = f + md;
    size_t mn = mdsize;
    if (!mrd(mb, mn, 0, 4, &v) || v != 0x424A5342 || !mrd(mb, mn, 12, 4, &v) || v > mn)
        return 0;
    after = 16 + (((uint64_t)v + 3) & ~3ull);
    if (!mrd(mb, mn, after + 2, 2, &nstreams))
        return 0;
    hdr = after + 4;
    for (uint32_t i = 0; i < nstreams; i++) {
        uint32_t off, size;
        if (!mrd(mb, mn, hdr, 4, &off) || !mrd(mb, mn, hdr + 4, 4, &size))
            return 0;
        uint64_t name = hdr + 8, k = 0;
        while (name + k < mn && mb[name + k])
            k++;
        if (name + k >= mn)
            return 0;
        const char *nm = (const char *)mb + name;
        int is_tables = !strcmp(nm, "#~") || !strcmp(nm, "#-"), is_strings = !strcmp(nm, "#Strings");
        hdr = name + ((k + 1 + 3) & ~3ull);
        if (off > mn || size > mn - off)
            continue; /* a stream outside the image is skipped */
        if (is_tables) {
            tp = mb + off;
            tn = size;
        } else if (is_strings) {
            sp = mb + off;
            sn = size;
        }
    }
    if (!tp)
        return 0;

    /* #~ header (II.24.2.6): Reserved, versions, HeapSizes, Reserved, Valid, Sorted, row counts */
    uint32_t heap, lo, hi;
    if (!mrd(tp, tn, 6, 1, &heap) || !mrd(tp, tn, 8, 4, &lo) || !mrd(tp, tn, 12, 4, &hi))
        return 0;
    uint64_t valid = (uint64_t)hi << 32 | lo, p = 24;
    for (int i = 0; i < 64; i++)
        if (valid >> i & 1) {
            if (!mrd(tp, tn, p, 4, &M.rows[i]))
                return 0;
            p += 4;
        }
    if (heap & 0x40)
        p += 4; /* EXTRA_DATA: one more 4-byte field */
    M.t = tp;
    M.tn = tn;
    M.s = sp;
    M.sn = sn;
    M.wstr = heap & 1 ? 4 : 2;
    M.wguid = heap & 2 ? 4 : 2;
    M.wblob = heap & 4 ? 4 : 2;
    M.data = p;

    /* ModuleRef (0x1A): one #Strings index per row */
    if (!table_at(&M, 0x1a, &refs_at) || refs_at > tn)
        return 0;
    nrefs = M.rows[0x1a];
    if (refs_at + (uint64_t)nrefs * M.wstr > tn)
        goto bad;
    refs = calloc(nrefs ? nrefs : 1, sizeof *refs);
    if (!refs)
        die("out of memory");
    for (uint32_t r = 0; r < nrefs; r++) {
        uint32_t idx;
        if (!mrd(tp, tn, refs_at + (uint64_t)r * M.wstr, M.wstr, &idx) || !(refs[r] = heap_str(sp, sn, idx)))
            goto bad;
    }

    /* ImplMap (0x1C): MappingFlags, MemberForwarded, ImportName, ImportScope (a ModuleRef row, 1-based) */
    if (!table_at(&M, 0x1c, &maps_at))
        goto bad;
    uint32_t nmaps = M.rows[0x1c];
    int rb = row_bytes(&M, 0x1c), cw = coded_w(&M, &CI_MEMBERFORWARDED), sw = simple_w(&M, 0x1a);
    if (rb < 0 || maps_at > tn || maps_at + (uint64_t)nmaps * rb > tn)
        goto bad;
    for (uint32_t r = 0; r < nmaps; r++) {
        uint64_t b = maps_at + (uint64_t)r * rb;
        uint32_t flags, name, scope;
        if (!mrd(tp, tn, b, 2, &flags) || !mrd(tp, tn, b + 2 + cw, M.wstr, &name) ||
            !mrd(tp, tn, b + 2 + cw + M.wstr, sw, &scope))
            goto bad;
        if (scope == 0)
            continue;
        if (scope > nrefs)
            goto bad;
        char *func = heap_str(sp, sn, name);
        if (!func)
            goto bad;
        const char *dll = refs[scope - 1];
        /* only libraries the runtime emulates: the rest are the program's own or not Windows */
        char ns[256];
        snprintf(ns, sizeof ns, "%s", aw_normalize_module(dll));
        int dup = 0;
        for (int k = start; k < npinvs && !dup; k++)
            dup = pinvs[k].flags == (int)flags && !strcmp(pinvs[k].dll, dll) && !strcmp(pinvs[k].func, func);
        if (!*func || !ns_has_symbols(ns) || dup) {
            free(func);
            continue;
        }
        /* the CLR tries the exact name, then (unless ExactSpelling) the name with the charset's suffix:
         * Unicode and Auto take "W", Ansi and not-specified take "A" */
        int charset = flags & 6;
        int ok = runtime_has_fn(ns, func, "");
        if (!ok && !(flags & 1))
            ok = runtime_has_fn(ns, func, charset == 4 || charset == 6 ? "W" : "A");
        if (npinvs == cpinvs) {
            cpinvs = cpinvs ? cpinvs * 2 : 64;
            pinvs = realloc(pinvs, cpinvs * sizeof *pinvs);
            if (!pinvs)
                die("out of memory");
        }
        Pinvoke *pi = &pinvs[npinvs++];
        pi->assembly = strdup(asmname);
        pi->dll = strdup(dll);
        pi->func = func;
        pi->flags = (int)flags;
        pi->ok = ok;
    }
    for (uint32_t r = 0; r < nrefs; r++)
        free(refs[r]);
    free(refs);
    return 1;

bad:
    for (uint32_t r = 0; refs && r < nrefs; r++)
        free(refs[r]);
    free(refs);
    for (int k = start; k < npinvs; k++) {
        free(pinvs[k].assembly);
        free(pinvs[k].dll);
        free(pinvs[k].func);
    }
    npinvs = start;
    return 0;
}

/* every managed assembly of the exe's folder tree (a program that runs managed code) */
static void scan_managed_pinvokes(void)
{
    for (int j = 0; j < ndllfiles; j++) {
        if (dllfiles[j].dirno != 0 || !dllfiles[j].managed)
            continue;
        FILE *f = fopen(dllfiles[j].path, "rb");
        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = sz > 0 ? malloc((size_t)sz) : NULL;
        int ok = buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz && read_pinvokes(buf, (size_t)sz, dllfiles[j].name);
        if (ok)
            npinv_asm++;
        else
            fprintf(stderr, "anywin: note: %s: damaged .NET metadata; its P/Invokes are not listed\n", dllfiles[j].path);
        free(buf);
        fclose(f);
    }
}

static void process_module(int i)
{
    mods[i].processed = 1;
    for (int k = 0; k < mods[i].ndlls; k++)
        want_dll(i, mods[i].dlls[k], AW_WHY_IMPORT);
    scan_self = base_of(mods[i].name);
    scan_from = i;
    for (int s = 0; s < mods[i].nsects; s++) {
        uint32_t va = mods[i].sects[s].vaddr, n = mods[i].sects[s].vsize;
        const uint8_t *p = mods[i].image + va;
        scan_text((const char *)p, n);
        scan_wide(p, n);
    }
}

/* ---------- export resolution ---------- */

static int find_export(int t, const char *name, int ord, uint32_t *out)
{
    const Module *m = &mods[t];
    uint32_t er = m->dd[0][0];
    if (!er)
        return 0;
    const uint8_t *e = rva_ptr(m, er, 40);
    uint32_t base = rd32(e + 16), nfun = rd32(e + 20), nnam = rd32(e + 24);
    uint32_t afun = rd32(e + 28), anam = rd32(e + 32), aord = rd32(e + 36);
    uint32_t idx = 0;
    if (name) {
        int found = 0;
        for (uint32_t i = 0; i < nnam && !found; i++) {
            const char *n = rva_str(m, rd32(rva_ptr(m, anam + 4 * i, 4)));
            if (!strcmp(n, name)) {
                idx = rd16(rva_ptr(m, aord + 2 * i, 2));
                found = 1;
            }
        }
        if (!found)
            return 0;
    } else {
        if ((uint32_t)ord < base || (uint32_t)ord - base >= nfun)
            return 0;
        idx = (uint32_t)ord - base;
    }
    if (idx >= nfun)
        return 0;
    uint32_t rva = rd32(rva_ptr(m, afun + 4 * idx, 4));
    if (!rva)
        return 0;
    *out = rva;
    return 1;
}

static char *chase_seen[64];
static int chase_nseen;

/*
 * Resolve export `fname` (or ordinal `ord`) of embedded module t into `out`:
 * either an embedded address (abs, target, rva) or a system symbol, following
 * forwarders. Errors are stored in out->err.
 */
static void chase(int t, const char *fname, int ord, Import *out, int depth)
{
    uint32_t frva = 0;
    if (!find_export(t, fname, ord, &frva)) {
        out->err = fmtstr("no export %s in %s", fname ? fname : fmtstr("#%d", ord), mods[t].name);
        return;
    }
    uint32_t er = mods[t].dd[0][0], es = mods[t].dd[0][1];
    if (es && frva >= er && frva < er + es) {
        /* forwarder: "DLL.Func" or "DLL.#N" */
        const char *fw = rva_str(&mods[t], frva);
        const char *dot = strrchr(fw, '.');
        if (!dot || dot == fw || dot - fw > 255) {
            out->err = fmtstr("bad forwarder '%s' in %s", fw, mods[t].name);
            return;
        }
        char dll[256];
        memcpy(dll, fw, dot - fw);
        dll[dot - fw] = 0;
        const char *fn = dot + 1;
        int fo = -1;
        if (fn[0] == '#') {
            fo = atoi(fn + 1);
            fn = NULL;
        }
        char *hop = fmtstr("%s!%s", dll, fn ? fn : fmtstr("#%d", fo));
        if (depth > 32) {
            out->err = fmtstr("forwarder chain too long at %s", hop);
            return;
        }
        for (int k = 0; k < chase_nseen; k++)
            if (!strcasecmp(chase_seen[k], hop)) {
                out->err = fmtstr("forwarder cycle through %s", hop);
                return;
            }
        if (chase_nseen < 64)
            chase_seen[chase_nseen++] = hop;

        char *path;
        int j = lookup_dep(t, dll, &path);
        if (j < 0 && path)
            j = add_module(path, AW_WHY_IMPORT, 0);
        if (j >= 0) {
            chase(j, fn, fo, out, depth + 1);
            return;
        }
        if (is_system_dll(dll)) {
            char ns[256];
            snprintf(ns, sizeof ns, "%s", aw_normalize_module(dll));
            const char *name = fn ? fn : aw_ordinal_name(ns, fo);
            if (!name) {
                out->err = fmtstr("forwarded to %s ordinal %d, which has no name", dll, fo);
                return;
            }
            out->abs = 0;
            out->sym = sanitize_sym(fmtstr("__aw_%s_%s", ns, name));
            out->tdll = strdup(dll);
            out->tfunc = strdup(name);
            return;
        }
        out->err = fmtstr("forwarded to %s, which is neither embedded nor a system DLL", hop);
        return;
    }
    out->abs = 1;
    out->target = t;
    out->rva = frva;
    out->tdll = mods[t].name;
    out->tfunc = fname ? (char *)fname : fmtstr("#%d", ord);
}

static void resolve_import(int from, Import *im)
{
    im->abs = 0;
    im->bound = 1;
    im->sym = im->dsym;
    im->tdll = im->dll;
    im->tfunc = im->func;
    im->err = NULL;
    int t = lookup_dep(from, im->dll, NULL);
    if (t < 0) {
        /* system DLL: symbol as before. A delay-load of a DLL that is neither embedded nor
         * system stays unbound so the PE's helper reaches the runtime's clean miss path. */
        if (im->delay && !is_system_dll(im->dll))
            im->bound = 0;
        return;
    }
    if (im->delay) {
        im->bound = 0; /* left for the PE's __delayLoadHelper2 at run time */
        return;
    }
    chase_nseen = 0;
    chase(t, im->ord < 0 ? im->func : NULL, im->ord, im, 0);
}

static void resolve_all(void)
{
    for (int i = 0; i < nmods; i++)
        for (int k = 0; k < mods[i].nimps; k++)
            resolve_import(i, &mods[i].imps[k]);
}

/* ---------- image layout ---------- */

static int overlaps(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    return a < b + blen && b < a + alen;
}

static void apply_relocs(Module *m, uint64_t delta)
{
    uint32_t rva = m->dd[5][0], size = m->dd[5][1];
    if (!rva || !size)
        return; /* nothing to fix up (plan_bases refused images with stripped relocations) */
    uint32_t end = rva + size;
    for (uint32_t p = rva; p + 8 <= end;) {
        uint32_t page = rd32(rva_ptr(m, p, 8)), blk = rd32(rva_ptr(m, p + 4, 4));
        if (blk < 8 || (blk & 1) || p + blk > end)
            die("%s: bad base relocation block at RVA 0x%x", m->name, p);
        for (uint32_t k = 8; k < blk; k += 2) {
            uint16_t e = rd16(rva_ptr(m, p + k, 2));
            uint32_t off = page + (e & 0xfff);
            switch (e >> 12) {
            case 0: /* ABSOLUTE: padding */
                break;
            case 1: { /* HIGH */
                uint8_t *q = rva_ptr(m, off, 2);
                wr16(q, rd16(q) + (uint16_t)(delta >> 16));
                break;
            }
            case 2: { /* LOW */
                uint8_t *q = rva_ptr(m, off, 2);
                wr16(q, rd16(q) + (uint16_t)delta);
                break;
            }
            case 3: { /* HIGHLOW */
                uint8_t *q = rva_ptr(m, off, 4);
                wr32(q, rd32(q) + (uint32_t)delta);
                break;
            }
            case 10: { /* DIR64 */
                uint8_t *q = rva_ptr(m, off, 8);
                wr64(q, rd64(q) + delta);
                break;
            }
            default:
                die("%s: unsupported base relocation type %u at RVA 0x%x", m->name, e >> 12, off);
            }
        }
        p += blk;
    }
}

/* Assign every module its base (preferred when free) and rebase the rest. */
static void plan_bases(void)
{
    uint64_t lo = mods[0].base, len = mods[0].image_size;
    rtbase = 0x400000;
    if (!(lo + len <= rtbase || lo >= rtbase + RT_SPAN)) {
        /* The exe sits where the runtime normally goes (e.g. image base 0x400000).
         * Put the runtime right above it, still in the low 2 GiB: glibc's static
         * objects (crtbeginT.o, libc.a) use 32-bit absolute and PC-relative
         * relocations, so a runtime placed above 4 GiB does not link. */
        rtbase = (lo + len + 0xffffffull) & ~0xffffffull;
        if (rtbase + RT_SPAN > 0x80000000ull)
            die("exe image 0x%llx+0x%llx leaves no room for the runtime below 2 GiB",
                (unsigned long long)lo, (unsigned long long)len);
    }

    int *placed = calloc(nmods, sizeof *placed);
    placed[0] = 1;
    /* pass 1: keep preferred bases that do not collide; modules found through imports and
     * literals first (the exe's static closure before them), then the --bundle(-all) ones (often
     * many DLLs with the same default base) */
    for (int round = 0; round < 3; round++)
    for (int i = 1; i < nmods; i++) {
        Module *m = &mods[i];
        int r = m->is_static ? 0 : m->why <= AW_WHY_STRING ? 1 : 2;
        if (placed[i] || r != round)
            continue;
        int ok = !overlaps(m->pref_base, m->image_size, lo, len) &&
                 !overlaps(m->pref_base, m->image_size, rtbase, RT_SPAN);
        for (int j = 1; j < nmods && ok; j++)
            if (placed[j] && overlaps(m->pref_base, m->image_size, mods[j].base, mods[j].image_size))
                ok = 0;
        if (ok) {
            m->base = m->pref_base;
            placed[i] = 1;
        }
    }
    /* pass 2: the others get the first free slot above FIRST_SLOT */
    for (int i = 1; i < nmods; i++) {
        if (placed[i])
            continue;
        Module *m = &mods[i];
        /* No .reloc directory: like the Windows loader, rebase it without fixups unless the
         * image says its relocations were stripped (e.g. resource-only DLLs need none) */
        if ((!m->dd[5][0] || !m->dd[5][1]) && (m->coff_chars & 0x0001 /* IMAGE_FILE_RELOCS_STRIPPED */))
            die("%s: preferred image base 0x%llx is taken and the module's relocations were stripped, cannot relink it",
                m->name, (unsigned long long)m->pref_base);
        uint64_t sz = m->image_size, cand = FIRST_SLOT;
        for (;;) {
            int hit = 0;
            uint64_t end = 0;
            if (overlaps(cand, sz, lo, len)) {
                hit = 1;
                end = lo + len;
            } else if (overlaps(cand, sz, rtbase, RT_SPAN)) {
                hit = 1;
                end = rtbase + RT_SPAN;
            }
            for (int j = 1; j < nmods && !hit; j++)
                if (placed[j] && overlaps(cand, sz, mods[j].base, mods[j].image_size)) {
                    hit = 1;
                    end = mods[j].base + mods[j].image_size;
                }
            if (!hit)
                break;
            cand = (end + SLOT_ALIGN - 1) & ~(SLOT_ALIGN - 1);
            if (cand + sz > USER_TOP)
                die("no free address range for %s", m->name);
        }
        m->base = cand;
        placed[i] = 1;
        apply_relocs(m, m->base - m->pref_base);
        if (verbose)
            fprintf(stderr, "anywin: %s rebased 0x%llx -> 0x%llx\n", m->name,
                    (unsigned long long)m->pref_base, (unsigned long long)m->base);
    }
    free(placed);
}

static void add_dep(Module *m, int j)
{
    for (int k = 0; k < m->ndeps; k++)
        if (m->deps[k] == j)
            return;
    if (m->ndeps == m->cdeps) {
        m->cdeps = m->cdeps ? m->cdeps * 2 : 8;
        m->deps = realloc(m->deps, m->cdeps * sizeof *m->deps);
    }
    m->deps[m->ndeps++] = j;
}

/* static dependencies (non-delay), and the set loaded at process start */
static void compute_deps(void)
{
    for (int i = 0; i < nmods; i++) {
        Module *m = &mods[i];
        for (int k = 0; k < m->ndlls; k++)
            if (!m->dll_delay[k]) {
                int j = lookup_dep(i, m->dlls[k], NULL);
                if (j >= 0 && j != i)
                    add_dep(&mods[i], j);
            }
        for (int k = 0; k < m->nimps; k++) {
            Import *im = &m->imps[k];
            if (!im->delay && im->bound && im->abs && im->target != i)
                add_dep(&mods[i], im->target);
        }
    }
    int *stack = calloc(nmods, sizeof *stack);
    int sp = 0;
    stack[sp++] = 0;
    while (sp) {
        int i = stack[--sp];
        for (int k = 0; k < mods[i].ndeps; k++) {
            int j = mods[i].deps[k];
            if (!mods[j].is_static && j != 0) {
                mods[j].is_static = 1;
                stack[sp++] = j;
            }
        }
    }
    free(stack);
}

/* ---------- output ---------- */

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

static void mod_sec_name(char *buf, size_t n, int K, int s)
{
    if (K == 0) {
        if (s < 0)
            snprintf(buf, n, ".aw_hdr");
        else
            snprintf(buf, n, ".aw_s%d", s);
    } else {
        if (s < 0)
            snprintf(buf, n, ".aw_m%d_hdr", K);
        else
            snprintf(buf, n, ".aw_m%d_s%d", K, s);
    }
}

/* Emit image bytes [start,end) of module m, with bound IAT slots replaced by references. */
static void emit_range(FILE *o, const char *bin, const Module *m, uint32_t start, uint32_t end)
{
    int lo = 0, hi = m->nimps;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (m->imps[mid].slot_rva < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    int k = lo;
    uint32_t p = start;
    while (p < end) {
        while (k < m->nimps && (!m->imps[k].bound || m->imps[k].slot_rva < p))
            k++;
        uint32_t next = end;
        if (k < m->nimps && m->imps[k].slot_rva < end)
            next = m->imps[k].slot_rva;
        if (next > p) {
            /* trailing zeros as .zero to keep the output compact */
            uint32_t q = next;
            while (q > p && m->image[q - 1] == 0)
                q--;
            if (q > p)
                fprintf(o, "\t.incbin \"%s\", %u, %u\n", bin, p, q - p);
            if (next > q)
                fprintf(o, "\t.zero %u\n", next - q);
            p = next;
        }
        if (p < end) {
            const Import *im = &m->imps[k];
            const char *word = pe32 ? ".long" : ".quad";
            if (im->abs)
                fprintf(o, "\t%s 0x%llx\n", word, (unsigned long long)(mods[im->target].base + im->rva));
            else if (count_index(im->sym) >= 0)
                fprintf(o, "\t%s __aw_cc_thunk%d\n", word, count_index(im->sym));
            else {
                fprintf(o, "\t%s ", word);
                emit_quoted(o, im->sym);
                fprintf(o, "\n");
            }
            p += pe32 ? 4 : 8;
            k++;
        }
    }
}

static char **sectopts;
static int nsectopts, csectopts;

static void add_sectopt(const char *fmt, ...)
{
    if (nsectopts == csectopts) {
        csectopts = csectopts ? csectopts * 2 : 32;
        sectopts = realloc(sectopts, csectopts * sizeof *sectopts);
    }
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&sectopts[nsectopts], fmt, ap) < 0)
        die("out of memory");
    va_end(ap);
    nsectopts++;
}

static void emit_module(FILE *o, int K, const char *bin)
{
    Module *m = &mods[K];
    char nm[64];
    uint32_t hdr_end = (m->size_of_headers + 0xfff) & ~0xfffu;
    uint32_t first = m->image_size;
    for (int i = 0; i < m->nsects; i++)
        if (m->sects[i].vaddr < first)
            first = m->sects[i].vaddr;
    if (hdr_end > first)
        hdr_end = first;
    mod_sec_name(nm, sizeof nm, K, -1);
    fprintf(o, "\t.section %s,\"a\",@progbits\n", nm);
    fprintf(o, "\tawroot%dh:\n", K);
    emit_range(o, bin, m, 0, hdr_end);
    if (first > hdr_end)
        fprintf(o, "\t.zero %u\n", first - hdr_end);
    add_sectopt("-Wl,--section-start=%s=0x%llx", nm, (unsigned long long)m->base);

    for (int i = 0; i < m->nsects; i++) {
        Section *s = &m->sects[i];
        uint32_t start = s->vaddr;
        uint32_t end = s->vaddr + ((s->vsize + 0xfff) & ~0xfffu);
        if (i + 1 < m->nsects && end > m->sects[i + 1].vaddr)
            end = m->sects[i + 1].vaddr;
        if (end > m->image_size)
            end = m->image_size;
        if (end < start)
            end = start;
        int x = (s->chars & 0x20000000) != 0, w = (s->chars & 0x80000000) != 0;
        int has_data = 0;
        for (uint32_t k = start; k < end && !has_data; k++)
            has_data = m->image[k] != 0;
        for (int k = 0; k < m->nimps && !has_data; k++)
            has_data = m->imps[k].bound && m->imps[k].slot_rva >= start && m->imps[k].slot_rva < end;
        const char *flags = x ? (w ? "awx" : "ax") : (w ? "aw" : "a");
        mod_sec_name(nm, sizeof nm, K, i);
        fprintf(o, "\t.section %s,\"%s\",@%s\n", nm, flags, has_data ? "progbits" : "nobits");
        fprintf(o, "\tawroot%d_%d:\n", K, i);
        if (has_data)
            emit_range(o, bin, m, start, end);
        else
            fprintf(o, "\t.zero %u\n", end - start);
        add_sectopt("-Wl,--section-start=%s=0x%llx", nm, (unsigned long long)(m->base + start));
    }
}

/* the module table of runtime/modtab.h (struct layout is checked at the top) */
static void emit_table(FILE *o)
{
    fprintf(o, "\t.section .rodata\n\t.p2align 3\n\t.globl __aw_modules\n__aw_modules:\n");
    for (int i = 0; i < nmods; i++) {
        Module *m = &mods[i];
        uint32_t flags = i == 0 ? AW_MODF_EXE : AW_MODF_DLL | (m->is_static ? AW_MODF_STATIC : 0);
        uint32_t why = i == 0 ? AW_WHY_EXE : (uint32_t)m->why;
        /* pointers are 8 bytes on x86-64 and 4 on i386 (the i386 layout is 72 bytes: name at 24,
         * deps at 60; uint64_t members stay 8 bytes, 4-aligned) */
        const char *ptr = pe32 ? ".long" : ".quad";
        fprintf(o, "\t.long %u, %u\n", MOD_APP, flags);
        fprintf(o, "\t.quad 0x%llx\n", (unsigned long long)m->base);
        fprintf(o, "\t.long %u, %u\n", m->image_size, m->entry_rva);
        fprintf(o, "\t%s .Lmodname%d\n", ptr, i);
        fprintf(o, "\t.long %u, %u\n", m->dd[0][0], m->dd[0][1]);
        fprintf(o, "\t.long %u, %u\n", m->dd[3][0], m->dd[3][1]);
        fprintf(o, "\t.long %u, %u\n", m->dd[9][0], m->dd[9][1]);
        fprintf(o, "\t.long %u, %d\n", why, m->ndeps);
        if (m->ndeps)
            fprintf(o, "\t%s .Lmoddeps%d\n", ptr, i);
        else
            fprintf(o, "\t%s 0\n", ptr);
        fprintf(o, "\t.quad 0\n");
    }
    fprintf(o, "\t.section .rodata\n\t.globl __aw_nmodules\n\t.p2align 2\n__aw_nmodules:\n\t.long %d\n", nmods);
    for (int i = 0; i < nmods; i++) {
        fprintf(o, ".Lmodname%d:\n\t.asciz ", i);
        emit_quoted(o, mods[i].name);
        fprintf(o, "\n");
        if (mods[i].ndeps) {
            fprintf(o, "\t.p2align 2\n.Lmoddeps%d:\n", i);
            for (int k = 0; k < mods[i].ndeps; k++)
                fprintf(o, "\t.long %d\n", mods[i].deps[k]);
        }
    }
}

/* weak fallbacks for every system symbol the modules import, de-duplicated */
/* Roots for --gc-sections.  A program's sections are reached only through addresses the runtime
 * computes at run time (the module table holds raw base addresses), so the linker sees no reference
 * into them and would discard every one.  Each section carries an awroot label and this kept table
 * points at all of them, which is what holds the images in place; nothing else is rooted, so the
 * runtime's unreached, unexported code -- the Wayland protocol interfaces the backend never binds,
 * for one -- is dropped here, at relink time. */
static void emit_gc_roots(FILE *o)
{
    fprintf(o, "\t.section .rodata\n\t.p2align 3\n");
    for (int i = 0; i < nmods; i++) {
        fprintf(o, "\t%s awroot%dh\n", pe32 ? ".long" : ".quad", i);
        for (int k = 0; k < mods[i].nsects; k++)
            fprintf(o, "\t%s awroot%d_%d\n", pe32 ? ".long" : ".quad", i, k);
    }
}

/* --count-calls: thunk i = "incq counter i; jmp runtime function". Counters sit on their own
 * cache lines and are not atomic (approximate under contention, never a lock). The runtime
 * (aw_callcount_dump) writes them out at exit. */
static void emit_call_counters(FILE *o)
{
    if (!opt_count_calls)
        return;
    fprintf(o, "\t.text\n");
    for (int i = 0; i < ncc_syms; i++) {
        if (pe32)
            fprintf(o, "\t.p2align 4\n__aw_cc_thunk%d:\n\tlock addl $1, __aw_callcount_ctr+%d\n\tadcl $0, __aw_callcount_ctr+%d\n\tjmp ",
                    i, i * 64, i * 64 + 4);
        else
            fprintf(o, "\t.p2align 4\n__aw_cc_thunk%d:\n\tincq __aw_callcount_ctr+%d(%%rip)\n\tjmp ", i, i * 64);
        emit_quoted(o, cc_syms[i]);
        fprintf(o, "\n");
    }
    fprintf(o, "\t.bss\n\t.p2align 6\n\t.globl __aw_callcount_ctr\n__aw_callcount_ctr:\n\t.zero %d\n",
            ncc_syms * 64 + 64);
    fprintf(o, "\t.section .rodata\n\t.p2align 3\n\t.globl __aw_callcount_n\n__aw_callcount_n:\n\t%s %d\n",
            pe32 ? ".long" : ".quad", ncc_syms);
    fprintf(o, "\t.globl __aw_callcount_names\n__aw_callcount_names:\n");
    for (int i = 0; i < ncc_syms; i++)
        fprintf(o, "\t%s .Lccname%d\n", pe32 ? ".long" : ".quad", i);
    fprintf(o, "\t.section .rodata.str1.1,\"aMS\",@progbits,1\n");
    for (int i = 0; i < ncc_syms; i++)
        fprintf(o, ".Lccname%d:\n\t.asciz \"%s\"\n", i, cc_syms[i]);
}

/* x86: the argument bytes a stdcall export of `dll` pops, or -1 when unknown (cdecl, or not in
 * the table). Looked up under the DLL's own name, then under the runtime namespace it maps to. */
static int x86_stdcall_bytes(const char *dll, const char *func)
{
    char *k = dll_key(dll);
    const char *keys[2] = {k, aw_normalize_module(dll)};
    char pat[300];
    snprintf(pat, sizeof pat, " %s=", func);
    int r = -1;
    for (int t = 0; t < 2 && r < 0; t++)
        for (int i = 0; x86_argbytes[i] && r < 0; i++) {
            size_t kl = strlen(keys[t]);
            if (strncmp(x86_argbytes[i], keys[t], kl) || x86_argbytes[i][kl] != ' ')
                continue;
            const char *hit = strstr(x86_argbytes[i] + kl, pat);
            if (hit)
                r = 4 * atoi(hit + strlen(pat));
        }
    free(k);
    return r;
}

static void emit_stubs(FILE *o)
{
    fprintf(o, "\t.text\n");
    char **seen = NULL;
    int nseen = 0, cseen = 0, lab = 0;
    for (int i = 0; i < nmods; i++)
        for (int k = 0; k < mods[i].nimps; k++) {
            const Import *im = &mods[i].imps[k];
            if (!im->bound || im->abs)
                continue;
            int dup = 0;
            for (int j = 0; j < nseen && !dup; j++)
                dup = !strcmp(seen[j], im->sym);
            if (dup)
                continue;
            if (nseen == cseen) {
                cseen = cseen ? cseen * 2 : 256;
                seen = realloc(seen, cseen * sizeof *seen);
            }
            seen[nseen++] = im->sym;
            fprintf(o, "\t.weak ");
            emit_quoted(o, im->sym);
            fprintf(o, "\n");
            emit_quoted(o, im->sym);
            int nb = pe32 ? x86_stdcall_bytes(im->tdll, im->tfunc) : -1;
            if (pe32 && nb > 0) /* x86 stdcall: report, return 0 and pop the arguments */
                fprintf(o, ":\n\tpush $.Lname%d\n\tcall aw_unimplemented_ms\n\tret $%d\n", lab, nb);
            else if (pe32) /* x86 cdecl or unknown: return without popping (see start.c) */
                fprintf(o, ":\n\tmov $.Lname%d, %%eax\n\tjmp __aw_unimplemented\n", lab);
            else
                fprintf(o, ":\n\tlea .Lname%d(%%rip), %%rax\n\tjmp __aw_unimplemented\n", lab);
            fprintf(o, "\t.section .rodata.str1.1,\"aMS\",@progbits,1\n.Lname%d:\n\t.asciz \"%s!%s\"\n\t.text\n", lab,
                    im->tdll, im->tfunc);
            lab++;
        }
    free(seen);
}

static const char *why_name(int w)
{
    static const char *names[] = {"exe", "import", "string", "bundle", "bundle-all"};
    return w >= 0 && w <= AW_WHY_BUNDLE_ALL ? names[w] : "?";
}

static void print_list(void)
{
    if (!opt_no_dlls)
        for (int i = 0; i < nmods; i++)
            printf("%-4s %-28s %-11s base=0x%llx size=0x%x%s\n", i ? "dll" : "exe", mods[i].name,
                   why_name(mods[i].why), (unsigned long long)mods[i].base, mods[i].image_size,
                   mods[i].is_static ? " static" : "");
    for (int i = 0; i < nmods; i++) {
        if (nmods > 1 && !opt_no_dlls)
            printf("# imports of %s\n", mods[i].name);
        for (int k = 0; k < mods[i].nimps; k++) {
            const Import *im = &mods[i].imps[k];
            if (im->err)
                printf("%-4s %-28s %s  (%s)\n", "MISS", im->dll, im->func, im->err);
            else if (im->abs || !im->bound)
                printf("%-4s %-28s %s\n", "emb", im->dll, im->func);
            else
                printf("%-4s %-28s %s\n", runtime_has(im->sym) ? "ok" : "MISS", im->dll, im->func);
        }
    }
    /* managed P/Invokes: "pinv STATUS ASSEMBLY DLL FUNC" (the assembly may contain spaces; DLL and FUNC
     * are the last two words), then a summary comment line */
    if (npinv_asm) {
        int nmiss = 0;
        for (int k = 0; k < npinvs; k++) {
            const Pinvoke *p = &pinvs[k];
            nmiss += !p->ok;
            printf("pinv %-4s %-28s %-28s %s\n", p->ok ? "ok" : "MISS", p->assembly, p->dll, p->func);
        }
        printf("# managed P/Invokes: %d (%d not implemented), from %d managed assembl%s\n", npinvs, nmiss, npinv_asm,
               npinv_asm == 1 ? "y" : "ies");
    }
}

static int run(char *const argv[])
{
    if (verbose) {
        for (int i = 0; argv[i]; i++)
            fprintf(stderr, "%s ", argv[i]);
        fprintf(stderr, "\n");
    }
    pid_t pid = fork();
    if (pid == 0) {
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    int st;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static char *self_dir(void)
{
    static char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n < 0)
        die("readlink /proc/self/exe failed");
    buf[n] = 0;
    char *s = strrchr(buf, '/');
    if (s)
        *s = 0;
    return buf;
}

static char *dir_of(const char *p)
{
    const char *s = strrchr(p, '/');
    if (!s)
        return strdup(".");
    return strndup(p, s == p ? 1 : (size_t)(s - p));
}

static void usage(void)
{
    fprintf(stderr,
            "usage: anywin [options] input.exe [-o output]\n"
            "  -o FILE         output ELF path (default: input name without .exe)\n"
            "  -r FILE         runtime object (default: libanywin.o next to anywin)\n"
            "  --keep          keep intermediate files\n"
            "  --count-calls   count calls into each runtime function (profiling); the counts are\n"
            "                  written at exit to $ANYWIN_CALLS_OUT (default /tmp/anywin-calls.<pid>.txt)\n"
            "  --list          list modules (why included), imports and the P/Invokes of managed assemblies, and\n"
            "                  whether the runtime implements them\n"
            "  --no-dlls       relink only the exe (no DLL discovery, no string scan)\n"
            "  --dll-path DIR  also search DIR for DLLs (repeatable)\n"
            "  --bundle FILE   embed FILE (a path, or a DLL name searched like imports) (repeatable)\n"
            "  --bundle-all    embed every non-system *.dll and *.pyd in the exe's folder and its\n"
            "                  subfolders (for programs that LoadLibrary modules by computed path)\n"
            "  --static        always link a static ELF\n"
            "  --dynamic       always link a dynamic ELF (libc.so); by default only programs that use\n"
            "                  a DLL backed by a system library (opengl32 -> libGL, vulkan-1 -> libvulkan)\n"
            "                  are linked dynamically\n"
            "  --steam         let the game's steam_api64.dll reach the running Steam client\n"
            "                  (steamclient.so); links dynamically. Without it, Steam is not running\n"
            "                  for the program and the ELF stays static\n"
            "  -v              verbose\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL, *rt = NULL, *cc = getenv("CC");
    int keep = 0, list = 0;
    char **dll_paths = NULL;
    int ndll_paths = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            out = argv[++i];
        else if (!strcmp(argv[i], "-r") && i + 1 < argc)
            rt = argv[++i];
        else if (!strcmp(argv[i], "--keep"))
            keep = 1;
        else if (!strcmp(argv[i], "--list"))
            list = 1;
        else if (!strcmp(argv[i], "--no-dlls"))
            opt_no_dlls = 1;
        else if (!strcmp(argv[i], "--static"))
            link_dynamic = 0;
        else if (!strcmp(argv[i], "--dynamic"))
            link_dynamic = 1;
        else if (!strcmp(argv[i], "--steam"))
            opt_steam = 1;
        else if (!strcmp(argv[i], "--bundle-all"))
            opt_bundle_all = 1;
        else if (!strcmp(argv[i], "--count-calls"))
            opt_count_calls = 1;
        else if (!strcmp(argv[i], "--dll-path") && i + 1 < argc) {
            dll_paths = realloc(dll_paths, (ndll_paths + 1) * sizeof *dll_paths);
            dll_paths[ndll_paths++] = argv[++i];
        } else if (!strcmp(argv[i], "--bundle") && i + 1 < argc) {
            bundles = realloc(bundles, (nbundles + 1) * sizeof *bundles);
            bundles[nbundles++] = argv[++i];
        } else if (!strcmp(argv[i], "-v"))
            verbose = 1;
        else if (argv[i][0] == '-')
            usage();
        else if (!in)
            in = argv[i];
        else
            usage();
    }
    if (!in)
        usage();
    if (opt_no_dlls && (nbundles || opt_bundle_all))
        die("--no-dlls cannot be combined with --bundle or --bundle-all");
    /* the client is used through the game's own steam_api64.dll, which --no-dlls leaves out */
    if (opt_steam && opt_no_dlls)
        die("--steam needs the game's steam_api64.dll embedded; it cannot be combined with --no-dlls");
    if (!cc)
        cc = "cc";
    char outbuf[PATH_MAX];
    if (!out) {
        snprintf(outbuf, sizeof outbuf, "%s", in);
        size_t l = strlen(outbuf);
        if (l > 4 && !strcasecmp(outbuf + l - 4, ".exe"))
            outbuf[l - 4] = 0;
        else
            strcat(outbuf, ".elf");
        out = outbuf;
    }
    /* the exe's machine picks the runtime: libanywin.o (x86-64) or libanywin32.o (x86) */
    int exe32 = pe_machine(in) == 0x14c;
    char rtbuf[2 * PATH_MAX];
    if (!rt) {
        snprintf(rtbuf, sizeof rtbuf, "%s/%s", self_dir(), exe32 ? "libanywin32.o" : "libanywin.o");
        rt = rtbuf;
    }
    if (access(rt, R_OK))
        die(exe32 ? "runtime object %s not found: 32-bit programs need the x86 runtime (make builds it when a "
                    "32-bit C library is installed: lib32-glibc, libc6-dev-i386 or glibc-devel.i686)"
                  : "runtime object %s not found",
            rt);
    /* --steam: the Steam client bridge, next to the runtime object */
    char rtsteam[2 * PATH_MAX + 32];
    if (opt_steam && exe32)
        die("--steam: the Steam client bridge is x86-64 only (steamclient64.dll); not available for 32-bit programs");
    if (opt_steam) {
        char *d = dir_of(rt);
        snprintf(rtsteam, sizeof rtsteam, "%s/libanywin_steam.o", d);
        free(d);
        if (access(rtsteam, R_OK))
            die("--steam: %s not found", rtsteam);
    }

    /* Which symbols does the runtime provide?  (system DLL detection and reporting) */
    {
        char cmd[5 * PATH_MAX + 128];
        snprintf(cmd, sizeof cmd, "nm -g --defined-only '%s' %s%s%s 2>/dev/null", rt,
                 opt_steam ? "'" : "", opt_steam ? rtsteam : "", opt_steam ? "'" : "");
        FILE *p = popen(cmd, "r");
        if (p) {
            size_t len = 0;
            size_t clen = 0;
            FILE *m = open_memstream(&provided, &len);
            FILE *mc = open_memstream(&provided_code, &clen);
            char line[1024];
            while (fgets(line, sizeof line, p)) {
                char *s = strrchr(line, ' ');
                if (s && !strncmp(s + 1, "__aw_", 5)) {
                    char *sym = strchr(s + 1, '@') ? sanitize_sym(s + 1) : strdup(s + 1);
                    fputs(sym, m);
                    if (s - line >= 2 && strchr("TtWi", s[-1]))
                        fputs(sym, mc);
                    free(sym);
                }
            }
            fputc(0, m);
            fclose(m);
            fputc(0, mc);
            fclose(mc);
            pclose(p);
        }
    }

    add_module(in, AW_WHY_EXE, 1);
    if (!opt_no_dlls) {
        dll_dirs = calloc(ndll_paths + 1, sizeof *dll_dirs);
        dll_dirs[0] = dir_of(in);
        ndll_dirs = 1 + ndll_paths;
        for (int j = 0; j < ndll_paths; j++)
            dll_dirs[1 + j] = dll_paths[j];
        exe_dir_real = real_of(dll_dirs[0]);
        free(mods[0].dir);
        mods[0].dir = strdup(exe_dir_real);
        for (int j = 0; j < ndll_dirs; j++)
            index_dir(dll_dirs[j], j, 0);
        for (int b = 0; b < nbundles; b++) {
            if (is_system_dll(base_of(bundles[b])))
                die("--bundle %s: a system DLL (the runtime emulates it), not embedded", bundles[b]);
            char *path = NULL;
            if (strchr(bundles[b], '/') || !access(bundles[b], R_OK))
                path = strdup(bundles[b]);
            else
                path = find_dll_file_from(exe_dir_real, bundles[b]);
            if (!path)
                for (int j = 0; j < ndllfiles; j++)
                    if (dllfiles[j].managed && !strcasecmp(dllfiles[j].name, base_of(bundles[b])))
                        path = strdup(dllfiles[j].path); /* refused below */
            if (!path)
                die("--bundle %s: no such DLL", bundles[b]);
            if (pe_is_managed(path))
                die("--bundle %s: a .NET assembly, which the program's CLR loads from disk; it is not embedded",
                    bundles[b]);
            want_file(path, AW_WHY_BUNDLE);
        }
        if (opt_bundle_all)
            for (int j = 0; j < ndllfiles; j++)
                if (dllfiles[j].dirno == 0 && dllfiles[j].x64 && !dllfiles[j].managed &&
                    !is_system_dll(dllfiles[j].name))
                    want_file(dllfiles[j].path, AW_WHY_BUNDLE_ALL);
        /* discovery: every module's imports and literals, until nothing new turns up; then, for a
         * program that runs .NET code, the native DLLs its assemblies name, and again */
        for (int managed_done = 0;;) {
            int before = nmods;
            for (int i = 0; i < nmods; i++)
                if (!mods[i].processed)
                    process_module(i);
            resolve_all();
            if (nmods == before && saw_managed && !managed_done) {
                managed_done = 1;
                scan_managed_assemblies();
            }
            if (nmods == before)
                break;
        }
        if (!opt_bundle_all) {
            /* Python extension modules are only ever loaded by computed path */
            int left = 0;
            for (int j = 0; j < ndllfiles; j++)
                if (dllfiles[j].dirno == 0 && dllfiles[j].x64 && !has_dll_ext(dllfiles[j].name) &&
                    find_path(dllfiles[j].path) < 0)
                    left++;
            if (left)
                fprintf(stderr,
                        "anywin: note: %d Python extension module(s) (.pyd) in the exe's folder tree are loaded "
                        "at run time by path; relink with --bundle-all to include them\n",
                        left);
        }
    } else {
        resolve_all();
    }
    compute_deps(); /* module indices only: the static set guides plan_bases */
    plan_bases();

    if (list) {
        if (saw_managed)
            scan_managed_pinvokes();
        print_list();
        return 0;
    }
    int total_imports = 0;
    for (int i = 0; i < nmods; i++)
        for (int k = 0; k < mods[i].nimps; k++) {
            total_imports++;
            if (mods[i].imps[k].err)
                die("%s: import %s!%s: %s", mods[i].name, mods[i].imps[k].dll, mods[i].imps[k].func,
                    mods[i].imps[k].err);
        }

    /* imports the runtime does not implement are reported; their stubs still link */
    int missing = 0;
    for (int i = 0; i < nmods; i++)
        for (int k = 0; k < mods[i].nimps; k++) {
            const Import *im = &mods[i].imps[k];
            if (!im->bound || im->abs)
                continue;
            if (!runtime_has(im->sym)) {
                missing++;
                fprintf(stderr, "anywin: warning: %s!%s not implemented (stubbed)\n", im->tdll, im->tfunc);
            }
        }

    /* work directory */
    char tmpl[] = "/tmp/anywin.XXXXXX";
    char *wd = mkdtemp(tmpl);
    if (!wd)
        die("mkdtemp failed");
    char asmf[PATH_MAX], obj[PATH_MAX];
    snprintf(asmf, sizeof asmf, "%s/image.S", wd);
    snprintf(obj, sizeof obj, "%s/image.o", wd);

    /* copy the runtime object with the '@' in decorated names rewritten (see sanitize_sym) */
    char rtsan[PATH_MAX], renames[PATH_MAX];
    snprintf(rtsan, sizeof rtsan, "%s/runtime.o", wd);
    snprintf(renames, sizeof renames, "%s/renames.txt", wd);
    {
        char cmd[2 * PATH_MAX + 64];
        snprintf(cmd, sizeof cmd, "nm -g --defined-only '%s' 2>/dev/null", rt);
        FILE *p = popen(cmd, "r");
        FILE *rf = fopen(renames, "w");
        int any = 0;
        if (p && rf) {
            char line[4096];
            while (fgets(line, sizeof line, p)) {
                char *s = strrchr(line, ' ');
                if (!s || strncmp(s + 1, "__aw_", 5) || !strchr(s + 1, '@'))
                    continue;
                char *old = strdup(s + 1);
                char *nl = strchr(old, '\n');
                if (nl)
                    *nl = 0;
                char *new = sanitize_sym(old);
                fprintf(rf, "%s %s\n", old, new);
                free(old);
                free(new);
                any = 1;
            }
        }
        if (p)
            pclose(p);
        if (rf)
            fclose(rf);
        if (any) {
            char *oc[] = {"objcopy", "--redefine-syms", renames, (char *)rt, rtsan, NULL};
            if (run(oc)) {
                unlink(rtsan);
                unlink(renames);
                die("objcopy of the runtime object failed");
            }
        }
    }
    char **bins = calloc(nmods, sizeof *bins);
    for (int i = 0; i < nmods; i++) {
        if (asprintf(&bins[i], "%s/image%d.bin", wd, i) < 0)
            die("out of memory");
        FILE *f = fopen(bins[i], "wb");
        if (!f)
            die("cannot write %s", bins[i]);
        fwrite(mods[i].image, 1, mods[i].image_size, f);
        fclose(f);
    }

    FILE *o = fopen(asmf, "w");
    if (!o)
        die("cannot write %s", asmf);
    fprintf(o, "/* generated by anywin from %s */\n", in);
    fprintf(o, "\t.globl __aw_image_base\n\t.set __aw_image_base, 0x%llx\n", (unsigned long long)mods[0].base);
    fprintf(o, "\t.globl __aw_image_size\n\t.set __aw_image_size, 0x%x\n", mods[0].image_size);
    for (int i = 0; i < nmods; i++)
        emit_module(o, i, bins[i]);

    /* image description for the runtime (the exe) */
    fprintf(o, "\t.section .rodata\n\t.globl __aw_image_entry\n__aw_image_entry:\n\t%s 0x%llx\n",
            pe32 ? ".long" : ".quad", (unsigned long long)(mods[0].base + mods[0].entry_rva));
    fprintf(o, "\t.globl __aw_image_subsystem\n__aw_image_subsystem:\n\t.long %d\n", mods[0].subsystem);
    /* GPU programs keep their X11 path even on a Wayland desktop (see needs_gpu_x11) */
    if (needs_gpu_x11)
        fprintf(o, "\t.section .rodata\n\t.globl __aw_gpu_needs_x11\n__aw_gpu_needs_x11:\n\t.long 1\n");
    emit_table(o);
    emit_gc_roots(o);
    emit_call_counters(o);
    emit_stubs(o);
    fprintf(o, "\t.section .note.GNU-stack,\"\",@progbits\n");
    fclose(o);

    char *as_argv[] = {(char *)cc, pe32 ? "-m32" : "-m64", "-c", asmf, "-o", obj, NULL};
    if (run(as_argv))
        die("assembling failed");

    /* place the runtime ELF image away from the PE images */
    char ttext[64];
    snprintf(ttext, sizeof ttext, "-Wl,-Ttext-segment=0x%llx", (unsigned long long)rtbase);

    char **ld = calloc(64 + nsectopts, sizeof(char *));
    int n = 0;
    ld[n++] = (char *)cc;
    if (pe32)
        ld[n++] = "-m32";
    int dyn = link_dynamic >= 0 ? link_dynamic : needs_dynamic;
    if (!dyn)
        ld[n++] = "-static";
    else if (verbose || link_dynamic < 0)
        fprintf(stderr, "anywin: linking dynamically (%s)\n",
                link_dynamic > 0 ? "--dynamic" : fmtstr("uses %s", needs_dynamic_why));
    ld[n++] = "-no-pie";
    if (!getenv("ANYWIN_KEEP_SYMBOLS")) /* debugging: keep the runtime's symbols */
        ld[n++] = "-s";
    ld[n++] = "-o";
    ld[n++] = (char *)out;
    ld[n++] = obj;
    ld[n++] = access(rtsan, R_OK) == 0 ? rtsan : (char *)rt;
    ld[n++] = ttext;
    for (int i = 0; i < nsectopts; i++)
        ld[n++] = sectopts[i];
    ld[n++] = "-Wl,--gc-sections";
    ld[n++] = "-Wl,--no-warn-rwx-segments";
    ld[n++] = "-Wl,-z,noexecstack";
    ld[n++] = "-lm";
    ld[n++] = "-lpthread";
    ld[n++] = "-lresolv"; /* DnsQuery_W: ns_initparse/ns_parserr */
    /* extra flags, e.g. ANYWIN_LDFLAGS=-Wl,--unresolved-symbols=ignore-all during development */
    char *extra = getenv("ANYWIN_LDFLAGS") ? strdup(getenv("ANYWIN_LDFLAGS")) : NULL;
    for (char *t = extra ? strtok(extra, " ") : NULL; t && n < 40 + nsectopts; t = strtok(NULL, " "))
        ld[n++] = t;
    /* The bridge is linked only into a program that embeds Valve's steam_api64. The client is a
     * host shared library, so a static link cannot reach it; say so. */
    if (opt_steam && !saw_steam)
        fprintf(stderr, "anywin: --steam: no steam_api64/steam_api found; the Steam client bridge "
                        "is not linked\n");
    if (opt_steam && saw_steam && !dyn)
        fprintf(stderr, "anywin: --steam on a static ELF: Steam cannot start; omit --static to "
                        "use it\n");
    if (opt_steam && saw_steam)
        ld[n++] = rtsteam;
    ld[n] = NULL;
    if (run(ld))
        die("linking failed (work dir %s)", wd);

    if (!keep) {
        for (int i = 0; i < nmods; i++)
            unlink(bins[i]);
        unlink(asmf);
        unlink(obj);
        unlink(rtsan);
        unlink(renames);
        rmdir(wd);
    } else
        fprintf(stderr, "anywin: intermediate files kept in %s\n", wd);
    fprintf(stderr, "anywin: %s -> %s (%d imports, %d unimplemented, %d dlls)\n", in, out, total_imports, missing,
            nmods - 1);
    return 0;
}
