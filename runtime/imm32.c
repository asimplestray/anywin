/* anywin IMM32 (S-IMM): no input method is installed, so the IME entry points report the
 * documented "no IME" results.  ImmGetContext yields NULL, which makes callers skip composition
 * handling and fall back to WM_CHAR text input. */
#include "user32_int.h"

#define AW_IMM_ERROR_NODATA (-1)

API(imm32, HANDLE, ImmGetContext, (HWND hwnd))
{
    (void)hwnd;
    return NULL;
}

API(imm32, BOOL, ImmReleaseContext, (HWND hwnd, HANDLE himc))
{
    (void)hwnd;
    (void)himc;
    return TRUE;
}

API(imm32, LONG, ImmGetCompositionStringW, (HANDLE himc, DWORD index, void *buf, DWORD len))
{
    (void)himc;
    (void)index;
    (void)buf;
    (void)len;
    return AW_IMM_ERROR_NODATA; /* no composition string */
}

API(imm32, BOOL, ImmSetCompositionFontA, (HANDLE himc, LOGFONTA *lf))
{
    (void)himc;
    (void)lf;
    return FALSE;
}

/* No input context exists, so there is no composition font to report. */
API(imm32, BOOL, ImmGetCompositionFontW, (HANDLE himc, LOGFONTW *lf))
{
    (void)himc;
    (void)lf;
    return FALSE;
}

API(imm32, BOOL, ImmGetCompositionFontA, (HANDLE himc, LOGFONTA *lf))
{
    (void)himc;
    (void)lf;
    return FALSE;
}

API(imm32, BOOL, ImmSetCompositionWindow, (HANDLE himc, void *cf))
{
    (void)himc;
    (void)cf;
    return FALSE;
}

/* There is no input method to associate with the window, so the association state is already the
 * one the caller asks for; the call still validates the window like Windows does. */
API(imm32, BOOL, ImmAssociateContextEx, (HWND hwnd, HANDLE himc, DWORD flags))
{
    (void)himc;
    (void)flags;
    if (!aw_hwnd_valid(hwnd)) {
        aw_set_last_error(1400); /* ERROR_INVALID_WINDOW_HANDLE */
        return FALSE;
    }
    return TRUE;
}

/* No input context exists (ImmGetContext returns NULL), so there is no conversion status. */
API(imm32, BOOL, ImmGetConversionStatus, (HANDLE himc, DWORD *conversion, DWORD *sentence))
{
    (void)himc;
    if (conversion)
        *conversion = 0;
    if (sentence)
        *sentence = 0;
    aw_set_last_error(6); /* ERROR_INVALID_HANDLE */
    return FALSE;
}
