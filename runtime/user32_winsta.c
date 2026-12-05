/* user32: window station and desktop objects, registered clipboard format names, wsprintfA.
 * There is one window station ("WinSta0") and one desktop ("Default"); their handles are fixed
 * pseudo handles, valid for the query functions only. */
#include "aw.h"
#include "k32.h"

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define UOI_FLAGS 1
#define UOI_NAME 2
#define UOI_TYPE 3
#define UOI_USER_SID 4
#define WSF_VISIBLE 1
#define WINSTA_HANDLE ((HANDLE)(uintptr_t)0x54)
#define DESKTOP_HANDLE ((HANDLE)(uintptr_t)0x58)

const char *aw_clip_registered_name(UINT id);                       /* user32_clip.c */
int AWCDECL __aw_msvcrt_vsnprintf(char *buf, size_t cap, const char *fmt, char *ap);
int AWCDECL __aw_msvcrt___stdio_common_vswprintf(uint64_t options, WCHAR *buf, size_t count, const WCHAR *fmt,
                                               void *locale, char *ap);

API(user32, HANDLE, GetProcessWindowStation, (void)) { return WINSTA_HANDLE; }
API(user32, HANDLE, GetThreadDesktop, (DWORD tid))
{
    (void)tid;
    return DESKTOP_HANDLE;
}

/* USEROBJECTFLAGS is {BOOL fInherit, BOOL fReserved, DWORD dwFlags} */
API(user32, BOOL, GetUserObjectInformationW, (HANDLE h, int index, void *info, DWORD len, DWORD *needed))
{
    const char *name = h == WINSTA_HANDLE ? "WinSta0" : h == DESKTOP_HANDLE ? "Default" : NULL;
    if (!name) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    uint8_t tmp[64];
    DWORD size;
    switch (index) {
    case UOI_FLAGS:
        memset(tmp, 0, 12);
        *(DWORD *)(tmp + 8) = h == WINSTA_HANDLE ? WSF_VISIBLE : 0;
        size = 12;
        break;
    case UOI_NAME:
    case UOI_TYPE: {
        const char *s = index == UOI_NAME ? name : (h == WINSTA_HANDLE ? "WindowStation" : "Desktop");
        size = 0;
        do
            ((WCHAR *)tmp)[size / 2] = (WCHAR)(unsigned char)*s, size += 2;
        while (*s++);
        break;
    }
    default: /* UOI_USER_SID and the rest: no SID to give */
        aw_set_last_error(index == UOI_USER_SID ? 0 : ERR_INVALID_PARAMETER);
        if (needed)
            *needed = 0;
        return index == UOI_USER_SID ? TRUE : FALSE;
    }
    if (needed)
        *needed = size;
    if (!info || len < size) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(info, tmp, size);
    return TRUE;
}

/* only formats from RegisterClipboardFormat have names: the predefined CF_* ones give 0 */
API(user32, int, GetClipboardFormatNameA, (UINT fmt, char *buf, int cch))
{
    const char *n = aw_clip_registered_name(fmt);
    if (!n || !buf || cch <= 0) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    snprintf(buf, (size_t)cch, "%s", n);
    return (int)strlen(buf);
}

/* wsprintfA formats into a buffer of at most 1024 bytes; it shares printf's conversions here */
APIV(user32, int, wsprintfA, (char *out, const char *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    char tmp[1024];
    int n = __aw_msvcrt_vsnprintf(tmp, sizeof tmp, fmt, (char *)ap);
    __builtin_ms_va_end(ap);
    if (n < 0)
        n = 0;
    if (n > 1023)
        n = 1023;
    memcpy(out, tmp, (size_t)n);
    out[n] = 0;
    return n;
}

/* wsprintfW: the same 1024-character limit as wsprintfA, formatted by the same engine with the
 * wide conversions (%s is a wide string). */
APIV(user32, int, wsprintfW, (WCHAR *out, const WCHAR *fmt, ...))
{
    __builtin_ms_va_list ap;
    __builtin_ms_va_start(ap, fmt);
    WCHAR tmp[1024];
    int n = __aw_msvcrt___stdio_common_vswprintf(2 | 4 /* STANDARD_SNPRINTF | LEGACY_WIDE: %s is wide */, tmp, 1024, fmt,
                                                 NULL, (char *)ap);
    __builtin_ms_va_end(ap);
    if (n < 0)
        n = 0;
    if (n > 1023)
        n = 1023;
    memcpy(out, tmp, ((size_t)n + 1) * sizeof(WCHAR));
    return n;
}

/* ANSI form of the window-station query: the names are the same, converted. */
static void wtoa(char *dst, DWORD cap, const WCHAR *src)
{
    DWORD i = 0;
    for (; src[i] && i + 1 < cap; i++)
        dst[i] = src[i] < 0x80 ? (char)src[i] : '?';
    dst[i] = 0;
}

API(user32, BOOL, GetUserObjectInformationA, (HANDLE h, int index, void *info, DWORD len, DWORD *needed))
{
    uint8_t wbuf[512];
    DWORD wlen = 0;
    if (!__aw_user32_GetUserObjectInformationW(h, index, wbuf, sizeof wbuf, &wlen))
        return FALSE;
    DWORD need = index == UOI_FLAGS ? wlen : (DWORD)(aw_wcslen((const WCHAR *)wbuf) + 1);
    if (needed)
        *needed = need;
    if (!info || len < need) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    if (index == UOI_FLAGS) { /* USEROBJECTFLAGS carries no strings */
        memcpy(info, wbuf, need);
        return TRUE;
    }
    wtoa(info, len, (const WCHAR *)wbuf);
    return TRUE;
}
