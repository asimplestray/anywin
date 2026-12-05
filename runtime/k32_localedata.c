/* kernel32: the locale data behind GetLocaleInfoW / GetLocaleInfoEx.
 *
 * The runtime presents one specific locale, en-US (LCID 0x0409), its neutral parent "en" (0x0009)
 * and the invariant locale (0x007F, name ""). The values are those Windows returns for these
 * locales with no user overrides. Every LOCALE_* type that has a value for en-US is answered, so a
 * program (or a managed runtime building its culture data from NLS) finds a complete locale; the
 * neutral and invariant locales differ from en-US only in the types listed in their overlays.
 * Flags: LOCALE_RETURN_NUMBER returns a numeric value as a binary DWORD (the hex ones, ILANGUAGE and
 * IDEFAULTLANGUAGE, read as hex); LOCALE_NOUSEROVERRIDE, LOCALE_USE_CP_ACP,
 * LOCALE_RETURN_GENITIVE_NAMES (English has no genitive month names) and LOCALE_ALLOW_NEUTRAL_NAMES
 * change nothing here. */
#include "aw.h"
#include "k32.h"

#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_INVALID_FLAGS 1004

#define LOCALE_RETURN_NUMBER 0x20000000u
#define LOCALE_FLAG_MASK 0xF8000000u /* NOUSEROVERRIDE, USE_CP_ACP, RETURN_NUMBER, GENITIVE, NEUTRAL */

enum { NUM = 1, HEX = 2 };

typedef struct {
    DWORD type;
    const char *value;
    int kind; /* 0 text, NUM decimal number, HEX hexadecimal number */
} LocaleItem;

static const LocaleItem en_us[] = {
    {0x0001, "0409", HEX},                      /* LOCALE_ILANGUAGE */
    {0x0002, "English (United States)", 0},     /* LOCALE_SLOCALIZEDDISPLAYNAME */
    {0x0003, "ENU", 0},                         /* LOCALE_SABBREVLANGNAME */
    {0x0004, "English", 0},                     /* LOCALE_SNATIVELANGUAGENAME */
    {0x0005, "1", NUM},                         /* LOCALE_ICOUNTRY */
    {0x0006, "United States", 0},               /* LOCALE_SLOCALIZEDCOUNTRYNAME */
    {0x0007, "USA", 0},                         /* LOCALE_SABBREVCTRYNAME */
    {0x0008, "United States", 0},               /* LOCALE_SNATIVECOUNTRYNAME */
    {0x0009, "0409", HEX},                      /* LOCALE_IDEFAULTLANGUAGE */
    {0x000A, "1", NUM},                         /* LOCALE_IDEFAULTCOUNTRY */
    {0x000B, "437", NUM},                       /* LOCALE_IDEFAULTCODEPAGE */
    {0x000C, ",", 0},                           /* LOCALE_SLIST */
    {0x000D, "1", NUM},                         /* LOCALE_IMEASURE: U.S. */
    {0x000E, ".", 0},                           /* LOCALE_SDECIMAL */
    {0x000F, ",", 0},                           /* LOCALE_STHOUSAND */
    {0x0010, "3;0", 0},                         /* LOCALE_SGROUPING */
    {0x0011, "2", NUM},                         /* LOCALE_IDIGITS */
    {0x0012, "1", NUM},                         /* LOCALE_ILZERO */
    {0x0013, "0123456789", 0},                  /* LOCALE_SNATIVEDIGITS */
    {0x0014, "$", 0},                           /* LOCALE_SCURRENCY */
    {0x0015, "USD", 0},                         /* LOCALE_SINTLSYMBOL */
    {0x0016, ".", 0},                           /* LOCALE_SMONDECIMALSEP */
    {0x0017, ",", 0},                           /* LOCALE_SMONTHOUSANDSEP */
    {0x0018, "3;0", 0},                         /* LOCALE_SMONGROUPING */
    {0x0019, "2", NUM},                         /* LOCALE_ICURRDIGITS */
    {0x001A, "2", NUM},                         /* LOCALE_IINTLCURRDIGITS */
    {0x001B, "0", NUM},                         /* LOCALE_ICURRENCY */
    {0x001C, "0", NUM},                         /* LOCALE_INEGCURR */
    {0x001D, "/", 0},                           /* LOCALE_SDATE */
    {0x001E, ":", 0},                           /* LOCALE_STIME */
    {0x001F, "M/d/yyyy", 0},                    /* LOCALE_SSHORTDATE */
    {0x0020, "dddd, MMMM d, yyyy", 0},          /* LOCALE_SLONGDATE */
    {0x0021, "0", NUM},                         /* LOCALE_IDATE */
    {0x0022, "0", NUM},                         /* LOCALE_ILDATE */
    {0x0023, "0", NUM},                         /* LOCALE_ITIME */
    {0x0024, "1", NUM},                         /* LOCALE_ICENTURY */
    {0x0025, "0", NUM},                         /* LOCALE_ITLZERO */
    {0x0026, "0", NUM},                         /* LOCALE_IDAYLZERO */
    {0x0027, "0", NUM},                         /* LOCALE_IMONLZERO */
    {0x0028, "AM", 0},                          /* LOCALE_S1159 */
    {0x0029, "PM", 0},                          /* LOCALE_S2359 */
    {0x002A, "Monday", 0},                      /* LOCALE_SDAYNAME1 .. 7 (Monday first) */
    {0x002B, "Tuesday", 0},
    {0x002C, "Wednesday", 0},
    {0x002D, "Thursday", 0},
    {0x002E, "Friday", 0},
    {0x002F, "Saturday", 0},
    {0x0030, "Sunday", 0},
    {0x0031, "Mon", 0},                         /* LOCALE_SABBREVDAYNAME1 .. 7 */
    {0x0032, "Tue", 0},
    {0x0033, "Wed", 0},
    {0x0034, "Thu", 0},
    {0x0035, "Fri", 0},
    {0x0036, "Sat", 0},
    {0x0037, "Sun", 0},
    {0x0038, "January", 0},                     /* LOCALE_SMONTHNAME1 .. 12 */
    {0x0039, "February", 0},
    {0x003A, "March", 0},
    {0x003B, "April", 0},
    {0x003C, "May", 0},
    {0x003D, "June", 0},
    {0x003E, "July", 0},
    {0x003F, "August", 0},
    {0x0040, "September", 0},
    {0x0041, "October", 0},
    {0x0042, "November", 0},
    {0x0043, "December", 0},
    {0x0044, "Jan", 0},                         /* LOCALE_SABBREVMONTHNAME1 .. 12 */
    {0x0045, "Feb", 0},
    {0x0046, "Mar", 0},
    {0x0047, "Apr", 0},
    {0x0048, "May", 0},
    {0x0049, "Jun", 0},
    {0x004A, "Jul", 0},
    {0x004B, "Aug", 0},
    {0x004C, "Sep", 0},
    {0x004D, "Oct", 0},
    {0x004E, "Nov", 0},
    {0x004F, "Dec", 0},
    {0x0050, "", 0},                            /* LOCALE_SPOSITIVESIGN */
    {0x0051, "-", 0},                           /* LOCALE_SNEGATIVESIGN */
    {0x0052, "3", NUM},                         /* LOCALE_IPOSSIGNPOSN */
    {0x0053, "0", NUM},                         /* LOCALE_INEGSIGNPOSN */
    {0x0054, "1", NUM},                         /* LOCALE_IPOSSYMPRECEDES */
    {0x0055, "0", NUM},                         /* LOCALE_IPOSSEPBYSPACE */
    {0x0056, "1", NUM},                         /* LOCALE_INEGSYMPRECEDES */
    {0x0057, "0", NUM},                         /* LOCALE_INEGSEPBYSPACE */
    {0x0059, "en", 0},                          /* LOCALE_SISO639LANGNAME */
    {0x005A, "US", 0},                          /* LOCALE_SISO3166CTRYNAME */
    {0x005B, "244", NUM},                       /* LOCALE_IGEOID */
    {0x005C, "en-US", 0},                       /* LOCALE_SNAME */
    {0x005D, "h:mm:ss", 0},                     /* LOCALE_SDURATION */
    {0x005E, "0409:00000409", 0},               /* LOCALE_SKEYBOARDSTOINSTALL */
    {0x0060, "Mo", 0},                          /* LOCALE_SSHORTESTDAYNAME1 .. 7 */
    {0x0061, "Tu", 0},
    {0x0062, "We", 0},
    {0x0063, "Th", 0},
    {0x0064, "Fr", 0},
    {0x0065, "Sa", 0},
    {0x0066, "Su", 0},
    {0x0067, "eng", 0},                         /* LOCALE_SISO639LANGNAME2 */
    {0x0068, "USA", 0},                         /* LOCALE_SISO3166CTRYNAME2 */
    {0x0069, "NaN", 0},                         /* LOCALE_SNAN */
    {0x006A, "\xe2\x88\x9e", 0},                /* LOCALE_SPOSINFINITY */
    {0x006B, "-\xe2\x88\x9e", 0},               /* LOCALE_SNEGINFINITY */
    {0x006C, "Latn;", 0},                       /* LOCALE_SSCRIPTS */
    {0x006D, "en", 0},                          /* LOCALE_SPARENT */
    {0x006E, "en-US", 0},                       /* LOCALE_SCONSOLEFALLBACKNAME */
    {0x006F, "English", 0},                     /* LOCALE_SLOCALIZEDLANGUAGENAME */
    {0x0070, "0", NUM},                         /* LOCALE_IREADINGLAYOUT */
    {0x0071, "0", NUM},                         /* LOCALE_INEUTRAL */
    {0x0072, "English (United States)", 0},     /* LOCALE_SENGLISHDISPLAYNAME */
    {0x0073, "English (United States)", 0},     /* LOCALE_SNATIVEDISPLAYNAME */
    {0x0074, "1", NUM},                         /* LOCALE_INEGATIVEPERCENT */
    {0x0075, "1", NUM},                         /* LOCALE_IPOSITIVEPERCENT */
    {0x0076, "%", 0},                           /* LOCALE_SPERCENT */
    {0x0077, "\xe2\x80\xb0", 0},                /* LOCALE_SPERMILLE */
    {0x0078, "MMMM d", 0},                      /* LOCALE_SMONTHDAY */
    {0x0079, "h:mm tt", 0},                     /* LOCALE_SSHORTTIME */
    {0x007A, "ENG", 0},                         /* LOCALE_SOPENTYPELANGUAGETAG */
    {0x007B, "en-US", 0},                       /* LOCALE_SSORTLOCALE */
    {0x007C, "dddd, MMMM d", 0},                /* LOCALE_SRELATIVELONGDATE */
    {0x007E, "a", 0},                           /* LOCALE_SSHORTESTAM */
    {0x007F, "p", 0},                           /* LOCALE_SSHORTESTPM */
    {0x1001, "English", 0},                     /* LOCALE_SENGLISHLANGUAGENAME */
    {0x1002, "United States", 0},               /* LOCALE_SENGLISHCOUNTRYNAME */
    {0x1003, "h:mm:ss tt", 0},                  /* LOCALE_STIMEFORMAT */
    {0x1004, "1252", NUM},                      /* LOCALE_IDEFAULTANSICODEPAGE */
    {0x1005, "0", NUM},                         /* LOCALE_ITIMEMARKPOSN */
    {0x1006, "MMMM yyyy", 0},                   /* LOCALE_SYEARMONTH */
    {0x1007, "US Dollar", 0},                   /* LOCALE_SENGCURRNAME */
    {0x1008, "US Dollar", 0},                   /* LOCALE_SNATIVECURRNAME */
    {0x1009, "1", NUM},                         /* LOCALE_ICALENDARTYPE: Gregorian */
    {0x100A, "1", NUM},                         /* LOCALE_IPAPERSIZE: letter */
    {0x100B, "0", NUM},                         /* LOCALE_IOPTIONALCALENDAR */
    {0x100C, "6", NUM},                         /* LOCALE_IFIRSTDAYOFWEEK: Sunday */
    {0x100D, "0", NUM},                         /* LOCALE_IFIRSTWEEKOFYEAR */
    {0x100E, "", 0},                            /* LOCALE_SMONTHNAME13 */
    {0x100F, "", 0},                            /* LOCALE_SABBREVMONTHNAME13 */
    {0x1010, "1", NUM},                         /* LOCALE_INEGNUMBER */
    {0x1011, "10000", NUM},                     /* LOCALE_IDEFAULTMACCODEPAGE */
    {0x1012, "37", NUM},                        /* LOCALE_IDEFAULTEBCDICCODEPAGE */
    {0x1013, "Default", 0},                     /* LOCALE_SSORTNAME */
    {0x1014, "1", NUM},                         /* LOCALE_IDIGITSUBSTITUTION */
};

/* the neutral "en": no country */
static const LocaleItem en_neutral[] = {
    {0x0001, "0009", HEX},
    {0x0002, "English", 0},
    {0x0006, "", 0},
    {0x0008, "", 0},
    {0x0009, "0009", HEX},
    {0x005A, "", 0},
    {0x005C, "en", 0},
    {0x005E, "", 0},
    {0x0068, "", 0},
    {0x006D, "", 0},
    {0x006E, "en", 0},
    {0x0071, "1", NUM},
    {0x0072, "English", 0},
    {0x0073, "English", 0},
    {0x007B, "en", 0},
    {0x1002, "", 0},
};

/* the invariant locale (name "") */
static const LocaleItem invariant[] = {
    {0x0001, "007f", HEX},
    {0x0002, "Invariant Language (Invariant Country)", 0},
    {0x0003, "IVL", 0},
    {0x0004, "Invariant Language", 0},
    {0x0005, "0", NUM},
    {0x0006, "Invariant Country", 0},
    {0x0007, "IVC", 0},
    {0x0008, "Invariant Country", 0},
    {0x0009, "007f", HEX},
    {0x000A, "0", NUM},
    {0x000D, "0", NUM},
    {0x0014, "\xc2\xa4", 0},
    {0x0015, "XDR", 0},
    {0x001F, "MM/dd/yyyy", 0},
    {0x0020, "dddd, dd MMMM yyyy", 0},
    {0x0026, "1", NUM},
    {0x0027, "1", NUM},
    {0x0050, "+", 0},
    {0x0059, "iv", 0},
    {0x005A, "IV", 0},
    {0x005B, "244", NUM},
    {0x005C, "", 0},
    {0x005E, "", 0},
    {0x0067, "ivl", 0},
    {0x0068, "IVC", 0},
    {0x006A, "Infinity", 0},
    {0x006B, "-Infinity", 0},
    {0x006D, "", 0},
    {0x006E, "", 0},
    {0x006F, "Invariant Language", 0},
    {0x0072, "Invariant Language (Invariant Country)", 0},
    {0x0073, "Invariant Language (Invariant Country)", 0},
    {0x0074, "0", NUM},
    {0x0075, "0", NUM},
    {0x0078, "MMMM dd", 0},
    {0x0079, "HH:mm", 0},
    {0x007B, "", 0},
    {0x1001, "Invariant Language", 0},
    {0x1002, "Invariant Country", 0},
    {0x1003, "HH:mm:ss", 0},
    {0x1006, "yyyy MMMM", 0},
    {0x1007, "International Monetary Fund", 0},
    {0x1008, "International Monetary Fund", 0},
    {0x100C, "0", NUM},
};

static const LocaleItem *find_item(const LocaleItem *t, size_t n, DWORD type)
{
    for (size_t i = 0; i < n; i++)
        if (t[i].type == type)
            return &t[i];
    return NULL;
}

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* 0x0409, 0x0009 or 0x007F for an LCID this runtime knows (the defaults are en-US), else 0 */
DWORD aw_locale_canonical(DWORD lcid)
{
    switch (lcid) {
    case 0:      /* LOCALE_NEUTRAL: the user default language */
    case 0x0400: /* LOCALE_USER_DEFAULT */
    case 0x0800: /* LOCALE_SYSTEM_DEFAULT */
    case 0x0C00: /* LOCALE_CUSTOM_DEFAULT */
    case 0x0409:
        return 0x0409;
    case 0x0009:
        return 0x0009;
    case 0x007F:
        return 0x007F;
    default:
        return 0;
    }
}

/* GetLocaleInfoW for a canonical LCID (aw_locale_canonical) */
int aw_locale_info(DWORD lcid, DWORD type, WCHAR *buf, int cch)
{
    if (cch < 0 || (cch && !buf))
        return aw_set_last_error(ERR_INVALID_PARAMETER), 0;
    int number = (type & LOCALE_RETURN_NUMBER) != 0;
    DWORD t = type & ~LOCALE_FLAG_MASK;
    const LocaleItem *it = NULL;
    if (lcid == 0x0009)
        it = find_item(en_neutral, COUNT(en_neutral), t);
    else if (lcid == 0x007F)
        it = find_item(invariant, COUNT(invariant), t);
    if (!it)
        it = find_item(en_us, COUNT(en_us), t);
    if (!it)
        return aw_set_last_error(ERR_INVALID_FLAGS), 0;
    if (number) {
        if (!it->kind)
            return aw_set_last_error(ERR_INVALID_FLAGS), 0;
        DWORD v = (DWORD)strtoul(it->value, NULL, it->kind == HEX ? 16 : 10);
        int need = (int)(sizeof v / sizeof(WCHAR));
        if (!cch)
            return need;
        if (cch < need)
            return aw_set_last_error(ERR_INSUFFICIENT_BUFFER), 0;
        memcpy(buf, &v, sizeof v);
        return need;
    }
    WCHAR *w = aw_u2w(it->value, -1);
    if (!w)
        return aw_set_last_error(8), 0;
    int need = (int)aw_wcslen(w) + 1;
    if (cch && cch < need) {
        free(w);
        return aw_set_last_error(ERR_INSUFFICIENT_BUFFER), 0;
    }
    if (cch)
        memcpy(buf, w, (size_t)need * sizeof(WCHAR));
    free(w);
    return need;
}

static int name_is(const WCHAR *name, const char *want)
{
    size_t i = 0;
    for (; name[i] && want[i]; i++) {
        WCHAR c = name[i] == '_' ? '-' : name[i];
        if (c >= 0x80 || tolower((unsigned char)c) != (unsigned char)want[i])
            return 0;
    }
    return !name[i] && !want[i];
}

/* canonical LCID of a locale name (GetLocaleInfoEx, LocaleNameToLCID...): NULL is the user
 * default, "" the invariant locale, "!x-sys-default-locale" the system default; names compare
 * without regard to case. 0 for a name this runtime does not have. */
DWORD aw_locale_from_name(const WCHAR *name)
{
    if (!name)
        return 0x0409;
    if (!*name)
        return 0x007F;
    if (name_is(name, "!x-sys-default-locale") || name_is(name, "en-us"))
        return 0x0409;
    if (name_is(name, "en"))
        return 0x0009;
    return 0;
}
