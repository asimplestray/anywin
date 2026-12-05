/* UCRT scanf family: __stdio_common_vsscanf, __stdio_common_vswscanf, __stdio_common_vfscanf.
 *
 * One engine reads "units" from a source (narrow bytes, UTF-16 units or a glibc stream) and walks
 * a format of the same width. Arguments come from a Windows va_list (one 8-byte slot per
 * argument, see printf.c). Options (corecrt_stdio_config.h): 1 = secure CRT (the %s %c %[ pointers
 * are followed by a buffer size), 2 = legacy wide specifiers (in the wide functions %s %c %[ store
 * wide characters; without it they store narrow ones), 4 = legacy msvcrt compatibility.
 *
 * Conversions: d i u o x X p c s S C [ ] n e E f F g G a A %, with * (suppress), width and the
 * length modifiers hh h l ll L I I32 I64 z j t w. Integers narrower than 32 bits are stored with
 * their own width; long is 32 bits (Windows). Return value: the number of assigned items, or -1
 * (EOF) when input ended before the first conversion completed. */
#include "aw.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct aw_file {
    char *_ptr;
    int _cnt;
    char *_base;
    int _flag;
    int _file;
    int _charbuf;
    int _bufsiz;
    char *_tmpfname; /* glibc FILE* */
} aw_file;

enum { SRC_NARROW, SRC_WIDE, SRC_FILE };

struct src {
    int kind;
    const unsigned char *s;
    const WCHAR *w;
    size_t n;   /* units available in memory sources */
    size_t pos; /* units consumed */
    FILE *fp;
};

/* next unit without consuming it; -1 at the end */
static int speek(struct src *r)
{
    switch (r->kind) {
    case SRC_NARROW:
        return r->pos < r->n && r->s[r->pos] ? r->s[r->pos] : -1;
    case SRC_WIDE:
        return r->pos < r->n && r->w[r->pos] ? r->w[r->pos] : -1;
    default: {
        int c = getc(r->fp);
        if (c != EOF)
            ungetc(c, r->fp);
        return c == EOF ? -1 : c;
    }
    }
}

static void sadv(struct src *r)
{
    if (r->kind == SRC_FILE)
        (void)getc(r->fp);
    r->pos++;
}

static int is_space(int c)
{
    return c == ' ' || (c >= 9 && c <= 13);
}

static int digit_val(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

struct fmt {
    const unsigned char *n;
    const WCHAR *w;
};

static int fchar(const struct fmt *f, size_t i)
{
    return f->w ? f->w[i] : f->n[i];
}

static void *next_ptr(char **ap)
{
    void *p;
    memcpy(&p, *ap, sizeof p);
    *ap += sizeof(void *); /* one slot: 8 bytes on x64, 4 on x86 */
    return p;
}

static unsigned next_u32(char **ap)
{
    unsigned v;
    memcpy(&v, *ap, 4);
    *ap += sizeof(void *);
    return v;
}

/* Destination for %s %c %[: stores units, converting between narrow (UTF-8) and wide as needed. */
struct dest {
    void *p;
    int wide;      /* destination holds UTF-16 units */
    int src_wide;  /* units arrive as UTF-16 */
    size_t cap;    /* capacity in destination units (secure CRT), 0 = unlimited */
    size_t n;      /* units stored */
    uint32_t acc;  /* UTF-8 decode state for narrow source -> wide destination */
    int need;
    int overflow;
};

static void dput(struct dest *d, unsigned u)
{
    unsigned buf[4];
    int k = 0;
    if (!d->p)
        return;
    if (d->wide == d->src_wide) {
        buf[k++] = u;
    } else if (d->wide) { /* narrow source: decode UTF-8 */
        if (d->need) {
            if ((u & 0xc0) == 0x80) {
                d->acc = (d->acc << 6) | (u & 0x3f);
                if (--d->need)
                    return;
                uint32_t c = d->acc;
                if (c >= 0x10000) {
                    c -= 0x10000;
                    buf[k++] = 0xd800 | (c >> 10);
                    buf[k++] = 0xdc00 | (c & 0x3ff);
                } else {
                    buf[k++] = c;
                }
            } else {
                d->need = 0;
                buf[k++] = d->acc & 0xff;
                buf[k++] = u;
            }
        } else if (u >= 0xc2 && u < 0xf8) {
            d->need = u >= 0xf0 ? 3 : u >= 0xe0 ? 2 : 1;
            d->acc = u & (0x3f >> d->need);
            return;
        } else {
            buf[k++] = u;
        }
    } else { /* wide source: encode UTF-8 */
        WCHAR wc = (WCHAR)u;
        char tmp[4];
        int m = aw_w2u_buf(&wc, 1, tmp, 4);
        for (int i = 0; i < m && i < 4; i++)
            buf[k++] = (unsigned char)tmp[i];
    }
    for (int i = 0; i < k; i++) {
        if (d->cap && d->n >= d->cap) {
            d->overflow = 1;
            return;
        }
        if (d->wide)
            ((WCHAR *)d->p)[d->n++] = (WCHAR)buf[i];
        else
            ((char *)d->p)[d->n++] = (char)buf[i];
    }
}

static void dterm(struct dest *d)
{
    if (!d->p)
        return;
    if (d->cap && d->n >= d->cap) {
        d->overflow = 1;
        return;
    }
    if (d->wide)
        ((WCHAR *)d->p)[d->n] = 0;
    else
        ((char *)d->p)[d->n] = 0;
}

static void store_int(void *p, int bits, uint64_t v)
{
    switch (bits) {
    case 8: *(uint8_t *)p = (uint8_t)v; break;
    case 16: *(uint16_t *)p = (uint16_t)v; break;
    case 64: *(uint64_t *)p = v; break;
    default: *(uint32_t *)p = (uint32_t)v; break;
    }
}

static int scan(struct src *r, const struct fmt *f, int fwide, uint64_t options, char *ap)
{
    int assigned = 0, converted = 0, input_fail = 0;
    int secure = (options & 1) != 0;
    int default_wide = fwide && (options & 2);

    for (size_t i = 0;;) {
        int fc = fchar(f, i);
        if (!fc)
            break;
        if (is_space(fc)) {
            while (is_space(fchar(f, i)))
                i++;
            for (int c = speek(r); c >= 0 && is_space(c); c = speek(r))
                sadv(r);
            continue;
        }
        if (fc != '%') {
            int c = speek(r);
            if (c < 0) {
                input_fail = 1;
                break;
            }
            if (c != fc)
                break;
            sadv(r);
            i++;
            continue;
        }
        i++;
        if (fchar(f, i) == '%') {
            for (int c = speek(r); c >= 0 && is_space(c); c = speek(r))
                sadv(r);
            int c = speek(r);
            if (c < 0) {
                input_fail = 1;
                break;
            }
            if (c != '%')
                break;
            sadv(r);
            i++;
            continue;
        }

        int suppress = 0, width = 0, bits = 32, lmod = 0; /* lmod: 'l' wide, 'h' narrow */
        if (fchar(f, i) == '*') {
            suppress = 1;
            i++;
        }
        while (fchar(f, i) >= '0' && fchar(f, i) <= '9') {
            if (width < 100000000)
                width = width * 10 + (fchar(f, i) - '0');
            i++;
        }
        int lm_L = 0;
        for (;;) {
            int c = fchar(f, i), c1 = c ? fchar(f, i + 1) : 0;
            if (c == 'h' && c1 == 'h') { bits = 8; i += 2; }
            else if (c == 'h') { bits = 16; lmod = 'h'; i++; }
            else if (c == 'l' && c1 == 'l') { bits = 64; i += 2; }
            else if (c == 'l') { lmod = 'l'; i++; }
            else if (c == 'L') { bits = 64; lm_L = 1; i++; }
            else if (c == 'w') { lmod = 'l'; i++; }
            else if (c == 'z' || c == 'j' || c == 't') { bits = 64; i++; }
            else if (c == 'I') {
                if (c1 == '6' && fchar(f, i + 2) == '4') { bits = 64; i += 3; }
                else if (c1 == '3' && fchar(f, i + 2) == '2') { bits = 32; i += 3; }
                else { bits = 64; i++; }
            } else
                break;
        }
        int conv = fchar(f, i);
        if (!conv)
            break;
        i++;

        int wide_dest = lmod == 'l' ? 1 : lmod == 'h' ? 0 : default_wide;
        if (conv == 'S' || conv == 'C') {
            wide_dest = lmod == 'l' ? 1 : lmod == 'h' ? 0 : !default_wide;
            conv = conv == 'S' ? 's' : 'c';
        }

        if (conv == 'n') {
            if (!suppress) {
                void *p = next_ptr(&ap);
                if (p)
                    store_int(p, bits, (uint64_t)r->pos);
            }
            continue;
        }

        if (conv != 'c' && conv != '[') {
            for (int c = speek(r); c >= 0 && is_space(c); c = speek(r))
                sadv(r);
        }
        if (speek(r) < 0) {
            input_fail = 1;
            break;
        }
        int w = width > 0 ? width : 0x7fffffff;

        switch (conv) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
            int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : conv == 'i' ? 0 : 10;
            int neg = 0, nd = 0;
            uint64_t v = 0;
            int c = speek(r);
            if ((c == '-' || c == '+') && conv != 'p' && w > 0) {
                neg = c == '-';
                sadv(r);
                w--;
            }
            if ((base == 0 || base == 16) && speek(r) == '0' && w > 0) {
                sadv(r);
                w--;
                nd = 1;
                c = speek(r);
                if ((c == 'x' || c == 'X') && w > 1 && (base == 16 || base == 0)) {
                    sadv(r);
                    w--;
                    nd = 0;
                    base = 16;
                } else if (base == 0) {
                    base = 8;
                }
            }
            if (base == 0)
                base = 10;
            while (w > 0) {
                int d = digit_val(speek(r));
                if (d < 0 || d >= base)
                    break;
                v = v * (unsigned)base + (unsigned)d;
                sadv(r);
                w--;
                nd++;
            }
            if (!nd)
                goto done;
            if (neg)
                v = 0 - v;
            if (!suppress) {
                void *p = next_ptr(&ap);
                store_int(p, conv == 'p' ? 64 : bits, v);
                assigned++;
            }
            converted++;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            char tmp[512];
            int n = 0, digits = 0;
            int c = speek(r);
            if ((c == '-' || c == '+') && w > 0) {
                tmp[n++] = (char)c;
                sadv(r);
                w--;
            }
            c = speek(r);
            if (c == 'i' || c == 'I' || c == 'n' || c == 'N') {
                const char *word = (c | 32) == 'i' ? "infinity" : "nan";
                int need = (c | 32) == 'i' ? 3 : 3, matched = 0;
                while (word[matched] && w > 0 && speek(r) >= 0 && (speek(r) | 32) == word[matched]) {
                    tmp[n++] = (char)speek(r);
                    sadv(r);
                    w--;
                    matched++;
                }
                if (matched < need)
                    goto done;
            } else {
                int hex = 0, dot = 0;
                if (c == '0' && w > 1) {
                    tmp[n++] = '0';
                    sadv(r);
                    w--;
                    digits = 1;
                    c = speek(r);
                    if ((c == 'x' || c == 'X') && w > 1) {
                        tmp[n++] = 'x';
                        sadv(r);
                        w--;
                        hex = 1;
                        digits = 0;
                    }
                }
                while (w > 0 && n < 480) {
                    c = speek(r);
                    if (c < 0)
                        break;
                    if (hex ? digit_val(c) >= 0 : (c >= '0' && c <= '9'))
                        digits++;
                    else if (c == '.' && !dot)
                        dot = 1;
                    else
                        break;
                    tmp[n++] = (char)c;
                    sadv(r);
                    w--;
                }
                if (!digits)
                    goto done;
                c = speek(r);
                if (w > 0 && (hex ? (c == 'p' || c == 'P') : (c == 'e' || c == 'E'))) {
                    int mark = n;
                    tmp[n++] = (char)c;
                    sadv(r);
                    w--;
                    c = speek(r);
                    if (w > 0 && (c == '-' || c == '+')) {
                        tmp[n++] = (char)c;
                        sadv(r);
                        w--;
                    }
                    int ed = 0;
                    while (w > 0 && n < 505 && speek(r) >= '0' && speek(r) <= '9') {
                        tmp[n++] = (char)speek(r);
                        sadv(r);
                        w--;
                        ed++;
                    }
                    if (!ed)
                        n = mark; /* a dangling exponent is not part of the number */
                }
            }
            tmp[n] = 0;
            double d = strtod(tmp, NULL);
            if (!suppress) {
                void *p = next_ptr(&ap);
                if (lmod == 'l' || lm_L)
                    *(double *)p = d;
                else
                    *(float *)p = (float)d;
                assigned++;
            }
            converted++;
            break;
        }
        case 's': case 'c': case '[': {
            int set_lo = 0, set_hi = 0, neg = 0;
            if (conv == '[') {
                if (fchar(f, i) == '^') {
                    neg = 1;
                    i++;
                }
                set_lo = (int)i;
                if (fchar(f, i) == ']')
                    i++;
                while (fchar(f, i) && fchar(f, i) != ']')
                    i++;
                set_hi = (int)i;
                if (fchar(f, i) == ']')
                    i++;
            }
            struct dest d = {0};
            d.wide = wide_dest;
            d.src_wide = r->kind == SRC_WIDE;
            if (!suppress) {
                d.p = next_ptr(&ap);
                if (secure)
                    d.cap = next_u32(&ap);
            }
            if (conv == 'c' && width == 0)
                w = 1;
            long got = 0;
            while (w > 0) {
                int c = speek(r);
                if (c < 0)
                    break;
                if (conv == 's' && is_space(c))
                    break;
                if (conv == '[') {
                    int in = 0;
                    for (int j = set_lo; j < set_hi && !in; j++) {
                        int a = fchar(f, (size_t)j);
                        if (j + 2 < set_hi && fchar(f, (size_t)j + 1) == '-') {
                            int b = fchar(f, (size_t)j + 2);
                            if (c >= a && c <= b)
                                in = 1;
                            j += 2;
                        } else if (c == a) {
                            in = 1;
                        }
                    }
                    if (in == neg)
                        break;
                }
                dput(&d, (unsigned)c);
                sadv(r);
                w--;
                got++;
            }
            if (conv == 'c') {
                if (got < (width > 0 ? width : 1)) {
                    if (!got)
                        input_fail = 1;
                    goto done;
                }
            } else if (!got) {
                goto done;
            } else {
                dterm(&d);
            }
            if (d.overflow) {
                if (d.p && d.cap) { /* buffer[0] = 0, in the destination's unit */
                    if (d.wide)
                        *(WCHAR *)d.p = 0;
                    else
                        *(char *)d.p = 0;
                }
                goto done;
            }
            if (!suppress)
                assigned++;
            converted++;
            break;
        }
        default:
            goto done;
        }
    }
done:
    if (input_fail && !converted)
        return -1;
    return assigned;
}

API(msvcrt, int, __stdio_common_vsscanf, (uint64_t options, const char *buf, size_t count, const char *fmt,
                                          void *locale, char *ap))
{
    (void)locale;
    if (!buf || !fmt) {
        errno = EINVAL;
        return -1;
    }
    struct src r = {.kind = SRC_NARROW, .s = (const unsigned char *)buf, .n = count};
    struct fmt f = {.n = (const unsigned char *)fmt};
    return scan(&r, &f, 0, options, ap);
}

API(msvcrt, int, __stdio_common_vswscanf, (uint64_t options, const WCHAR *buf, size_t count, const WCHAR *fmt,
                                           void *locale, char *ap))
{
    (void)locale;
    if (!buf || !fmt) {
        errno = EINVAL;
        return -1;
    }
    struct src r = {.kind = SRC_WIDE, .w = buf, .n = count};
    struct fmt f = {.w = fmt};
    return scan(&r, &f, 1, options, ap);
}

API(msvcrt, int, __stdio_common_vfscanf, (uint64_t options, aw_file *file, const char *fmt, void *locale, char *ap))
{
    (void)locale;
    FILE *g = file ? (FILE *)file->_tmpfname : NULL;
    if (!g || !fmt) {
        errno = EINVAL;
        return -1;
    }
    struct src r = {.kind = SRC_FILE, .fp = g};
    struct fmt f = {.n = (const unsigned char *)fmt};
    flockfile(g);
    int rc = scan(&r, &f, 0, options, ap);
    funlockfile(g);
    return rc;
}

/* ---- msvcr110 entry points ------------------------------------------------------------------- */

static size_t wunits(const WCHAR *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* sscanf_s(buffer, format, ...) and _sscanf_s_l: the secure narrow scan (%s %c %[ take a size). */
APIV(msvcrt, int, sscanf_s, (const char *buf, const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vsscanf(1, buf, buf ? strlen(buf) : 0, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

APIV(msvcrt, int, _sscanf_s_l, (const char *buf, const char *fmt, void *locale, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, locale);
    int r = __aw_msvcrt___stdio_common_vsscanf(1, buf, buf ? strlen(buf) : 0, fmt, locale, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

/* swscanf / swscanf_s: legacy wide specifiers (%s stores wide characters, %S narrow ones). */
APIV(msvcrt, int, swscanf, (const WCHAR *buf, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vswscanf(2, buf, buf ? wunits(buf) : 0, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

APIV(msvcrt, int, swscanf_s, (const WCHAR *buf, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vswscanf(3, buf, buf ? wunits(buf) : 0, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}

/* fscanf(stream, format, ...): the narrow scan of a runtime stream */
APIV(msvcrt, int, fscanf, (aw_file *f, const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    int r = __aw_msvcrt___stdio_common_vfscanf(0, f, fmt, NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    return r;
}
