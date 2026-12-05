/* user32 core - system metrics, system colours, DPI (fixed at 96) (S5). */
#include "user32_int.h"
#include <pthread.h>
#include <unistd.h>

#define AW_RGBC(r, g, b) AW_RGB(r, g, b)

static const COLORREF g_syscolors[31] = {
    AW_RGBC(200, 200, 200), /* 0 SCROLLBAR */
    AW_RGBC(0, 0, 0),       /* 1 DESKTOP */
    AW_RGBC(0, 120, 215),   /* 2 ACTIVECAPTION */
    AW_RGBC(153, 153, 153), /* 3 INACTIVECAPTION */
    AW_RGBC(240, 240, 240), /* 4 MENU */
    AW_RGBC(255, 255, 255), /* 5 WINDOW */
    AW_RGBC(100, 100, 100), /* 6 WINDOWFRAME */
    AW_RGBC(0, 0, 0),       /* 7 MENUTEXT */
    AW_RGBC(0, 0, 0),       /* 8 WINDOWTEXT */
    AW_RGBC(255, 255, 255), /* 9 CAPTIONTEXT */
    AW_RGBC(180, 180, 180), /* 10 ACTIVEBORDER */
    AW_RGBC(244, 247, 252), /* 11 INACTIVEBORDER */
    AW_RGBC(171, 171, 171), /* 12 APPWORKSPACE */
    AW_RGBC(0, 120, 215),   /* 13 HIGHLIGHT */
    AW_RGBC(255, 255, 255), /* 14 HIGHLIGHTTEXT */
    AW_RGBC(240, 240, 240), /* 15 BTNFACE */
    AW_RGBC(160, 160, 160), /* 16 BTNSHADOW */
    AW_RGBC(109, 109, 109), /* 17 GRAYTEXT */
    AW_RGBC(0, 0, 0),       /* 18 BTNTEXT */
    AW_RGBC(0, 0, 0),       /* 19 INACTIVECAPTIONTEXT */
    AW_RGBC(255, 255, 255), /* 20 BTNHIGHLIGHT */
    AW_RGBC(105, 105, 105), /* 21 3DDKSHADOW */
    AW_RGBC(227, 227, 227), /* 22 3DLIGHT */
    AW_RGBC(0, 0, 0),       /* 23 INFOTEXT */
    AW_RGBC(255, 255, 225), /* 24 INFOBK */
    AW_RGBC(0, 0, 0),       /* 25 unused */
    AW_RGBC(0, 102, 204),   /* 26 HOTLIGHT */
    AW_RGBC(185, 209, 234), /* 27 GRADIENTACTIVECAPTION */
    AW_RGBC(215, 228, 242), /* 28 GRADIENTINACTIVECAPTION */
    AW_RGBC(0, 120, 215),   /* 29 MENUHILIGHT */
    AW_RGBC(240, 240, 240), /* 30 MENUBAR */
};

COLORREF aw_syscolor(int idx)
{
    if (idx < 0 || idx > 30)
        return 0;
    return g_syscolors[idx];
}

API(user32, COLORREF, GetSysColor, (int idx)) { return aw_syscolor(idx); }

static HBRUSH g_sysbrush[31];
API(user32, HBRUSH, GetSysColorBrush, (int idx))
{
    if (idx < 0 || idx > 30)
        return NULL;
    if (!g_sysbrush[idx])
        g_sysbrush[idx] = __aw_gdi32_CreateSolidBrush(aw_syscolor(idx));
    return g_sysbrush[idx];
}

int aw_system_metric(int idx)
{
    int sw = 1024, sh = 768;
    if (aw_display)
        plat_screen_size(&sw, &sh);
    switch (idx) {
    case SM_CXSCREEN: return sw;
    case SM_CYSCREEN: return sh;
    case SM_CXVSCROLL: return 17;
    case SM_CYHSCROLL: return 17;
    case SM_CYCAPTION: return 23;
    case SM_CXBORDER: return 1;
    case SM_CYBORDER: return 1;
    case SM_CXDLGFRAME: return 4;
    case SM_CYDLGFRAME: return 4;
    case SM_CYVTHUMB: return 17;
    case SM_CXHTHUMB: return 17;
    case SM_CXICON: return 32;
    case SM_CYICON: return 32;
    case SM_CXCURSOR: return 32;
    case SM_CYCURSOR: return 32;
    case SM_CYMENU: return 20;
    case SM_CXFULLSCREEN: return sw;
    case SM_CYFULLSCREEN: return sh - 23 - 20;
    case SM_MOUSEPRESENT: return 1;
    case SM_CYVSCROLL: return 17;
    case SM_CXHSCROLL: return 17;
    case SM_CXMIN: return 112;
    case SM_CYMIN: return 27;
    case SM_CXSIZE: return 18;
    case SM_CYSIZE: return 18;
    case SM_CXFRAME: return 4;
    case SM_CYFRAME: return 4;
    case SM_CXMINTRACK: return 112;
    case SM_CYMINTRACK: return 27;
    case SM_CXDOUBLECLK: return 4;
    case SM_CYDOUBLECLK: return 4;
    case SM_CXICONSPACING: return 75;
    case SM_CYICONSPACING: return 75;
    case SM_CMOUSEBUTTONS: return 3;
    case SM_CXEDGE: return 2;
    case SM_CYEDGE: return 2;
    case SM_CXMINSPACING: return 160;
    case SM_CYMINSPACING: return 24;
    case SM_CXSMICON: return 16;
    case SM_CYSMICON: return 16;
    case SM_CYSMCAPTION: return 15;
    case SM_CXSMSIZE: return 15;
    case SM_CYSMSIZE: return 15;
    case SM_CXMENUSIZE: return 18;
    case SM_CYMENUSIZE: return 18;
    case SM_CXMINIMIZED: return 160;
    case SM_CYMINIMIZED: return 24;
    case SM_CXMAXIMIZED: return sw;
    case SM_CYMAXIMIZED: return sh - 40;
    case SM_CXDRAG: return 4;
    case SM_CYDRAG: return 4;
    case SM_CXMENUCHECK: return 13;
    case SM_CYMENUCHECK: return 13;
    case SM_MOUSEWHEELPRESENT: return 1;
    case SM_CXVIRTUALSCREEN: return sw;
    case SM_CYVIRTUALSCREEN: return sh;
    case SM_CMONITORS: return 1;
    case SM_SAMEDISPLAYFORMAT: return 1;
    case SM_CXFOCUSBORDER: return 1;
    case SM_CYFOCUSBORDER: return 1;
    case SM_CARETBLINKINGENABLED: return 1;
    default: return 0;
    }
}

API(user32, int, GetSystemMetrics, (int idx)) { return aw_system_metric(idx); }
API(user32, int, GetSystemMetricsForDpi, (int idx, UINT dpi))
{
    (void)dpi;
    return aw_system_metric(idx);
}

API(user32, UINT, GetDpiForWindow, (HWND h)) { (void)h; return 96; }
API(user32, UINT, GetDpiForSystem, (void)) { return 96; }
API(user32, BOOL, SetProcessDPIAware, (void)) { return TRUE; }
API(user32, BOOL, IsProcessDPIAware, (void)) { return TRUE; }

/* DPI awareness contexts are the pseudo-handles -1 .. -5; the runtime always reports
 * per-monitor-v2 (the most capable) and remembers the last process/thread request. */
API(user32, BOOL, SetProcessDpiAwarenessContext, (HANDLE ctx))
{
    intptr_t v = (intptr_t)ctx;
    if (v < -5 || v > -1)
        return FALSE;
    return TRUE;
}
API(user32, HANDLE, GetThreadDpiAwarenessContext, (void)) { return (HANDLE)(intptr_t)-4; }
API(user32, HANDLE, SetThreadDpiAwarenessContext, (HANDLE ctx))
{
    (void)ctx;
    return (HANDLE)(intptr_t)-4;
}
API(user32, int, GetAwarenessFromDpiAwarenessContext, (HANDLE ctx))
{
    intptr_t v = (intptr_t)ctx;
    return v == -1 ? 0 : v == -2 ? 1 : v == -3 ? 1 : 2; /* unaware / system / per-monitor / per-monitor-v2 */
}
API(user32, BOOL, AreDpiAwarenessContextsEqual, (HANDLE a, HANDLE b)) { return a == b; }
API(user32, BOOL, EnableNonClientDpiScaling, (HWND hwnd)) { (void)hwnd; return TRUE; }

/* message filters exist per window on Windows; accepting every call is enough without UIPI */
API(user32, BOOL, ChangeWindowMessageFilter, (UINT msg, DWORD flag))
{
    (void)msg;
    (void)flag;
    return TRUE;
}
API(user32, BOOL, ChangeWindowMessageFilterEx, (HWND hwnd, UINT msg, DWORD action, void *info))
{
    if (info)
        *(DWORD *)info = 0; /* CHANGEFILTERSTRUCT.cbSize/ExtStatus */
    (void)hwnd;
    (void)msg;
    (void)action;
    return TRUE;
}

/* shcore: the system-DPI APIs that later Windows moved to user32 */
API(shcore, HRESULT, SetProcessDpiAwareness, (int value))
{
    return value >= 0 && value <= 2 ? 0 : (HRESULT)0x80070057;
}
API(shcore, HRESULT, GetProcessDpiAwareness, (HANDLE proc, int *value))
{
    (void)proc;
    if (!value)
        return (HRESULT)0x80070057;
    *value = 2; /* PROCESS_PER_MONITOR_DPI_AWARE */
    return 0;
}
API(shcore, HRESULT, GetDpiForMonitor, (HMONITOR mon, int type, UINT *x, UINT *y))
{
    (void)mon;
    (void)type;
    if (!x || !y)
        return (HRESULT)0x80070057;
    *x = *y = 96;
    return 0;
}

/* dwmapi: composition is always on, there is no DWM to configure */
API(dwmapi, HRESULT, DwmIsCompositionEnabled, (BOOL *enabled))
{
    if (!enabled)
        return (HRESULT)0x80070057;
    *enabled = TRUE;
    return 0;
}
API(dwmapi, HRESULT, DwmFlush, (void)) { return 0; }
API(dwmapi, HRESULT, DwmEnableBlurBehindWindow, (HWND hwnd, const void *bb))
{
    (void)hwnd;
    (void)bb;
    return 0;
}
API(dwmapi, HRESULT, DwmExtendFrameIntoClientArea, (HWND hwnd, const void *margins))
{
    (void)hwnd;
    (void)margins;
    return 0;
}
API(dwmapi, HRESULT, DwmSetWindowAttribute, (HWND hwnd, DWORD attr, const void *value, DWORD size))
{
    (void)hwnd;
    (void)attr;
    (void)value;
    (void)size;
    return 0;
}
API(dwmapi, HRESULT, DwmGetWindowAttribute, (HWND hwnd, DWORD attr, void *value, DWORD size))
{
    (void)hwnd;
    (void)attr;
    if (value && size)
        memset(value, 0, size);
    return 0;
}
API(dwmapi, HRESULT, DwmGetColorizationColor, (DWORD *color, BOOL *opaque))
{
    if (color)
        *color = 0xC4000000u; /* ARGB, opaque black-blue */
    if (opaque)
        *opaque = TRUE;
    return 0;
}

/* ---- SystemParametersInfo ----------------------------------------------- */
/* LOGFONTW, x64 layout */
typedef struct {
    LONG lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
    BYTE lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
    WCHAR lfFaceName[32];
} LOGFONT_W;

/* NONCLIENTMETRICSW, x64 layout */
typedef struct {
    UINT cbSize;
    int iBorderWidth, iScrollWidth, iScrollHeight, iCaptionWidth, iCaptionHeight;
    LOGFONT_W lfCaptionFont;
    int iSmCaptionWidth, iSmCaptionHeight;
    LOGFONT_W lfSmCaptionFont;
    int iMenuWidth, iMenuHeight;
    LOGFONT_W lfMenuFont, lfStatusFont, lfMessageFont;
    int iPaddedBorderWidth;
} NONCLIENTMETRICS_W;

/* ICONMETRICSW, x64 layout */
typedef struct {
    UINT cbSize;
    int iHorzSpacing, iVertSpacing, iTitleWrap;
    LOGFONT_W lfFont;
} ICONMETRICS_W;

static void default_font(LOGFONT_W *f, LONG height)
{
    memset(f, 0, sizeof *f);
    f->lfHeight = height;
    f->lfWeight = 400;
    f->lfCharSet = 1; /* DEFAULT_CHARSET */
    f->lfQuality = 5; /* CLEARTYPE_QUALITY */
    const char *face = "Segoe UI"; /* font.c maps this name to the sans family */
    for (size_t i = 0; face[i]; i++)
        f->lfFaceName[i] = (WCHAR)(unsigned char)face[i];
}

API(user32, BOOL, SystemParametersInfoW, (UINT action, UINT param, void *pv, UINT winini))
{
    (void)param;
    (void)winini;
    switch (action) {
    case 0x0030: /* SPI_GETWORKAREA */
        if (!pv)
            break;
        ((RECT *)pv)->left = 0;
        ((RECT *)pv)->top = 0;
        ((RECT *)pv)->right = __aw_user32_GetSystemMetrics(0);
        ((RECT *)pv)->bottom = __aw_user32_GetSystemMetrics(1);
        return TRUE;
    case 0x0029: { /* SPI_GETNONCLIENTMETRICS */
        NONCLIENTMETRICS_W *m = pv;
        if (!m || m->cbSize < sizeof *m)
            break;
        m->iBorderWidth = 1;
        m->iScrollWidth = m->iScrollHeight = 17;
        m->iCaptionWidth = m->iCaptionHeight = 19;
        m->iSmCaptionWidth = m->iSmCaptionHeight = 15;
        m->iMenuWidth = m->iMenuHeight = 19;
        m->iPaddedBorderWidth = 0;
        default_font(&m->lfCaptionFont, -15);
        default_font(&m->lfSmCaptionFont, -11);
        default_font(&m->lfMenuFont, -12);
        default_font(&m->lfStatusFont, -12);
        default_font(&m->lfMessageFont, -12);
        return TRUE;
    }
    case 0x002D: { /* SPI_GETICONMETRICS */
        ICONMETRICS_W *m = pv;
        if (!m || m->cbSize < sizeof *m)
            break;
        m->iHorzSpacing = 75;
        m->iVertSpacing = 75;
        m->iTitleWrap = 1;
        default_font(&m->lfFont, -12);
        return TRUE;
    }
    case 0x001F: /* SPI_GETICONTITLELOGFONT */
        if (!pv)
            break;
        default_font(pv, -12);
        return TRUE;
    }
    /* a getter that could not fill its buffer fails; setters and other actions are accepted and
     * not persisted */
    static const UINT getters[] = {0x0030, 0x0029, 0x002D, 0x001F};
    for (size_t i = 0; i < sizeof getters / sizeof *getters; i++)
        if (action == getters[i]) {
            aw_set_last_error(87);
            return FALSE;
        }
    return TRUE;
}

/* ---- power setting notifications ----------------------------------------------------------
 * A registration is a token. The runtime has no power-event source (no battery/ACPI notifier is
 * read), so no WM_POWERBROADCAST is generated; the token's lifetime matches Windows nevertheless. */
struct power_notify {
    DWORD magic;
};
#define POWER_NOTIFY_MAGIC 0x504E4F54u

API(user32, HANDLE, RegisterPowerSettingNotification, (HANDLE recipient, const void *guid, DWORD flags))
{
    (void)recipient;
    (void)flags;
    if (!guid)
        return (aw_set_last_error(87), NULL);
    struct power_notify *p = calloc(1, sizeof *p);
    if (!p)
        return (aw_set_last_error(8), NULL);
    p->magic = POWER_NOTIFY_MAGIC;
    return p;
}

API(user32, BOOL, UnregisterPowerSettingNotification, (HANDLE handle))
{
    struct power_notify *p = handle;
    if (!p || p->magic != POWER_NOTIFY_MAGIC)
        return (aw_set_last_error(87), FALSE);
    p->magic = 0;
    free(p);
    return TRUE;
}

/* ---- GetGuiResources ----------------------------------------------------------------------
 * GDI objects are counted by gdi.c's handle table (every object it allocates, stock ones included).
 * USER objects are the windows and menus alive: aw_user_obj_count is called when one is created and
 * when it is freed, so the peak is the high-water mark of that count. Only the calling process's
 * counts can be read; another process gets 0 and ERROR_ACCESS_DENIED. */
#define GR_GDIOBJECTS 0
#define GR_USEROBJECTS 1
#define GR_GDIOBJECTS_PEAK 2
#define GR_USEROBJECTS_PEAK 4
#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87

void gdi_object_counts(uint32_t *live, uint32_t *peak); /* gdi.c */
int aw_process_pid(HANDLE h);                           /* k32_proc.c */

static pthread_mutex_t user_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static int user_obj_live, user_obj_peak;

void aw_user_obj_count(int delta)
{
    pthread_mutex_lock(&user_obj_lock);
    user_obj_live += delta;
    if (user_obj_live > user_obj_peak)
        user_obj_peak = user_obj_live;
    pthread_mutex_unlock(&user_obj_lock);
}

API(user32, DWORD, GetGuiResources, (HANDLE process, DWORD flags))
{
    switch (flags) {
    case GR_GDIOBJECTS:
    case GR_USEROBJECTS:
    case GR_GDIOBJECTS_PEAK:
    case GR_USEROBJECTS_PEAK:
        break;
    default:
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    if (process != (HANDLE)(intptr_t)-1) {
        int pid = aw_process_pid(process); /* 0: not a process handle */
        if (pid != (int)getpid()) {
            aw_set_last_error(pid ? ERR_ACCESS_DENIED : ERR_INVALID_HANDLE);
            return 0;
        }
    }
    if (flags == GR_GDIOBJECTS || flags == GR_GDIOBJECTS_PEAK) {
        uint32_t live, peak;
        gdi_object_counts(&live, &peak);
        return flags == GR_GDIOBJECTS ? live : peak;
    }
    pthread_mutex_lock(&user_obj_lock);
    int n = flags == GR_USEROBJECTS ? user_obj_live : user_obj_peak;
    pthread_mutex_unlock(&user_obj_lock);
    return (DWORD)n;
}

/* LockWorkStation: a relinked program has no session manager to ask for a lock (no host dependency
 * is added for it), and the runtime has no other session functions (ExitWindowsEx is absent too).
 * It fails with ERROR_NOT_SUPPORTED instead of pretending the workstation was locked. */
API(user32, BOOL, LockWorkStation, (void))
{
    aw_set_last_error(50);
    return FALSE;
}
