/* Probe for the Win32 pieces a .NET runtime (CoreCLR, NLS globalization mode) needs beyond the basics:
 * FindNLSStringEx in its four positions with case/diacritic/symbol options, FindNLSString,
 * FindStringOrdinal, IsNLSDefinedString, GetNLSVersionEx, ResolveLocaleName, NormalizeString,
 * IsNormalizedString, GetCalendarInfoEx (string and CAL_RETURN_NUMBER), EnumCalendarInfoExEx,
 * EnumTimeFormatsEx and EnumDateFormatsExEx with their LPARAM, GetTempPath2W, RoInitialize, and
 * RtlVirtualUnwind's KNONVOLATILE_CONTEXT_POINTERS (where each restored register was saved: a precise GC
 * reports and updates object references held in callee-saved registers through them). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }

static HANDLE out;
static int fails;

static DWORD slen(const char *s) { DWORD n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { DWORD w; WriteFile(out, s, slen(s), &w, NULL); }
static void putd(long long v)
{
    char b[24]; int i = 23, neg = v < 0; b[i] = 0;
    unsigned long long u = neg ? (unsigned long long)-v : (unsigned long long)v;
    do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--i] = '-';
    put(b + i);
}
static void check(const char *what, int ok)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL\n"); fails++; }
}
static void checkv(const char *what, int ok, long long got)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL (got "); putd(got); put(")\n"); fails++; }
}
static int weq(const WCHAR *a, const WCHAR *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

#ifndef FIND_STARTSWITH
#define FIND_STARTSWITH 0x00100000
#define FIND_ENDSWITH 0x00200000
#define FIND_FROMSTART 0x00400000
#define FIND_FROMEND 0x00800000
#endif

typedef int(WINAPI *FindNLSStringEx_t)(LPCWSTR, DWORD, LPCWSTR, int, LPCWSTR, int, LPINT, void *, void *, LPARAM);
typedef int(WINAPI *FindStringOrdinal_t)(DWORD, LPCWSTR, int, LPCWSTR, int, BOOL);
typedef int(WINAPI *GetCalendarInfoEx_t)(LPCWSTR, DWORD, LPCWSTR, DWORD, LPWSTR, int, LPDWORD);
typedef BOOL(CALLBACK *CalExEx_cb)(LPWSTR, DWORD, LPWSTR, LPARAM);
typedef BOOL(WINAPI *EnumCalendarInfoExEx_t)(CalExEx_cb, LPCWSTR, DWORD, LPCWSTR, DWORD, LPARAM);
typedef BOOL(CALLBACK *TimeEx_cb)(LPWSTR, LPARAM);
typedef BOOL(WINAPI *EnumTimeFormatsEx_t)(TimeEx_cb, LPCWSTR, DWORD, LPARAM);
typedef BOOL(CALLBACK *DateExEx_cb)(LPWSTR, DWORD, LPARAM);
typedef BOOL(WINAPI *EnumDateFormatsExEx_t)(DateExEx_cb, LPCWSTR, DWORD, LPARAM);
typedef int(WINAPI *ResolveLocaleName_t)(LPCWSTR, LPWSTR, int);
typedef BOOL(WINAPI *IsNLSDefinedString_t)(DWORD, DWORD, void *, LPCWSTR, INT);
typedef struct { DWORD size, ver, defined, effective; GUID custom; } NLSVER;
typedef BOOL(WINAPI *GetNLSVersionEx_t)(DWORD, LPCWSTR, NLSVER *);
typedef int(WINAPI *NormalizeString_t)(int, LPCWSTR, int, LPWSTR, int);
typedef BOOL(WINAPI *IsNormalizedString_t)(int, LPCWSTR, int);
typedef DWORD(WINAPI *GetTempPath2W_t)(DWORD, LPWSTR);
typedef HRESULT(WINAPI *RoInitialize_t)(int);
typedef void(WINAPI *RoUninitialize_t)(void);

static void *k32(const char *n) { return (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), n); }

static void test_find(void)
{
    FindNLSStringEx_t f = (FindNLSStringEx_t)k32("FindNLSStringEx");
    check("findnls_export", f != NULL);
    if (!f) return;
    const WCHAR *en = L"en-US";
    int len = -1;
    int r = f(en, FIND_FROMSTART, L"hello world", -1, L"world", -1, &len, NULL, NULL, 0);
    checkv("findnls_fromstart", r == 6 && len == 5, r);
    r = f(en, FIND_FROMSTART, L"hello world", -1, L"xyz", -1, &len, NULL, NULL, 0);
    checkv("findnls_notfound", r == -1, r);
    r = f(en, FIND_STARTSWITH | NORM_IGNORECASE, L"System.Object", -1, L"SYSTEM.", -1, &len, NULL, NULL, 0);
    checkv("findnls_startswith_icase", r == 0 && len == 7, r);
    r = f(en, FIND_STARTSWITH, L"System.Object", -1, L"SYSTEM.", -1, &len, NULL, NULL, 0);
    checkv("findnls_startswith_case", r == -1, r);
    r = f(en, FIND_ENDSWITH, L"file.txt", -1, L".txt", -1, &len, NULL, NULL, 0);
    checkv("findnls_endswith", r == 4 && len == 4, r);
    r = f(en, FIND_ENDSWITH, L"file.txt.bak", -1, L".txt", -1, &len, NULL, NULL, 0);
    checkv("findnls_endswith_no", r == -1, r);
    r = f(en, FIND_FROMEND, L"abcabc", -1, L"bc", -1, &len, NULL, NULL, 0);
    checkv("findnls_fromend", r == 4 && len == 2, r);
    r = f(en, FIND_FROMSTART | NORM_IGNORENONSPACE, L"caf\x00e9 au lait", -1, L"cafe", -1, &len, NULL, NULL, 0);
    checkv("findnls_ignorenonspace", r == 0 && len == 4, r);
    r = f(en, FIND_FROMSTART | NORM_IGNORENONSPACE, L"cafe\x0301!", -1, L"cafe", -1, &len, NULL, NULL, 0);
    checkv("findnls_combining_mark", r == 0 && len == 5, len);
    r = f(en, FIND_FROMSTART | NORM_IGNORESYMBOLS, L"a-b-c", -1, L"abc", -1, &len, NULL, NULL, 0);
    checkv("findnls_ignoresymbols", r == 0 && len == 5, len);
    r = f(en, FIND_STARTSWITH | FIND_ENDSWITH, L"a", -1, L"a", -1, &len, NULL, NULL, 0);
    check("findnls_two_positions", r == -1 && GetLastError() == ERROR_INVALID_FLAGS);
    r = f(L"xx-NOPE", FIND_FROMSTART, L"a", -1, L"a", -1, &len, NULL, NULL, 0);
    check("findnls_bad_locale", r == -1 && GetLastError() == ERROR_INVALID_PARAMETER);

    r = FindNLSString(LOCALE_USER_DEFAULT, FIND_FROMSTART | NORM_IGNORECASE, L"Stardew", -1, L"DEW", -1, &len);
    checkv("findnlsstring_lcid", r == 4 && len == 3, r);

    FindStringOrdinal_t o = (FindStringOrdinal_t)k32("FindStringOrdinal");
    check("findordinal_export", o != NULL);
    if (o) {
        checkv("findordinal_fromstart", o(FIND_FROMSTART, L"aXbXc", -1, L"X", -1, FALSE) == 1, 0);
        checkv("findordinal_fromend", o(FIND_FROMEND, L"aXbXc", -1, L"X", -1, FALSE) == 3, 0);
        checkv("findordinal_icase", o(FIND_FROMSTART, L"abcDEF", -1, L"def", -1, TRUE) == 3, 0);
        checkv("findordinal_case", o(FIND_FROMSTART, L"abcDEF", -1, L"def", -1, FALSE) == -1, 0);
        checkv("findordinal_endswith", o(FIND_ENDSWITH, L"abcdef", -1, L"ef", -1, FALSE) == 4, 0);
        checkv("findordinal_startswith", o(FIND_STARTSWITH, L"abcdef", -1, L"bc", -1, FALSE) == -1, 0);
    }
}

static int cal_calls;
static LPARAM cal_lp;
static WCHAR cal_first[64];
static BOOL CALLBACK cal_cb(LPWSTR s, DWORD cal, LPWSTR res, LPARAM lp)
{
    (void)res;
    if (!cal_calls) { int i = 0; for (; s[i] && i < 63; i++) cal_first[i] = s[i]; cal_first[i] = 0; }
    cal_calls++;
    cal_lp = lp;
    return cal == CAL_GREGORIAN;
}
static int time_calls;
static BOOL CALLBACK time_cb(LPWSTR s, LPARAM lp)
{
    (void)s;
    if (lp == 1234) time_calls++;
    return TRUE;
}
static int date_calls;
static BOOL CALLBACK date_cb(LPWSTR s, DWORD cal, LPARAM lp)
{
    (void)s;
    if (lp == 99 && cal == CAL_GREGORIAN) date_calls++;
    return FALSE; /* stop after the first */
}

static void test_calendar(void)
{
    GetCalendarInfoEx_t g = (GetCalendarInfoEx_t)k32("GetCalendarInfoEx");
    check("calinfoex_export", g != NULL);
    if (g) {
        WCHAR buf[64];
        DWORD v = 0;
        int n = g(L"en-US", CAL_GREGORIAN, NULL, CAL_SMONTHNAME1, buf, 64, NULL);
        check("calinfoex_month", n == 8 && weq(buf, L"January"));
        n = g(L"en-US", CAL_GREGORIAN, NULL, CAL_ITWODIGITYEARMAX | CAL_RETURN_NUMBER, NULL, 0, &v);
        checkv("calinfoex_number", n == 2 && v == 2049, v);
        n = g(L"en-US", CAL_GREGORIAN, NULL, CAL_SSHORTDATE, NULL, 0, NULL);
        checkv("calinfoex_size", n == 9, n); /* "M/d/yyyy" */
    }
    EnumCalendarInfoExEx_t e = (EnumCalendarInfoExEx_t)k32("EnumCalendarInfoExEx");
    check("enumcalexex_export", e != NULL);
    if (e) {
        BOOL ok = e(cal_cb, L"en-US", ENUM_ALL_CALENDARS, NULL, CAL_ICALINTVALUE, 77);
        check("enumcalexex_calendars", ok && cal_calls == 1 && cal_lp == 77 && weq(cal_first, L"1"));
        cal_calls = 0;
        ok = e(cal_cb, L"en-US", CAL_GREGORIAN, NULL, CAL_SDAYNAME1, 5);
        check("enumcalexex_dayname", ok && cal_calls == 1 && cal_lp == 5 && weq(cal_first, L"Monday"));
        cal_calls = 0;
        ok = e(cal_cb, L"en-US", CAL_GREGORIAN, NULL, CAL_SERASTRING, 5);
        check("enumcalexex_era", ok && cal_calls == 1 && weq(cal_first, L"A.D."));
    }
    EnumTimeFormatsEx_t t = (EnumTimeFormatsEx_t)k32("EnumTimeFormatsEx");
    check("enumtimeex", t && t(time_cb, L"en-US", 0, 1234) && time_calls == 4);
    EnumDateFormatsExEx_t d = (EnumDateFormatsExEx_t)k32("EnumDateFormatsExEx");
    check("enumdateexex", d && d(date_cb, L"en-US", DATE_SHORTDATE, 99) && date_calls == 1);
}

static void test_misc(void)
{
    ResolveLocaleName_t rl = (ResolveLocaleName_t)k32("ResolveLocaleName");
    WCHAR buf[MAX_PATH];
    check("resolvelocale", rl && rl(L"en-us", buf, 85) == 6 && weq(buf, L"en-US"));
    IsNLSDefinedString_t nd = (IsNLSDefinedString_t)k32("IsNLSDefinedString");
    check("nlsdefined_ok", nd && nd(COMPARE_STRING, 0, NULL, L"abc", -1));
    WCHAR lone[2] = {0xD800, 0};
    check("nlsdefined_surrogate", nd && !nd(COMPARE_STRING, 0, NULL, lone, 1));
    GetNLSVersionEx_t nv = (GetNLSVersionEx_t)k32("GetNLSVersionEx");
    NLSVER ver;
    memset(&ver, 0, sizeof ver);
    ver.size = sizeof ver;
    check("nlsversionex", nv && nv(COMPARE_STRING, L"en-US", &ver) && ver.ver != 0 && ver.effective == 0x409);
    NormalizeString_t ns = (NormalizeString_t)k32("NormalizeString");
    check("normalize_size", ns && ns(1, L"abc", -1, NULL, 0) == 4);
    check("normalize_copy", ns && ns(1, L"abc", -1, buf, MAX_PATH) == 4 && weq(buf, L"abc"));
    IsNormalizedString_t isn = (IsNormalizedString_t)k32("IsNormalizedString");
    check("isnormalized", isn && isn(1, L"abc", -1));
    GetTempPath2W_t tp = (GetTempPath2W_t)k32("GetTempPath2W");
    WCHAR t1[MAX_PATH], t2[MAX_PATH];
    DWORD n1 = tp ? tp(MAX_PATH, t1) : 0, n2 = GetTempPathW(MAX_PATH, t2);
    check("temppath2", n1 && n1 == n2 && weq(t1, t2));
    HMODULE cb = LoadLibraryA("combase.dll");
    RoInitialize_t ri = cb ? (RoInitialize_t)GetProcAddress(cb, "RoInitialize") : NULL;
    RoUninitialize_t ru = cb ? (RoUninitialize_t)GetProcAddress(cb, "RoUninitialize") : NULL;
    HRESULT hr = ri ? ri(1 /* RO_INIT_MULTITHREADED */) : E_FAIL;
    checkv("roinitialize", SUCCEEDED(hr) && ru, hr);
    if (ru) ru();
}

/* A function with pushes, a stack allocation, a saved register and a saved xmm register; only its unwind
 * data is used: the probe builds the stack its prolog would have made and unwinds from its body. */
__asm__(".text\n"
        ".globl uw_fn\n"
        ".def uw_fn; .scl 2; .type 32; .endef\n"
        ".seh_proc uw_fn\n"
        "uw_fn:\n"
        "  push %rbx\n"
        "  .seh_pushreg %rbx\n"
        "  push %rsi\n"
        "  .seh_pushreg %rsi\n"
        "  sub $40, %rsp\n"
        "  .seh_stackalloc 40\n"
        "  movaps %xmm6, 16(%rsp)\n"
        "  .seh_savexmm %xmm6, 16\n"
        "  mov %rdi, 0(%rsp)\n"
        "  .seh_savereg %rdi, 0\n"
        "  .seh_endprologue\n"
        "  nop\n"
        ".globl uw_body\n"
        "uw_body:\n"
        "  nop\n"
        "  movaps 16(%rsp), %xmm6\n"
        "  mov 0(%rsp), %rdi\n"
        "  add $40, %rsp\n"
        "  pop %rsi\n"
        "  pop %rbx\n"
        "  ret\n"
        ".seh_endproc\n");
extern char uw_body[];

static void test_ctxptrs(void)
{
    static ULONG64 stk[16] __attribute__((aligned(16)));
    for (int i = 0; i < 16; i++) stk[i] = 0x1111111111111111ull * (i + 1);
    stk[0] = 0xD1D1;                 /* rdi */
    stk[2] = 0x6A6A, stk[3] = 0x6B6B; /* xmm6 */
    stk[5] = 0x5151;                 /* rsi */
    stk[6] = 0xB1B1;                 /* rbx */
    stk[7] = 0x12345678;             /* return address */
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_FULL;
    c.Rip = (ULONG64)uw_body;
    c.Rsp = (ULONG64)stk;
    c.Rbp = 0xBBBB;
    ULONG64 base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
    check("ctxptrs_lookup", rf != NULL);
    if (!rf) return;
    KNONVOLATILE_CONTEXT_POINTERS p;
    static ULONG64 sentinel;
    static M128A xsentinel;
    for (int i = 0; i < 16; i++) p.IntegerContext[i] = &sentinel, p.FloatingContext[i] = &xsentinel;
    void *hd = NULL;
    ULONG64 est = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, rf, &c, &hd, &est, &p);
    check("ctxptrs_regs", c.Rbx == 0xB1B1 && c.Rsi == 0x5151 && c.Rdi == 0xD1D1 && c.Rbp == 0xBBBB);
    check("ctxptrs_xmm", c.Xmm6.Low == 0x6A6A && c.Xmm6.High == 0x6B6B);
    check("ctxptrs_caller", c.Rip == 0x12345678 && c.Rsp == (ULONG64)&stk[8] && est == (ULONG64)stk);
    check("ctxptrs_push", p.IntegerContext[3] == &stk[6] && p.IntegerContext[6] == &stk[5]);
    check("ctxptrs_save", p.IntegerContext[7] == &stk[0]);
    check("ctxptrs_savexmm", p.FloatingContext[6] == (PM128A)&stk[2]);
    check("ctxptrs_untouched", p.IntegerContext[5] == &sentinel && p.IntegerContext[12] == &sentinel &&
                                   p.FloatingContext[7] == &xsentinel);
    /* with no context pointers at all the unwind still works */
    c.Rip = (ULONG64)uw_body;
    c.Rsp = (ULONG64)stk;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, rf, &c, &hd, &est, NULL);
    check("ctxptrs_null", c.Rip == 0x12345678 && c.Rbx == 0xB1B1);
}

void entry(void)
{
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    test_find();
    test_calendar();
    test_misc();
    test_ctxptrs();
    put("failures=");
    putd(fails);
    put("\n");
    ExitProcess(fails ? 1 : 0);
}
