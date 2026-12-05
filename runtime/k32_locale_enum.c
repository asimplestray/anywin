/* anywin runtime - kernel32 locale enumerations: EnumSystemLocalesA, EnumSystemCodePagesA/W,
 * EnumDateFormatsA/W/ExA/ExW/ExEx, EnumTimeFormatsA/W/Ex, EnumCalendarInfoA/W/ExW/ExEx and
 * GetCalendarInfoW/Ex.
 *
 * The runtime has one installed locale, en-US (k32_locale.c), with the Gregorian calendar; the
 * enumerations report its formats and names. Every callback is a stdcall procedure that returns
 * FALSE to stop. The A entries pass narrow strings (the ANSI code page, which the runtime treats as
 * UTF-8 for these ASCII values). */
#include "aw.h"
#include "k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERR_INVALID_PARAMETER 87
#define ERR_INVALID_FLAGS 1004
#define LCID_EN_US 0x0409
#define LOCALE_SYSTEM_DEFAULT 0x0800
#define LOCALE_USER_DEFAULT 0x0400
#define LOCALE_INVARIANT 0x007F
#define LOCALE_NEUTRAL 0x0000
#define ENUM_ALL_CALENDARS 0xFFFFFFFFu
#define CAL_GREGORIAN 1

typedef BOOL(WINAPI *ENUMSTRW)(WCHAR *);
typedef BOOL(WINAPI *ENUMSTRA)(char *);
typedef BOOL(WINAPI *ENUMSTREXW)(WCHAR *, DWORD);
typedef BOOL(WINAPI *ENUMSTREXA)(char *, DWORD);

static BOOL bad(DWORD e)
{
    aw_set_last_error(e);
    return FALSE;
}

/* the locales the runtime answers for: en-US and the generic default/neutral ones */
static int lcid_ok(DWORD lcid)
{
    DWORD l = lcid & 0xFFFF;
    return l == LCID_EN_US || l == LOCALE_SYSTEM_DEFAULT || l == LOCALE_USER_DEFAULT || l == LOCALE_INVARIANT ||
           l == LOCALE_NEUTRAL;
}

/* The locale-name ("Ex") enumerations pass the string with a calendar id and/or the caller's LPARAM:
 * EnumTimeFormatsEx (s, lparam), EnumDateFormatsExEx (s, calid, lparam), EnumCalendarInfoExEx
 * (s, calid, reserved, lparam). ex values 2..4 select these; the procedures are wide. */
typedef BOOL(WINAPI *ENUM_S_LP)(WCHAR *, LPARAM);
typedef BOOL(WINAPI *ENUM_S_CAL_LP)(WCHAR *, DWORD, LPARAM);
typedef BOOL(WINAPI *ENUM_S_CAL_R_LP)(WCHAR *, DWORD, WCHAR *, LPARAM);
static __thread LPARAM enum_lparam; /* the LPARAM of the running Ex enumeration */

/* calls the A or W callback (with the extra DWORD when `ex`) on an ASCII string; FALSE = stop */
static BOOL call_str(const void *cb, int wide, int ex, DWORD extra, const char *s)
{
    if (ex >= 2) {
        WCHAR *w = aw_u2w(s, -1);
        if (!w)
            return FALSE;
        BOOL go = ex == 2   ? ((ENUM_S_LP)cb)(w, enum_lparam)
                  : ex == 3 ? ((ENUM_S_CAL_LP)cb)(w, extra, enum_lparam)
                            : ((ENUM_S_CAL_R_LP)cb)(w, extra, NULL, enum_lparam);
        free(w);
        return go;
    }
    if (!wide) {
        char *copy = strdup(s);
        if (!copy)
            return FALSE;
        BOOL go = ex ? ((ENUMSTREXA)cb)(copy, extra) : ((ENUMSTRA)cb)(copy);
        free(copy);
        return go;
    }
    WCHAR *w = aw_u2w(s, -1);
    if (!w)
        return FALSE;
    BOOL go = ex ? ((ENUMSTREXW)cb)(w, extra) : ((ENUMSTRW)cb)(w);
    free(w);
    return go;
}

/* ---- locales and code pages ---------------------------------------------------------------- */

API(kernel32, BOOL, EnumSystemLocalesA, (ENUMSTRA proc, DWORD flags))
{
    (void)flags;
    if (!proc)
        return bad(ERR_INVALID_PARAMETER);
    call_str((const void *)proc, 0, 0, 0, "00000409");
    return TRUE;
}

/* the code pages IsValidCodePage accepts; CP_INSTALLED (1) and CP_SUPPORTED (2) list the same set */
static const unsigned code_pages[] = {437,  720,  737,  775,  850,  852,  855,  857,   858,   862,   866,
                                      874,  932,  936,  949,  950,  1200, 1201, 1250,  1251,  1252,  1253,
                                      1254, 1255, 1256, 1257, 1258, 20127, 28591, 65000, 65001};

static BOOL enum_code_pages(const void *proc, int wide, DWORD flags)
{
    if (!proc || (flags != 1 && flags != 2))
        return bad(ERR_INVALID_PARAMETER);
    for (size_t i = 0; i < sizeof code_pages / sizeof code_pages[0]; i++) {
        char num[16];
        snprintf(num, sizeof num, "%u", code_pages[i]);
        if (!call_str(proc, wide, 0, 0, num))
            break;
    }
    return TRUE;
}

API(kernel32, BOOL, EnumSystemCodePagesW, (ENUMSTRW proc, DWORD flags)) { return enum_code_pages((const void *)proc, 1, flags); }
API(kernel32, BOOL, EnumSystemCodePagesA, (ENUMSTRA proc, DWORD flags)) { return enum_code_pages((const void *)proc, 0, flags); }

/* ---- date and time formats ----------------------------------------------------------------- */
#define DATE_SHORTDATE 0x1
#define DATE_LONGDATE 0x2
#define DATE_YEARMONTH 0x8
#define DATE_MONTHDAY 0x80
#define LOCALE_USE_CP_ACP 0x40000000
#define TIME_NOSECONDS 0x2

static BOOL enum_dates(const void *proc, int wide, int ex, DWORD lcid, DWORD flags)
{
    if (!proc)
        return bad(ERR_INVALID_PARAMETER);
    if (!lcid_ok(lcid))
        return bad(ERR_INVALID_PARAMETER);
    static const char *const shorts[] = {"M/d/yyyy", "M/d/yy", "MM/dd/yy", "MM/dd/yyyy", "yy/MM/dd", "yyyy-MM-dd",
                                         "dd-MMM-yy"};
    static const char *const longs[] = {"dddd, MMMM d, yyyy", "MMMM d, yyyy", "dddd, d MMMM, yyyy", "d MMMM, yyyy"};
    const char *const *list;
    size_t n;
    switch (flags & ~LOCALE_USE_CP_ACP) {
    case 0: /* the short formats are the default */
    case DATE_SHORTDATE: list = shorts, n = sizeof shorts / sizeof *shorts; break;
    case DATE_LONGDATE: list = longs, n = sizeof longs / sizeof *longs; break;
    case DATE_YEARMONTH: {
        static const char *const ym[] = {"MMMM yyyy"};
        list = ym, n = 1;
        break;
    }
    case DATE_MONTHDAY: {
        static const char *const md[] = {"MMMM d"};
        list = md, n = 1;
        break;
    }
    default: return bad(ERR_INVALID_FLAGS);
    }
    for (size_t i = 0; i < n; i++)
        if (!call_str(proc, wide, ex, CAL_GREGORIAN, list[i]))
            break;
    return TRUE;
}

API(kernel32, BOOL, EnumDateFormatsW, (ENUMSTRW proc, DWORD lcid, DWORD flags)) { return enum_dates((const void *)proc, 1, 0, lcid, flags); }
API(kernel32, BOOL, EnumDateFormatsA, (ENUMSTRA proc, DWORD lcid, DWORD flags)) { return enum_dates((const void *)proc, 0, 0, lcid, flags); }
API(kernel32, BOOL, EnumDateFormatsExW, (ENUMSTREXW proc, DWORD lcid, DWORD flags)) { return enum_dates((const void *)proc, 1, 1, lcid, flags); }
API(kernel32, BOOL, EnumDateFormatsExA, (ENUMSTREXA proc, DWORD lcid, DWORD flags)) { return enum_dates((const void *)proc, 0, 1, lcid, flags); }

static BOOL enum_times_k(const void *proc, int wide, int ex, DWORD lcid, DWORD flags)
{
    if (!proc || !lcid_ok(lcid))
        return bad(ERR_INVALID_PARAMETER);
    static const char *const full[] = {"h:mm:ss tt", "hh:mm:ss tt", "H:mm:ss", "HH:mm:ss"};
    static const char *const nosec[] = {"h:mm tt", "hh:mm tt", "H:mm", "HH:mm"};
    DWORD f = flags & ~LOCALE_USE_CP_ACP;
    if (f != 0 && f != TIME_NOSECONDS)
        return bad(ERR_INVALID_FLAGS);
    const char *const *list = f ? nosec : full;
    for (size_t i = 0; i < 4; i++)
        if (!call_str(proc, wide, ex, 0, list[i]))
            break;
    return TRUE;
}
static BOOL enum_times(const void *proc, int wide, DWORD lcid, DWORD flags) { return enum_times_k(proc, wide, 0, lcid, flags); }

API(kernel32, BOOL, EnumTimeFormatsW, (ENUMSTRW proc, DWORD lcid, DWORD flags)) { return enum_times((const void *)proc, 1, lcid, flags); }
API(kernel32, BOOL, EnumTimeFormatsA, (ENUMSTRA proc, DWORD lcid, DWORD flags)) { return enum_times((const void *)proc, 0, lcid, flags); }

/* ---- calendar information (the Gregorian calendar of en-US) --------------------------------- */
static const char *const day_names[7] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
static const char *const month_names[12] = {"January", "February", "March",     "April",   "May",      "June",
                                            "July",    "August",   "September", "October", "November", "December"};

/* the value of one CALTYPE, or NULL when the calendar has none (e.g. era strings) */
static const char *cal_value(DWORD type, char *buf, size_t cap)
{
    if (type >= 0x07 && type <= 0x0D) /* CAL_SDAYNAME1..7 */
        return day_names[type - 0x07];
    if (type >= 0x0E && type <= 0x14) { /* CAL_SABBREVDAYNAME1..7 */
        snprintf(buf, cap, "%.3s", day_names[type - 0x0E]);
        return buf;
    }
    if (type >= 0x31 && type <= 0x37) { /* CAL_SSHORTESTDAYNAME1..7 */
        snprintf(buf, cap, "%.2s", day_names[type - 0x31]);
        return buf;
    }
    if (type >= 0x15 && type <= 0x20) /* CAL_SMONTHNAME1..12 */
        return month_names[type - 0x15];
    if (type >= 0x22 && type <= 0x2D) { /* CAL_SABBREVMONTHNAME1..12 */
        snprintf(buf, cap, "%.3s", month_names[type - 0x22]);
        return buf;
    }
    switch (type) {
    case 0x01: return "1";                   /* CAL_ICALINTVALUE */
    case 0x02: return "Gregorian Calendar"; /* CAL_SCALNAME */
    case 0x04: return "A.D.";                /* CAL_SERASTRING */
    case 0x39: return "AD";                  /* CAL_SABBREVERASTRING */
    case 0x05: return "M/d/yyyy";            /* CAL_SSHORTDATE */
    case 0x06: return "dddd, MMMM d, yyyy";  /* CAL_SLONGDATE */
    case 0x21: case 0x2E: return "";         /* the 13th month names */
    case 0x2F: return "MMMM yyyy";           /* CAL_SYEARMONTH */
    case 0x30: return "2049";                /* CAL_ITWODIGITYEARMAX */
    case 0x38: return "MMMM d";              /* CAL_SMONTHDAY */
    }
    return NULL;
}

static BOOL enum_calendar_k(const void *proc, int wide, int ex, DWORD lcid, DWORD calendar, DWORD type)
{
    if (!proc || !lcid_ok(lcid))
        return bad(ERR_INVALID_PARAMETER);
    if (calendar != ENUM_ALL_CALENDARS && calendar != CAL_GREGORIAN)
        return TRUE; /* a calendar the locale does not use: nothing to enumerate */
    DWORD t = type & 0x0FFFFFFF; /* CAL_NOUSEROVERRIDE, CAL_USE_CP_ACP, CAL_RETURN_NUMBER */
    char buf[16];
    const char *v = cal_value(t, buf, sizeof buf);
    if (!v && (t == 0 || t > 0x60))
        return bad(ERR_INVALID_FLAGS);
    if (v)
        call_str(proc, wide, ex, CAL_GREGORIAN, v);
    return TRUE;
}
static BOOL enum_calendar(const void *proc, int wide, DWORD lcid, DWORD calendar, DWORD type)
{
    return enum_calendar_k(proc, wide, 0, lcid, calendar, type);
}

API(kernel32, BOOL, EnumCalendarInfoW, (ENUMSTRW proc, DWORD lcid, DWORD calendar, DWORD type))
{
    return enum_calendar((const void *)proc, 1, lcid, calendar, type);
}

API(kernel32, BOOL, EnumCalendarInfoA, (ENUMSTRA proc, DWORD lcid, DWORD calendar, DWORD type))
{
    return enum_calendar((const void *)proc, 0, lcid, calendar, type);
}

/* ---- the locale-name versions -------------------------------------------------------------------- */
static DWORD name_lcid(const WCHAR *name)
{
    DWORD l = aw_locale_from_name(name);
    return l ? l : 0xFFFF; /* unknown names fail lcid_ok */
}

API(kernel32, BOOL, EnumTimeFormatsEx, (ENUM_S_LP proc, const WCHAR *locale, DWORD flags, LPARAM lp))
{
    LPARAM saved = enum_lparam;
    enum_lparam = lp;
    BOOL r = enum_times_k((const void *)proc, 1, 2, name_lcid(locale), flags);
    enum_lparam = saved;
    return r;
}

API(kernel32, BOOL, EnumDateFormatsExEx, (ENUM_S_CAL_LP proc, const WCHAR *locale, DWORD flags, LPARAM lp))
{
    LPARAM saved = enum_lparam;
    enum_lparam = lp;
    BOOL r = enum_dates((const void *)proc, 1, 3, name_lcid(locale), flags);
    enum_lparam = saved;
    return r;
}

API(kernel32, BOOL, EnumCalendarInfoExEx,
    (ENUM_S_CAL_R_LP proc, const WCHAR *locale, DWORD calendar, const WCHAR *reserved, DWORD type, LPARAM lp))
{
    (void)reserved;
    LPARAM saved = enum_lparam;
    enum_lparam = lp;
    BOOL r = enum_calendar_k((const void *)proc, 1, 4, name_lcid(locale), calendar, type);
    enum_lparam = saved;
    return r;
}

API(kernel32, BOOL, EnumCalendarInfoExW, (ENUMSTREXW proc, DWORD lcid, DWORD calendar, DWORD type))
{
    return enum_calendar_k((const void *)proc, 1, 1, lcid, calendar, type);
}

/* GetCalendarInfo: one value; CAL_RETURN_NUMBER gives the numeric ones in *value (the result is then the
 * size of a DWORD in characters, 2) */
#define CAL_RETURN_NUMBER 0x20000000u
static int cal_info(DWORD lcid, DWORD calendar, DWORD type, WCHAR *buf, int cch, DWORD *value)
{
    if (!lcid_ok(lcid) || cch < 0)
        return bad(ERR_INVALID_PARAMETER);
    if (calendar != CAL_GREGORIAN)
        return bad(ERR_INVALID_PARAMETER);
    DWORD t = type & 0x0FFFFFFF;
    char tmp[16];
    const char *v = cal_value(t, tmp, sizeof tmp);
    if (!v)
        return bad(ERR_INVALID_FLAGS);
    if (type & CAL_RETURN_NUMBER) {
        if (!value || t == 0x02 || (v[0] < '0' || v[0] > '9'))
            return bad(ERR_INVALID_FLAGS);
        *value = (DWORD)strtoul(v, NULL, 10);
        return 2;
    }
    int n = (int)strlen(v) + 1;
    if (!cch)
        return n;
    if (!buf || cch < n)
        return bad(122);
    for (int i = 0; i < n; i++)
        buf[i] = (WCHAR)(unsigned char)v[i];
    return n;
}

API(kernel32, int, GetCalendarInfoW, (DWORD lcid, DWORD calendar, DWORD type, WCHAR *buf, int cch, DWORD *value))
{
    return cal_info(lcid, calendar, type, buf, cch, value);
}

API(kernel32, int, GetCalendarInfoEx,
    (const WCHAR *locale, DWORD calendar, const WCHAR *reserved, DWORD type, WCHAR *buf, int cch, DWORD *value))
{
    (void)reserved;
    return cal_info(name_lcid(locale), calendar, type, buf, cch, value);
}
