/* anywin user32: LoadStringA / LoadStringW over the string tables (RT_STRING) of an embedded module.
 *
 * String id N lives in resource block (N >> 4) + 1, which holds 16 strings, each a 16-bit length
 * followed by that many UTF-16 characters (no terminator).  hInstance NULL is the program; a module
 * that is not embedded (a system DLL) has no resources: 0 is returned.  The ANSI charset of this
 * runtime is UTF-8. */
#include "aw.h"

#define RT_STRING 6
#define ERR_RESOURCE_NAME_NOT_FOUND 1814
#define ERR_INVALID_PARAMETER 87

/* the string with id `id`: *len characters at the returned pointer, or NULL */
static const WCHAR *find_string(HINSTANCE mod, UINT id, UINT *len)
{
    uint32_t size = 0;
    const uint8_t *blk = aw_find_resource(mod, (const void *)(uintptr_t)RT_STRING,
                                          (const void *)(uintptr_t)((id >> 4) + 1), &size);
    if (!blk)
        return NULL;
    uint32_t off = 0;
    for (UINT i = 0; i < (id & 15); i++) {
        if (off + 2 > size)
            return NULL;
        uint16_t n;
        memcpy(&n, blk + off, 2);
        off += 2 + 2u * n;
    }
    uint16_t n;
    if (off + 2 > size)
        return NULL;
    memcpy(&n, blk + off, 2);
    if (off + 2 + 2u * n > size)
        return NULL;
    *len = n;
    return (const WCHAR *)(blk + off + 2);
}

/* With cch 0 the buffer argument receives a pointer to the read-only string in the resource (not
 * terminated) and the length is returned. */
API(user32, int, LoadStringW, (HINSTANCE mod, UINT id, WCHAR *buf, int cch))
{
    UINT n = 0;
    const WCHAR *s = find_string(mod, id, &n);
    if (!s || !n) {
        if (!s)
            aw_set_last_error(ERR_RESOURCE_NAME_NOT_FOUND);
        if (buf && cch > 0)
            buf[0] = 0;
        return 0;
    }
    if (cch < 0 || !buf) { /* cch == 0 stores a pointer into the resource through buf */
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    if (cch == 0) {
        *(const WCHAR **)buf = s;
        return (int)n;
    }
    UINT m = n < (UINT)cch - 1 ? n : (UINT)cch - 1;
    memcpy(buf, s, m * sizeof(WCHAR));
    buf[m] = 0;
    return (int)m;
}

/* bytes copied, whole UTF-8 characters only, always terminated when cch > 0 */
API(user32, int, LoadStringA, (HINSTANCE mod, UINT id, char *buf, int cch))
{
    UINT n = 0;
    const WCHAR *s = find_string(mod, id, &n);
    if (!s) {
        aw_set_last_error(ERR_RESOURCE_NAME_NOT_FOUND);
        if (buf && cch > 0)
            buf[0] = 0;
        return 0;
    }
    if (cch <= 0 || !buf) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    return aw_w2u_term(s, (int)n, buf, cch);
}

/* CharLowerBuffW: lower-cases cchLength characters in place, with the same en-US mapping as
 * LCMapStringW (LCMAP_LOWERCASE; in-place is allowed there). Returns the number of characters
 * processed, and 0 for a NULL buffer or a zero length, which Windows also reports without an error. */
#define LCID_EN_US_ 0x0409u
#define LCMAP_LOWERCASE_ 0x00000100u
extern int WINAPI __aw_kernel32_LCMapStringW(DWORD lcid, DWORD flags, const WCHAR *src, int srclen, WCHAR *dst,
                                             int dstlen);
API(user32, DWORD, CharLowerBuffW, (WCHAR *s, DWORD len))
{
    if (!s || !len || len > 0x7fffffffu)
        return 0;
    __aw_kernel32_LCMapStringW(LCID_EN_US_, LCMAP_LOWERCASE_, s, (int)len, s, (int)len);
    return len;
}

/* CharNextW steps one UTF-16 unit, as Windows does; at the terminator it stays there */
API(user32, WCHAR *, CharNextW, (const WCHAR *s)) { return s && *s ? (WCHAR *)s + 1 : (WCHAR *)s; }
/* CharNextA steps one character of the runtime's ANSI strings, which are UTF-8: a lead byte and the
 * continuation bytes after it */
API(user32, char *, CharNextA, (const char *s))
{
    if (!s || !*s)
        return (char *)s;
    const unsigned char *p = (const unsigned char *)s + 1;
    if ((unsigned char)*s >= 0xc2)
        while ((*p & 0xc0) == 0x80 && p - (const unsigned char *)s < 4)
            p++;
    return (char *)p;
}
