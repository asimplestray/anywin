/* kernel32 GetStringTypeExW: the locale-taking form of GetStringTypeW (k32_locale.c). The runtime has
 * one locale, so the LCID is not used and the call is forwarded unchanged. */
#include "aw.h"

BOOL WINAPI __aw_kernel32_GetStringTypeW(DWORD type, const WCHAR *src, int cch, WORD *out);

API(kernel32, BOOL, GetStringTypeExW, (DWORD locale, DWORD type, const WCHAR *src, int cch, WORD *out))
{
    (void)locale;
    return __aw_kernel32_GetStringTypeW(type, src, cch, out);
}
