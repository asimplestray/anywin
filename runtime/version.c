/* anywin runtime - version.dll and wintrust.dll.
 *
 * GetFileVersionInfoSize / GetFileVersionInfo read the VS_VERSION_INFO resource (RT_VERSION) of a
 * file: a module linked into the program (the program itself, or a DLL beside it) is read from
 * its image in memory, any other PE file from disk. As on Windows the size reported is twice the
 * resource plus 4 bytes: the copy is followed by the "FE2X" signature, and VerQueryValueA keeps
 * its ANSI copies of strings in that second half (ANSI is UTF-8 in this runtime). VerQueryValue
 * walks the block by key ("\\" is the VS_FIXEDFILEINFO, "\\StringFileInfo\\040904b0\\FileVersion",
 * "\\VarFileInfo\\Translation"), comparing keys case-insensitively as Wine's
 * VersionInfo32_QueryValue does. Only 32-bit (Unicode) version resources are understood.
 * Files are reported as unsigned (TRUST_E_NOSIGNATURE). */
#include "aw.h"
#include "modules.h"

#define ERROR_FILE_NOT_FOUND_ 2
#define ERROR_INVALID_DATA_ 13
#define ERROR_INVALID_PARAMETER_ 87
#define ERROR_RESOURCE_DATA_NOT_FOUND 1812
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
#define TRUST_E_NOSIGNATURE ((LONG)0x800B0100)
#define RT_VERSION_ 16

extern DWORD WINAPI __aw_kernel32_GetModuleFileNameW(HMODULE h, WCHAR *buf, DWORD n);
extern HANDLE WINAPI __aw_kernel32_CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
extern BOOL WINAPI __aw_kernel32_ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
extern DWORD WINAPI __aw_kernel32_GetFileSize(HANDLE, DWORD *);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE);

/* ---- finding the resource ------------------------------------------------------------------ */
typedef struct {
    const uint8_t *img;  /* in memory: the image base; from disk: the file */
    size_t size;         /* the file's size (0 for an image in memory: no bounds) */
    int mapped;          /* img is a loaded image (RVA = offset) */
    const uint8_t *sec;  /* section table (file only) */
    int nsec;
} pe_view;

/* pointer to `len` bytes at an RVA, or NULL */
static const uint8_t *pe_at(const pe_view *v, uint32_t rva, uint32_t len)
{
    if (v->mapped)
        return v->img + rva;
    for (int i = 0; i < v->nsec; i++) {
        const uint8_t *s = v->sec + 40 * i;
        uint32_t vsize, va, rawsize, rawoff;
        memcpy(&vsize, s + 8, 4);
        memcpy(&va, s + 12, 4);
        memcpy(&rawsize, s + 16, 4);
        memcpy(&rawoff, s + 20, 4);
        uint32_t span = vsize > rawsize ? vsize : rawsize;
        if (rva >= va && rva - va < span) {
            uint64_t off = (uint64_t)rawoff + (rva - va);
            if (off + len > v->size || rva - va + (uint64_t)len > rawsize)
                return NULL;
            return v->img + off;
        }
    }
    return NULL;
}

static int pe_open(pe_view *v)
{
    const uint8_t *b = v->img;
    if (!v->mapped && v->size < 0x40)
        return 0;
    if (b[0] != 'M' || b[1] != 'Z')
        return 0;
    uint32_t pe;
    memcpy(&pe, b + 0x3c, 4);
    if (!v->mapped && (uint64_t)pe + 24 + 2 > v->size)
        return 0;
    if (memcmp(b + pe, "PE\0\0", 4))
        return 0;
    uint16_t nsec, optsz;
    memcpy(&nsec, b + pe + 6, 2);
    memcpy(&optsz, b + pe + 20, 2);
    v->nsec = nsec;
    v->sec = b + pe + 24 + optsz;
    if (!v->mapped && (uint64_t)(v->sec - b) + 40ull * nsec > v->size)
        return 0;
    return 1;
}

/* the first entry of a resource directory: its OffsetToData */
static int res_first(const pe_view *v, uint32_t rsrc, uint32_t dir_off, uint32_t *out)
{
    const uint8_t *d = pe_at(v, rsrc + dir_off, 16 + 8);
    if (!d)
        return 0;
    uint16_t named, ids;
    memcpy(&named, d + 12, 2);
    memcpy(&ids, d + 14, 2);
    if (!named && !ids)
        return 0;
    memcpy(out, d + 16 + 4, 4);
    return 1;
}

/* the RT_VERSION resource: the first name and language under type 16 */
static const uint8_t *find_version(const pe_view *v, uint32_t *size)
{
    const uint8_t *b = v->img;
    uint32_t pe;
    memcpy(&pe, b + 0x3c, 4);
    const uint8_t *opt = b + pe + 24;
    uint16_t magic;
    memcpy(&magic, opt, 2);
    int ndirs_off = magic == 0x20b ? 108 : 92, dirs_off = magic == 0x20b ? 112 : 96;
    uint32_t ndirs, rsrc, rsz;
    memcpy(&ndirs, opt + ndirs_off, 4);
    if (ndirs < 3)
        return NULL;
    memcpy(&rsrc, opt + dirs_off + 16, 4);
    memcpy(&rsz, opt + dirs_off + 20, 4);
    if (!rsrc || !rsz)
        return NULL;
    const uint8_t *root = pe_at(v, rsrc, 16);
    if (!root)
        return NULL;
    uint16_t named, ids;
    memcpy(&named, root + 12, 2);
    memcpy(&ids, root + 14, 2);
    uint32_t type_off = 0;
    int found = 0;
    for (uint32_t i = 0; i < (uint32_t)named + ids && i < 4096; i++) {
        const uint8_t *e = pe_at(v, rsrc + 16 + 8 * i, 8);
        if (!e)
            return NULL;
        uint32_t name, off;
        memcpy(&name, e, 4);
        memcpy(&off, e + 4, 4);
        if (name == RT_VERSION_ && (off & 0x80000000u)) {
            type_off = off & 0x7fffffffu;
            found = 1;
            break;
        }
    }
    uint32_t off;
    if (!found || !res_first(v, rsrc, type_off, &off) || !(off & 0x80000000u))
        return NULL;
    if (!res_first(v, rsrc, off & 0x7fffffffu, &off) || (off & 0x80000000u))
        return NULL;
    const uint8_t *de = pe_at(v, rsrc + off, 16);
    if (!de)
        return NULL;
    uint32_t drva, dsz;
    memcpy(&drva, de, 4);
    memcpy(&dsz, de + 4, 4);
    const uint8_t *data = pe_at(v, drva, dsz);
    if (!data)
        return NULL;
    *size = dsz;
    return data;
}

static WCHAR wfold(WCHAR c)
{
    if (c >= 'a' && c <= 'z')
        return (WCHAR)(c - 32);
    return c == '/' ? '\\' : c;
}

static int path_eq(const WCHAR *a, const WCHAR *b)
{
    while (*a && wfold(*a) == wfold(*b))
        a++, b++;
    return wfold(*a) == wfold(*b);
}

static const WCHAR *base_name(const WCHAR *p)
{
    const WCHAR *b = p;
    for (; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            b = p + 1;
    return b;
}

/* a module of the program whose file is `path` (its full name, or only its file name) */
static int module_for(const WCHAR *path)
{
    int bare = base_name(path) == path;
    for (int i = 0; i < aw_mod_count(); i++) {
        const aw_module *m = aw_mod_get(i);
        if (!m || !m->base)
            continue;
        WCHAR name[1024];
        if (!__aw_kernel32_GetModuleFileNameW(i == 0 ? NULL : (HMODULE)(uintptr_t)m->base, name, 1024))
            continue;
        if (path_eq(path, name) || (bare && path_eq(path, base_name(name))))
            return i;
    }
    return -1;
}

/* the version resource of `path`, copied into a malloc'd buffer */
static uint8_t *load_version(const WCHAR *path, uint32_t *size)
{
    if (!path || !path[0]) {
        aw_set_last_error(ERROR_INVALID_PARAMETER_);
        return NULL;
    }
    pe_view v;
    memset(&v, 0, sizeof v);
    uint8_t *file = NULL;
    int mi = module_for(path);
    if (mi >= 0) {
        v.img = (const uint8_t *)(uintptr_t)aw_mod_get(mi)->base;
        v.mapped = 1;
    } else {
        HANDLE h = __aw_kernel32_CreateFileW(path, 0x80000000u /* GENERIC_READ */, 1 | 2, NULL, 3 /* OPEN_EXISTING */, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            return NULL; /* CreateFile set the error (ERROR_FILE_NOT_FOUND, ...) */
        DWORD hi = 0, lo = __aw_kernel32_GetFileSize(h, &hi);
        if (lo == 0xffffffffu || hi || lo > (256u << 20)) {
            __aw_kernel32_CloseHandle(h);
            aw_set_last_error(ERROR_RESOURCE_DATA_NOT_FOUND);
            return NULL;
        }
        file = malloc(lo ? lo : 1);
        DWORD got = 0;
        if (!file || !__aw_kernel32_ReadFile(h, file, lo, &got, NULL) || got != lo) {
            __aw_kernel32_CloseHandle(h);
            free(file);
            aw_set_last_error(ERROR_RESOURCE_DATA_NOT_FOUND);
            return NULL;
        }
        __aw_kernel32_CloseHandle(h);
        v.img = file;
        v.size = lo;
    }
    const uint8_t *res = pe_open(&v) ? find_version(&v, size) : NULL;
    uint8_t *copy = NULL;
    if (res && *size >= 6) {
        copy = malloc(*size);
        if (copy)
            memcpy(copy, res, *size);
    }
    free(file);
    if (!copy)
        aw_set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    return copy;
}

/* ---- the API ---------------------------------------------------------------------------------- */
static DWORD info_size(const WCHAR *file, DWORD *handle)
{
    if (handle)
        *handle = 0;
    uint32_t size = 0;
    uint8_t *res = load_version(file, &size);
    if (!res)
        return 0;
    WORD wlen;
    memcpy(&wlen, res, 2);
    free(res);
    if (wlen > size)
        wlen = (WORD)size;
    aw_set_last_error(0);
    return (DWORD)wlen * 2 + 4; /* room for the ANSI copies VerQueryValueA makes */
}

static BOOL info_get(const WCHAR *file, DWORD len, void *data)
{
    if (!data) {
        aw_set_last_error(ERROR_INVALID_DATA_);
        return FALSE;
    }
    uint32_t size = 0;
    uint8_t *res = load_version(file, &size);
    if (!res)
        return FALSE;
    WORD wlen;
    memcpy(&wlen, res, 2);
    if (wlen > size)
        wlen = (WORD)size;
    DWORD n = len < wlen ? len : wlen;
    memcpy(data, res, n);
    if (len > n) { /* the "FE2X" signature after the block, as Windows writes it */
        DWORD sig = len - n < 4 ? len - n : 4;
        memcpy((uint8_t *)data + n, "FE2X", sig);
    }
    free(res);
    return TRUE;
}

API(version, DWORD, GetFileVersionInfoSizeW, (const WCHAR *file, DWORD *handle)) { return info_size(file, handle); }
API(version, DWORD, GetFileVersionInfoSizeExW, (DWORD flags, const WCHAR *file, DWORD *handle))
{
    (void)flags;
    return info_size(file, handle);
}
API(version, BOOL, GetFileVersionInfoW, (const WCHAR *file, DWORD handle, DWORD len, void *data))
{
    (void)handle;
    return info_get(file, len, data);
}
API(version, BOOL, GetFileVersionInfoExW, (DWORD flags, const WCHAR *file, DWORD handle, DWORD len, void *data))
{
    (void)flags;
    (void)handle;
    return info_get(file, len, data);
}

API(version, DWORD, GetFileVersionInfoSizeA, (const char *file, DWORD *handle))
{
    WCHAR *w = file ? aw_u2w(file, -1) : NULL;
    DWORD r = info_size(w, handle);
    free(w);
    return r;
}
API(version, DWORD, GetFileVersionInfoSizeExA, (DWORD flags, const char *file, DWORD *handle))
{
    (void)flags;
    return __aw_version_GetFileVersionInfoSizeA(file, handle);
}
API(version, BOOL, GetFileVersionInfoA, (const char *file, DWORD handle, DWORD len, void *data))
{
    (void)handle;
    WCHAR *w = file ? aw_u2w(file, -1) : NULL;
    BOOL r = info_get(w, len, data);
    free(w);
    return r;
}
API(version, BOOL, GetFileVersionInfoExA, (DWORD flags, const char *file, DWORD handle, DWORD len, void *data))
{
    (void)flags;
    return __aw_version_GetFileVersionInfoA(file, handle, len, data);
}

/* ---- VerQueryValue ------------------------------------------------------------------------- */
/* a block: WORD wLength, WORD wValueLength, WORD wType (1: text), the key, the value and the
 * children, each DWORD aligned (offsets from the start of the whole resource) */
static size_t align4(size_t o) { return (o + 3) & ~(size_t)3; }

static size_t key_end(const uint8_t *base, size_t blk, size_t lim)
{
    size_t o = blk + 6;
    while (o + 2 <= lim) {
        WORD c;
        memcpy(&c, base + o, 2);
        o += 2;
        if (!c)
            return o;
    }
    return lim;
}

static size_t value_off(const uint8_t *base, size_t blk, size_t lim) { return align4(key_end(base, blk, lim)); }

static size_t children_off(const uint8_t *base, size_t blk, size_t lim)
{
    WORD vlen, type;
    memcpy(&vlen, base + blk + 2, 2);
    memcpy(&type, base + blk + 4, 2);
    return align4(value_off(base, blk, lim) + (size_t)vlen * (type ? 2 : 1));
}

static int key_is(const uint8_t *base, size_t blk, size_t lim, const WCHAR *key, size_t n)
{
    size_t o = blk + 6;
    for (size_t i = 0; i < n; i++, o += 2) {
        if (o + 2 > lim)
            return 0;
        WORD c;
        memcpy(&c, base + o, 2);
        if (!c || wfold(c) != wfold(key[i]))
            return 0;
    }
    WORD z = 1;
    if (o + 2 <= lim)
        memcpy(&z, base + o, 2);
    return z == 0;
}

static BOOL query(const void *block, const WCHAR *sub, void **out, UINT *len, int *text)
{
    const uint8_t *base = block;
    WORD total;
    memcpy(&total, base, 2);
    size_t blk = 0, lim = total;
    if (!sub)
        sub = u"";
    while (*sub) {
        const WCHAR *e = sub;
        while (*e && *e != '\\')
            e++;
        if (e == sub) {
            sub++;
            continue;
        }
        size_t n = (size_t)(e - sub);
        WORD blen;
        memcpy(&blen, base + blk, 2);
        size_t end = blk + blen < lim ? blk + blen : lim;
        size_t c = children_off(base, blk, end), found = (size_t)-1;
        while (c + 6 <= end) {
            WORD clen;
            memcpy(&clen, base + c, 2);
            if (key_is(base, c, c + clen < end ? c + clen : end, sub, n)) {
                found = c;
                break;
            }
            if (!clen)
                break;
            c = align4(c + clen);
        }
        if (found == (size_t)-1) {
            *text = 0;
            aw_set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
            return FALSE;
        }
        blk = found;
        sub = e;
    }
    WORD blen, vlen, type;
    memcpy(&blen, base + blk, 2);
    memcpy(&vlen, base + blk + 2, 2);
    memcpy(&type, base + blk + 4, 2);
    *out = (void *)(base + value_off(base, blk, blk + blen));
    if (len)
        *len = vlen;
    *text = type != 0;
    return TRUE;
}

API(version, BOOL, VerQueryValueW, (const void *block, const WCHAR *sub, void **out, UINT *len))
{
    if (!block || !out) {
        aw_set_last_error(ERROR_INVALID_PARAMETER_);
        return FALSE;
    }
    int text;
    return query(block, sub, out, len, &text);
}

/* a text value is converted into the second half of the buffer, at the same offset as the
 * UTF-16 string in the first half (Wine's layout) */
API(version, BOOL, VerQueryValueA, (const void *block, const char *sub, void **out, UINT *len))
{
    if (!block || !out) {
        aw_set_last_error(ERROR_INVALID_PARAMETER_);
        return FALSE;
    }
    WCHAR *w = aw_u2w(sub ? sub : "", -1);
    int text = 0;
    UINT vlen = 0;
    BOOL ok = query(block, w, out, &vlen, &text);
    free(w);
    if (len)
        *len = vlen;
    if (ok && text) {
        WORD total;
        memcpy(&total, block, 2);
        size_t pos = (size_t)((const uint8_t *)*out - (const uint8_t *)block);
        char *dst = (char *)block + total + 4 + pos;
        size_t room = pos < total ? total - pos : 0;
        if (!room)
            return FALSE;
        WCHAR *tmp = malloc(((size_t)vlen + 1) * sizeof(WCHAR));
        if (!tmp)
            return FALSE;
        memcpy(tmp, *out, (size_t)vlen * sizeof(WCHAR));
        tmp[vlen] = 0;
        char *u = aw_w2u(tmp, -1);
        free(tmp);
        size_t n = u ? strlen(u) : 0;
        if (n + 1 > room)
            n = room - 1;
        if (u)
            memcpy(dst, u, n);
        dst[n] = 0;
        free(u);
        *out = dst;
        if (len) /* the terminator counts when it was part of the value */
            *len = (UINT)(n + (vlen && ((const WCHAR *)((const uint8_t *)block + pos))[vlen - 1] == 0 ? 1 : 0));
    }
    return ok;
}

API(wintrust, LONG, WinVerifyTrust, (void *hwnd, void *action, void *data))
{
    (void)hwnd;
    (void)action;
    (void)data;
    return TRUST_E_NOSIGNATURE;
}
