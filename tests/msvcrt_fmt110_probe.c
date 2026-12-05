/* Probe for the MSVCR110 printf/scanf exports: vswprintf_s, _vswprintf_c_l, _vsnprintf_s,
 * _snprintf_s, _vscprintf, _vsnprintf_l, _vsprintf_l, sscanf_s, _sscanf_s_l, swscanf, swscanf_s and
 * fscanf. The expected values were taken from the genuine msvcr110.dll 11.0.51106.1 (differential
 * run with an invalid-parameter handler installed): return values, errno (EINVAL 22, ERANGE 34),
 * terminators and the buffer contents that the CRT defines.
 *
 * Built with clang for the mingw target; tests/msvcrt_fmt110.sh makes the msvcr110 import library
 * from the undefined symbols and links the exe with mingw gcc. Only the anywin-relinked ELF is run.
 * Prints name=ok|FAIL and failures=N. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stddef.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }

__declspec(dllimport) int vswprintf_s(wchar_t *, size_t, const wchar_t *, va_list);
__declspec(dllimport) int _vswprintf_c_l(wchar_t *, size_t, const wchar_t *, void *, va_list);
__declspec(dllimport) int _vsnprintf_s(char *, size_t, size_t, const char *, va_list);
__declspec(dllimport) int _snprintf_s(char *, size_t, size_t, const char *, ...);
__declspec(dllimport) int _vscprintf(const char *, va_list);
__declspec(dllimport) int _vsnprintf_l(char *, size_t, const char *, void *, va_list);
__declspec(dllimport) int _vsprintf_l(char *, const char *, void *, va_list);
__declspec(dllimport) int sscanf_s(const char *, const char *, ...);
__declspec(dllimport) int _sscanf_s_l(const char *, const char *, void *, ...);
__declspec(dllimport) int swscanf(const wchar_t *, const wchar_t *, ...);
__declspec(dllimport) int swscanf_s(const wchar_t *, const wchar_t *, ...);
__declspec(dllimport) void *fopen(const char *, const char *);
__declspec(dllimport) int fclose(void *);
__declspec(dllimport) int fputs(const char *, void *);
__declspec(dllimport) int fscanf(void *, const char *, ...);
__declspec(dllimport) int *_errno(void);

#define EINVAL_ 22
#define ERANGE_ 34

static HANDLE out;
static int failures;

static void put(const char *s)
{
    DWORD w;
    size_t n = 0;
    while (s[n])
        n++;
    WriteFile(out, s, (DWORD)n, &w, NULL);
}

static void check(const char *name, int ok)
{
    put(name);
    put(ok ? "=ok\n" : "=FAIL\n");
    if (!ok)
        failures++;
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int wstreq(const wchar_t *a, const wchar_t *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* a wide buffer holds exactly the narrow ASCII text s, terminated */
static int wis(const wchar_t *w, const char *s)
{
    while (*s) {
        if (*w != (wchar_t)(unsigned char)*s)
            return 0;
        w++;
        s++;
    }
    return *w == 0;
}

static int errno_is(int e) { return *_errno() == e; }

/* wrappers: the MS ABI va_list is passed on from a variadic function */
static int W_vs(wchar_t *b, size_t n, const wchar_t *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = vswprintf_s(b, n, f, ap);
    va_end(ap);
    return r;
}

static int W_c(wchar_t *b, size_t n, const wchar_t *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = _vswprintf_c_l(b, n, f, NULL, ap);
    va_end(ap);
    return r;
}

static int N_s(char *b, size_t sz, size_t c, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = _vsnprintf_s(b, sz, c, f, ap);
    va_end(ap);
    return r;
}

static int N_l(char *b, size_t n, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = _vsnprintf_l(b, n, f, NULL, ap);
    va_end(ap);
    return r;
}

static int N_p(char *b, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = _vsprintf_l(b, f, NULL, ap);
    va_end(ap);
    return r;
}

static int N_cnt(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int r = _vscprintf(f, ap);
    va_end(ap);
    return r;
}

static void test_vswprintf_s(void)
{
    wchar_t b[32];
    int r;

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_vs(b, 7, L"%s", L"abcdef");
    check("vswprintf_s_fits", r == 6 && wis(b, "abcdef") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_vs(b, 6, L"%s", L"abcdef");
    check("vswprintf_s_overflow_ret", r == -1 && errno_is(ERANGE_));
    check("vswprintf_s_overflow_buf", b[0] == 0);

    b[0] = 0x55;
    *_errno() = 0;
    r = W_vs(b, 3, L"%s", L"abcdef");
    check("vswprintf_s_small", r == -1 && b[0] == 0 && errno_is(ERANGE_));

    *_errno() = 0;
    r = W_vs(NULL, 4, L"x", 0);
    check("vswprintf_s_null_buf", r == -1 && errno_is(EINVAL_));

    b[0] = 1;
    *_errno() = 0;
    r = W_vs(b, 0, L"x");
    check("vswprintf_s_count0", r == -1 && errno_is(EINVAL_) && b[0] == 1);

    *_errno() = 0;
    r = W_vs(b, 4, NULL);
    check("vswprintf_s_null_fmt", r == -1 && errno_is(EINVAL_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_vs(b, 32, L"x=%d s=%s S=%S", 42, L"wide", "narrow");
    check("vswprintf_s_mixed", r == 20 && wstreq(b, L"x=42 s=wide S=narrow") && errno_is(0));
}

static void test_vswprintf_c_l(void)
{
    wchar_t b[16];
    int r;

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_c(b, 7, L"abcdef");
    check("vswprintf_c_fits", r == 6 && wis(b, "abcdef") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_c(b, 6, L"abcdef");
    check("vswprintf_c_cut_ret", r == -1 && errno_is(ERANGE_));
    check("vswprintf_c_cut_buf", wis(b, "abcde"));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_c(b, 3, L"abcdef");
    check("vswprintf_c_cut3", r == -1 && errno_is(ERANGE_) && wis(b, "ab"));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_c(b, 1, L"abcdef");
    check("vswprintf_c_cut1", r == -1 && errno_is(ERANGE_) && b[0] == 0);

    *_errno() = 0;
    r = W_c(NULL, 0, L"abcdef");
    check("vswprintf_c_measure", r == 6 && errno_is(0));

    *_errno() = 0;
    r = W_c(NULL, 4, L"x");
    check("vswprintf_c_null_buf", r == -1 && errno_is(EINVAL_));

    *_errno() = 0;
    r = W_c(b, 4, NULL);
    check("vswprintf_c_null_fmt", r == -1 && errno_is(EINVAL_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = W_c(b, 8, L"%S", "narrow");
    check("vswprintf_c_narrow_S", r == 6 && wis(b, "narrow") && errno_is(0));
}

static void test_snprintf_s(void)
{
    char b[16];
    int r;

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 10, (size_t)-1, "abcdef");
    check("vsnprintf_s_fits", r == 6 && streq(b, "abcdef") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 4, (size_t)-1, "abcdef");
    check("vsnprintf_s_trunc_ret", r == -1 && streq(b, "abc") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 4, 2, "abcdef");
    check("vsnprintf_s_count2", r == -1 && streq(b, "ab") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 4, 5, "abcdef");
    check("vsnprintf_s_size_small", r == -1 && b[0] == 0 && errno_is(ERANGE_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 10, 6, "abcdef");
    check("vsnprintf_s_count6", r == 6 && streq(b, "abcdef"));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 10, 3, "abcdef");
    check("vsnprintf_s_count3", r == -1 && streq(b, "abc"));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 6, 6, "abcdef");
    check("vsnprintf_s_exact_size", r == -1 && b[0] == 0 && errno_is(ERANGE_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 7, 6, "abcdef");
    check("vsnprintf_s_size7_count6", r == 6 && streq(b, "abcdef"));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_s(b, 3, (size_t)-1, "abc");
    check("vsnprintf_s_size3_trunc", r == -1 && streq(b, "ab") && errno_is(0));

    *_errno() = 0;
    r = N_s(b, 0, (size_t)-1, "abc");
    check("vsnprintf_s_size0", r == -1 && errno_is(EINVAL_));

    *_errno() = 0;
    r = N_s(b, 4, (size_t)-1, NULL);
    check("vsnprintf_s_null_fmt", r == -1 && errno_is(EINVAL_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = _snprintf_s(b, 10, (size_t)-1, "v=%d s=%s", 9, "xy");
    check("snprintf_s_fits", r == 8 && streq(b, "v=9 s=xy") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = _snprintf_s(b, 5, (size_t)-1, "v=%d s=%s", 9, "xy");
    check("snprintf_s_trunc", r == -1 && streq(b, "v=9 ") && errno_is(0));
}

static void test_vscprintf_and_l(void)
{
    char b[16];
    int r;

    r = N_cnt("abc%d%s", 12345, "xy");
    check("vscprintf_len", r == 10);

    r = N_cnt("");
    check("vscprintf_empty", r == 0);

    *_errno() = 0;
    r = N_cnt(NULL);
    check("vscprintf_null", r == -1 && errno_is(EINVAL_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_l(b, 6, "abcdef");
    check("vsnprintf_l_exact", r == 6 && b[0] == 'a' && b[5] == 'f' && b[6] == 0x55 && errno_is(ERANGE_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_l(b, 7, "abcdef");
    check("vsnprintf_l_fits", r == 6 && streq(b, "abcdef") && errno_is(0));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_l(b, 3, "abcdef");
    check("vsnprintf_l_cut", r == -1 && b[0] == 'a' && b[2] == 'c' && b[3] == 0x55 && errno_is(ERANGE_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_l(b, 2, "ab");
    check("vsnprintf_l_exact2", r == 2 && b[1] == 'b' && b[2] == 0x55 && errno_is(ERANGE_));

    memset(b, 0x55, sizeof b);
    *_errno() = 0;
    r = N_l(b, 1, "");
    check("vsnprintf_l_empty_fits", r == 0 && b[0] == 0 && errno_is(0));

    *_errno() = 0;
    r = N_l(b, 3, NULL);
    check("vsnprintf_l_null_fmt", r == -1 && errno_is(EINVAL_));

    *_errno() = 0;
    r = N_l(NULL, 3, "abc");
    check("vsnprintf_l_null_buf", r == -1 && errno_is(EINVAL_));

    memset(b, 0x55, sizeof b);
    r = N_p(b, "q=%d", 77);
    check("vsprintf_l", r == 4 && streq(b, "q=77"));
}

static void test_sscanf_s(void)
{
    int a = 0, r;
    char s[16];
    double d = 0;

    memset(s, 0x55, sizeof s);
    r = sscanf_s("12 hello 3.5", "%d %s %lf", &a, s, (unsigned)sizeof s, &d);
    check("sscanf_s_three", r == 3 && a == 12 && streq(s, "hello") && d > 3.49 && d < 3.51);

    memset(s, 0x55, sizeof s);
    a = -1;
    r = sscanf_s("12 hello", "%d %s", &a, s, (unsigned)3);
    check("sscanf_s_small_buf", r == 1 && a == 12 && s[0] == 0);

    memset(s, 0x55, sizeof s);
    r = sscanf_s("hello", "%s", s, (unsigned)6);
    check("sscanf_s_exact", r == 1 && streq(s, "hello"));

    memset(s, 0x55, sizeof s);
    r = sscanf_s("hello", "%s", s, (unsigned)5);
    check("sscanf_s_five_for_hello", r == 0 && s[0] == 0);

    char c = 0;
    r = sscanf_s("xyz", "%c", &c, (unsigned)1);
    check("sscanf_s_char", r == 1 && c == 'x');

    memset(s, 0x55, sizeof s);
    r = sscanf_s("abcd", "%[a-c]", s, (unsigned)16);
    check("sscanf_s_set", r == 1 && streq(s, "abc"));

    memset(s, 0x55, sizeof s);
    r = sscanf_s("abcd", "%[a-c]", s, (unsigned)2);
    check("sscanf_s_set_small", r == 0 && s[0] == 0);

    a = 0;
    r = _sscanf_s_l("42", "%d", NULL, &a);
    check("sscanf_s_l", r == 1 && a == 42);

    r = sscanf_s("", "%d", &a);
    check("sscanf_s_empty", r == -1);

    r = sscanf_s("x", "%d", &a);
    check("sscanf_s_nomatch", r == 0);
}

static void test_swscanf(void)
{
    wchar_t ws[16];
    int a = 0, r;
    double d = 0;

    memset(ws, 0x55, sizeof ws);
    ws[15] = 0;
    r = swscanf(L"7 xyz 2.5", L"%d %s %lf", &a, ws, &d);
    check("swscanf_wide_s", r == 3 && a == 7 && wis(ws, "xyz") && d > 2.49 && d < 2.51);

    memset(ws, 0x55, sizeof ws);
    r = swscanf(L"7 xyz", L"%d %S", &a, ws);
    check("swscanf_narrow_S", r == 2 && ws[0] == 0x7978 && ws[1] == 0x7a);

    memset(ws, 0x55, sizeof ws);
    a = 0;
    r = swscanf_s(L"7 xyz", L"%d %s", &a, ws, (unsigned)16);
    check("swscanf_s_fits", r == 2 && a == 7 && wis(ws, "xyz"));

    memset(ws, 0x55, sizeof ws);
    a = 0;
    r = swscanf_s(L"7 xyz", L"%d %s", &a, ws, (unsigned)3);
    check("swscanf_s_small", r == 1 && a == 7 && ws[0] == 0);
}

static void test_fscanf(void)
{
    void *f = fopen("fmt110_probe_tmp.txt", "w");
    fputs("41 word 0x1f\n", f);
    fclose(f);
    f = fopen("fmt110_probe_tmp.txt", "r");
    int a = 0, b = 0, r;
    char s[16];
    memset(s, 0x55, sizeof s);
    r = fscanf(f, "%d %s %x", &a, s, &b);
    check("fscanf_file", r == 3 && a == 41 && streq(s, "word") && b == 31);
    fclose(f);
}

int entry(void)
{
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    test_vswprintf_s();
    test_vswprintf_c_l();
    test_snprintf_s();
    test_vscprintf_and_l();
    test_sscanf_s();
    test_swscanf();
    test_fscanf();
    put("failures=");
    char d[12];
    int n = failures, k = 0;
    do {
        d[k++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (k)
        put((char[2]){d[--k], 0});
    put("\n");
    ExitProcess(failures ? 1 : 0);
    return 0;
}
