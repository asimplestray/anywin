/* UCRT wide-character integer conversions (_itow_s, _ltow_s, _i64tow_s, _ui64tow_s, _ultow_s) and the
 * wide strerror (_wcserror), namespace msvcrt. Wide characters are UTF-16 (WCHAR).
 *
 * The secure conversions follow _itoa_s (msvcrt_crtint.c): the sign is written only for radix 10, the
 * other radices show the two's-complement pattern of the argument's own width (32 bits for int and long,
 * 64 for the _i64 forms). Invalid parameters give EINVAL and an empty buffer, a buffer that is too small
 * gives ERANGE and an empty buffer. */
#include "aw.h"
#include <errno.h>
#include <string.h>

extern char *AWCDECL __aw_msvcrt_strerror(int err);

/* writes the digits of magnitude u, preceded by '-' when neg, into buf */
static int wconv(uint64_t u, int neg, WCHAR *buf, size_t size, int radix)
{
    if (!buf || size == 0) {
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    if (radix < 2 || radix > 36) {
        buf[0] = 0;
        errno = EINVAL;
        aw_invalid_parameter_soft();
        return EINVAL;
    }
    WCHAR tmp[66];
    size_t n = 0;
    do {
        unsigned d = (unsigned)(u % (unsigned)radix);
        tmp[n++] = (WCHAR)(d < 10 ? '0' + d : 'a' + d - 10);
        u /= (unsigned)radix;
    } while (u);
    if (neg)
        tmp[n++] = '-';
    if (n >= size) {
        buf[0] = 0;
        errno = ERANGE;
        aw_invalid_parameter_soft();
        return ERANGE;
    }
    for (size_t i = 0; i < n; i++)
        buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
    return 0;
}

API(msvcrt, int, _itow_s, (int value, WCHAR *buf, size_t size, int radix))
{
    int neg = radix == 10 && value < 0;
    uint32_t mag = neg ? 0u - (uint32_t)value : (uint32_t)value;
    return wconv(mag, neg, buf, size, radix);
}

/* long is 32 bits in the Windows ABI, on both architectures */
API(msvcrt, int, _ltow_s, (int32_t value, WCHAR *buf, size_t size, int radix))
{
    int neg = radix == 10 && value < 0;
    uint32_t mag = neg ? 0u - (uint32_t)value : (uint32_t)value;
    return wconv(mag, neg, buf, size, radix);
}

API(msvcrt, int, _i64tow_s, (int64_t value, WCHAR *buf, size_t size, int radix))
{
    int neg = radix == 10 && value < 0;
    uint64_t mag = neg ? 0ull - (uint64_t)value : (uint64_t)value;
    return wconv(mag, neg, buf, size, radix);
}

API(msvcrt, int, _ui64tow_s, (uint64_t value, WCHAR *buf, size_t size, int radix))
{
    return wconv(value, 0, buf, size, radix);
}

API(msvcrt, int, _ultow_s, (uint32_t value, WCHAR *buf, size_t size, int radix))
{
    return wconv(value, 0, buf, size, radix);
}

/* _wcserror: the message of errnum as a wide string in a per-thread buffer, the wide form of strerror */
API(msvcrt, WCHAR *, _wcserror, (int errnum))
{
    static __thread WCHAR msg[256];
    const char *m = errnum < 0 ? "Unknown error" : __aw_msvcrt_strerror(errnum);
    if (!m || !strncmp(m, "Unknown error", 13))
        m = "Unknown error";
    WCHAR *w = aw_u2w(m, -1);
    size_t n = 0;
    if (w) {
        while (w[n] && n < sizeof msg / sizeof msg[0] - 1) {
            msg[n] = w[n];
            n++;
        }
        free(w);
    }
    msg[n] = 0;
    return msg;
}
