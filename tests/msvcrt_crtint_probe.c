/* Probe for the MSVCR110 CRT internals of runtime/msvcrt_crtint.c: _malloc_crt, _calloc_crt,
 * _realloc_crt, _dupenv_s, _wcslwr_s, tmpnam, _finitef, _HUGE (data), _aligned_msize (after
 * _aligned_malloc), _utime64 (checked with _stat64), _chdir (with GetCurrentDirectoryA), _itoa_s,
 * __crtGetShowWindowMode, __crtIsPackagedApp, the __crtCompareString and __crtLCMapString pairs,
 * the FLS and critical-section wrappers, __crtGetLocaleInfoEx and __crtCreateSymbolicLinkW.
 *
 * The expected values are the documented Win32 / CRT results (errno EINVAL 22, ERANGE 34, ENOENT 2,
 * ENOMEM 12; CSTR_LESS_THAN 1, CSTR_EQUAL 2, CSTR_GREATER_THAN 3). The probe runs in its work
 * directory and expects ANYWIN_CRTINT_SET=hello in its environment (the test script sets it).
 *
 * Built with clang for the mingw target; tests/msvcrt_crtint.sh makes the msvcr110 import library
 * from the undefined symbols and links the exe with mingw gcc. Only the anywin-relinked ELF is run.
 * Prints name=ok|FAIL and failures=N. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = d;
    const unsigned char *q = s;
    while (n--)
        *p++ = *q++;
    return d;
}

#define IMP(ret, name, args) __declspec(dllimport) ret name args
#define ERRNO_ENOENT 2
#define ERRNO_ENOMEM 12
#define ERRNO_EINVAL 22
#define ERRNO_ERANGE 34

IMP(void *, malloc, (size_t));
IMP(void, free, (void *));
IMP(void *, _malloc_crt, (size_t));
IMP(void *, _calloc_crt, (size_t, size_t));
IMP(void *, _realloc_crt, (void *, size_t));
IMP(int, _dupenv_s, (char **, size_t *, const char *));
IMP(int, _wcslwr_s, (WCHAR *, size_t));
IMP(char *, tmpnam, (char *));
IMP(int, _finitef, (float));
__declspec(dllimport) extern double _HUGE;
IMP(void *, _aligned_malloc, (size_t, size_t));
IMP(void, _aligned_free, (void *));
IMP(size_t, _aligned_msize, (void *, size_t, size_t));
IMP(size_t, _msize, (void *));
IMP(int, _utime64, (const char *, void *));
IMP(int, _stat64, (const char *, void *));
IMP(int, _chdir, (const char *));
IMP(int, _itoa_s, (int, char *, size_t, int));
IMP(int, __crtGetShowWindowMode, (void));
IMP(int, __crtIsPackagedApp, (void));
IMP(int, __crtCompareStringW, (const WCHAR *, DWORD, const WCHAR *, int, const WCHAR *, int));
IMP(int, __crtCompareStringA, (const WCHAR *, ULONG_PTR, DWORD, const char *, int, const char *, int, int));
IMP(int, __crtLCMapStringW, (const WCHAR *, DWORD, const WCHAR *, int, WCHAR *, int));
IMP(int, __crtLCMapStringA, (const WCHAR *, ULONG_PTR, DWORD, const char *, int, char *, int, int, BOOL));
IMP(void *, __crtFlsAlloc, (void *));
IMP(BOOL, __crtFlsFree, (DWORD));
IMP(void *, __crtFlsGetValue, (DWORD));
IMP(BOOL, __crtFlsSetValue, (DWORD, void *));
IMP(int, __crtGetLocaleInfoEx, (const WCHAR *, DWORD, WCHAR *, int));
IMP(BOOL, __crtInitializeCriticalSectionEx, (CRITICAL_SECTION *, DWORD, DWORD));
IMP(BYTE, __crtCreateSymbolicLinkW, (const WCHAR *, const WCHAR *, DWORD));
IMP(int *, _errno, (void));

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

static int wstreq(const WCHAR *a, const WCHAR *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static size_t wlen(const WCHAR *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

static int err(void)
{
    return *_errno();
}

static void set_errno(int v)
{
    *_errno() = v;
}

/* the file that _utime64 changes, in the work directory */
static const char tmp_file[] = "crtint_tmp.txt";

static int make_file(const char *name)
{
    HANDLE h = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD w;
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    WriteFile(h, "x", 1, &w, NULL);
    CloseHandle(h);
    return 1;
}

static void test_alloc(void)
{
    char *p = _malloc_crt(64);
    int ok = p != NULL;
    if (ok) {
        for (int i = 0; i < 64; i++)
            p[i] = (char)i;
        ok = p[63] == 63;
    }
    free(p);
    check("_malloc_crt", ok);

    unsigned char *z = _calloc_crt(8, 8);
    ok = z != NULL;
    for (int i = 0; ok && i < 64; i++)
        ok = z[i] == 0;
    free(z);
    check("_calloc_crt", ok);

    set_errno(0);
    /* count * 4 wraps: (SIZE_MAX / 2 + 1) * 4 does not fit a size_t */
    void *ov = _calloc_crt(((size_t)-1) / 2 + 1, 4);
    check("_calloc_crt overflow", ov == NULL && err() == ERRNO_ENOMEM);

    char *r = _malloc_crt(4);
    memcpy(r, "abcd", 4);
    r = _realloc_crt(r, 4000);
    check("_realloc_crt keeps data", r != NULL && r[0] == 'a' && r[3] == 'd');
    free(r);
}

static void test_dupenv(void)
{
    char *buf = NULL;
    size_t len = 99;
    set_errno(0);
    check("_dupenv_s NULL buf", _dupenv_s(NULL, &len, "ANYWIN_CRTINT_SET") == ERRNO_EINVAL);
    check("_dupenv_s NULL name", _dupenv_s(&buf, &len, NULL) == ERRNO_EINVAL && buf == NULL);

    buf = (char *)1;
    len = 99;
    int rc = _dupenv_s(&buf, &len, "ANYWIN_CRTINT_UNSET_VARIABLE");
    check("_dupenv_s unset", rc == 0 && buf == NULL && len == 0);

    buf = NULL;
    rc = _dupenv_s(&buf, NULL, "ANYWIN_CRTINT_SET");
    check("_dupenv_s set, no length", rc == 0 && buf != NULL && streq(buf, "hello"));
    free(buf);

    buf = NULL;
    len = 0;
    rc = _dupenv_s(&buf, &len, "ANYWIN_CRTINT_SET");
    check("_dupenv_s set", rc == 0 && buf != NULL && streq(buf, "hello") && len == 6);
    free(buf);
}

static void test_wcslwr(void)
{
    WCHAR s[8] = { 'A', 'B', 'C', 0 };
    check("_wcslwr_s lowers", _wcslwr_s(s, 8) == 0 && wstreq(s, L"abc"));

    WCHAR t[4] = { 'A', 'B', 'C', 'D' };
    int rc = _wcslwr_s(t, 4);
    check("_wcslwr_s unterminated", rc == ERRNO_EINVAL && t[0] == 0);

    check("_wcslwr_s NULL", _wcslwr_s(NULL, 4) == ERRNO_EINVAL);
    WCHAR u[2] = { 'A', 0 };
    check("_wcslwr_s size 0", _wcslwr_s(u, 0) == ERRNO_EINVAL);
}

static void test_tmpnam(void)
{
    char *a = tmpnam(NULL);
    int ok = a != NULL && a[0] == '\\' && a[1] == 's';
    /* "\s" then base-32 digits, a dot, the counter */
    const char *p = a ? a + 2 : "";
    int digits = 0;
    while (ok && *p && *p != '.') {
        ok = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'v');
        p++;
        digits++;
    }
    ok = ok && digits > 0 && *p == '.' && p[1] >= '0' && p[1] <= '9';
    ok = ok && a && GetFileAttributesA(a) == INVALID_FILE_ATTRIBUTES;
    check("tmpnam(NULL) form", ok);

    char buf[260];
    char *b = tmpnam(buf);
    check("tmpnam(buf) fills buf", b == buf && buf[0] == '\\' && buf[1] == 's');
    check("tmpnam names differ", a && streq(a, buf) == 0);
}

static void test_math(void)
{
    union {
        unsigned u;
        float f;
    } inf = { 0x7f800000u }, nan = { 0x7fc00000u };
    check("_finitef finite", _finitef(1.5f) != 0 && _finitef(0.0f) != 0);
    check("_finitef inf/nan", _finitef(inf.f) == 0 && _finitef(nan.f) == 0);
    check("_HUGE is infinity", _HUGE > 1.7976931348623157e308 && _HUGE == _HUGE * 2.0);
}

static void test_aligned(void)
{
    void *p = _aligned_malloc(100, 64);
    check("_aligned_malloc", p != NULL && ((uintptr_t)p & 63) == 0);
    if (p) {
        size_t s = _aligned_msize(p, 64, 0);
        check("_aligned_msize >= request", s >= 100 && s == _msize(p));
        set_errno(0);
        check("_aligned_msize bad alignment", _aligned_msize(p, 3, 0) == (size_t)-1 && err() == ERRNO_EINVAL);
        check("_aligned_msize unaligned offset", _aligned_msize(p, 64, 8) == (size_t)-1);
        check("_aligned_msize NULL", _aligned_msize(NULL, 64, 0) == (size_t)-1);
        _aligned_free(p);
    }
}

static uint64_t stat_mtime(const char *name, int64_t *atime)
{
    unsigned char st[64];
    memset(st, 0, sizeof st);
    if (_stat64(name, st) != 0)
        return (uint64_t)-1;
    if (atime)
        *atime = *(int64_t *)(st + 32);
    return *(uint64_t *)(st + 40);
}

static void test_utime(void)
{
    struct {
        int64_t actime, modtime;
    } t;
    check("make utime file", make_file(tmp_file));
    t.actime = t.modtime = 1000000000;
    check("_utime64 with times", _utime64(tmp_file, &t) == 0);
    int64_t at = 0;
    uint64_t mt = stat_mtime(tmp_file, &at);
    check("_utime64 sets mtime", mt == 1000000000u && at == 1000000000);
    check("_utime64 NULL is now", _utime64(tmp_file, NULL) == 0 && stat_mtime(tmp_file, NULL) > 1700000000u);
    set_errno(0);
    check("_utime64 missing file", _utime64("crtint_missing.txt", NULL) == -1 && err() == ERRNO_ENOENT);
    check("_utime64 NULL path", _utime64(NULL, NULL) == -1 && err() == ERRNO_EINVAL);
}

static int ends_with(const char *s, const char *suffix)
{
    size_t n = 0, m = 0;
    while (s[n])
        n++;
    while (suffix[m])
        m++;
    if (m > n)
        return 0;
    return streq(s + (n - m), suffix);
}

static void test_chdir(void)
{
    char before[260] = { 0 }, now[260] = { 0 };
    GetCurrentDirectoryA(sizeof before, before);
    CreateDirectoryA("crtint_dir", NULL);
    check("_chdir into a directory", _chdir("crtint_dir") == 0);
    GetCurrentDirectoryA(sizeof now, now);
    check("_chdir changes the current directory", ends_with(now, "crtint_dir"));
    check("_chdir up", _chdir("..") == 0);
    GetCurrentDirectoryA(sizeof now, now);
    check("_chdir back", streq(now, before));
    set_errno(0);
    check("_chdir missing directory", _chdir("crtint_no_such_dir") == -1 && err() == ERRNO_ENOENT);
    check("_chdir NULL", _chdir(NULL) == -1 && err() == ERRNO_EINVAL);
    RemoveDirectoryA("crtint_dir");
}

static void test_itoa(void)
{
    char b[40];
    check("_itoa_s hex", _itoa_s(255, b, sizeof b, 16) == 0 && streq(b, "ff"));
    check("_itoa_s binary", _itoa_s(255, b, sizeof b, 2) == 0 && streq(b, "11111111"));
    check("_itoa_s negative decimal", _itoa_s(-255, b, sizeof b, 10) == 0 && streq(b, "-255"));
    check("_itoa_s negative hex shows the bits", _itoa_s(-1, b, sizeof b, 16) == 0 && streq(b, "ffffffff"));
    check("_itoa_s INT_MIN", _itoa_s(-2147483647 - 1, b, sizeof b, 10) == 0 && streq(b, "-2147483648"));
    check("_itoa_s base 36", _itoa_s(35, b, sizeof b, 36) == 0 && streq(b, "z"));
    check("_itoa_s zero", _itoa_s(0, b, sizeof b, 10) == 0 && streq(b, "0"));
    b[0] = 'X';
    check("_itoa_s bad radix", _itoa_s(1, b, sizeof b, 1) == ERRNO_EINVAL && b[0] == 0);
    b[0] = 'X';
    check("_itoa_s too small", _itoa_s(12345, b, 5, 10) == ERRNO_ERANGE && b[0] == 0);
    check("_itoa_s exact fit", _itoa_s(12345, b, 6, 10) == 0 && streq(b, "12345"));
    check("_itoa_s NULL buffer", _itoa_s(1, NULL, 4, 10) == ERRNO_EINVAL);
    check("_itoa_s zero size", _itoa_s(1, b, 0, 10) == ERRNO_EINVAL);
}

static void test_startup(void)
{
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    GetStartupInfoA(&si);
    int want = (si.dwFlags & STARTF_USESHOWWINDOW) ? si.wShowWindow : 10;
    check("__crtGetShowWindowMode", __crtGetShowWindowMode() == want);
    check("__crtIsPackagedApp is FALSE", __crtIsPackagedApp() == 0);
}

static void test_compare(void)
{
    check("__crtCompareStringW less", __crtCompareStringW(NULL, 0, L"apple", 5, L"banana", 6) == 1);
    check("__crtCompareStringW greater", __crtCompareStringW(NULL, 0, L"b", 1, L"a", 1) == 3);
    check("__crtCompareStringW ignore case", __crtCompareStringW(NULL, 1, L"ABC", 3, L"abc", 3) == 2);
    check("__crtCompareStringA ignore case, counts",
          __crtCompareStringA(NULL, 0, 1, "ABCdef", 3, "abcxyz", 3, 0) == 2);
    check("__crtCompareStringA less, terminated",
          __crtCompareStringA(NULL, 0, 0, "apple", -1, "banana", -1, 0) == 1);
    check("__crtCompareStringA NULL string", __crtCompareStringA(NULL, 0, 0, NULL, 1, "a", 1, 0) == 0);
}

static void test_lcmap(void)
{
    WCHAR src[4] = { 'a', 'b', 'c', 0 }, dst[8] = { 0 };
    check("__crtLCMapStringW upper", __crtLCMapStringW(NULL, 0x200, src, 3, dst, 8) == 3 &&
                                         dst[0] == 'A' && dst[1] == 'B' && dst[2] == 'C');
    WCHAR xyz[4] = { 'X', 'Y', 'Z', 0 };
    check("__crtLCMapStringW size query", __crtLCMapStringW(NULL, 0x100, xyz, 3, NULL, 0) == 3);

    char a[8] = { 0 };
    check("__crtLCMapStringA upper, terminated", __crtLCMapStringA(NULL, 0, 0x200, "abc", -1, a, 8, 0, FALSE) == 4 &&
                                                     streq(a, "ABC"));
    char b[8] = { 0 };
    check("__crtLCMapStringA upper, counted", __crtLCMapStringA(NULL, 0, 0x200, "abcdef", 3, b, 8, 0, FALSE) == 3 &&
                                                  b[0] == 'A' && b[1] == 'B' && b[2] == 'C');
    check("__crtLCMapStringA size query", __crtLCMapStringA(NULL, 0, 0x200, "abc", -1, NULL, 0, 0, FALSE) == 4);
    check("__crtLCMapStringA NULL source", __crtLCMapStringA(NULL, 0, 0x200, NULL, 3, b, 8, 0, FALSE) == 0);
    char small[2] = { 0 };
    check("__crtLCMapStringA buffer too small", __crtLCMapStringA(NULL, 0, 0x200, "abc", -1, small, 2, 0, FALSE) == 0);
}

static void test_fls_cs(void)
{
    DWORD idx = (DWORD)(uintptr_t)__crtFlsAlloc(NULL);
    check("__crtFlsAlloc", idx != 0xffffffffu);
    check("__crtFlsSetValue", __crtFlsSetValue(idx, (void *)0x1234) != 0);
    check("__crtFlsGetValue", __crtFlsGetValue(idx) == (void *)0x1234);
    check("__crtFlsFree", __crtFlsFree(idx) != 0);

    CRITICAL_SECTION cs;
    memset(&cs, 0, sizeof cs);
    check("__crtInitializeCriticalSectionEx", __crtInitializeCriticalSectionEx(&cs, 4000, 0) != 0);
    EnterCriticalSection(&cs);
    LeaveCriticalSection(&cs);
    DeleteCriticalSection(&cs);
}

static void test_locale_link(void)
{
    WCHAR buf[8] = { 0 };
    int n = __crtGetLocaleInfoEx(L"en-US", 0x59 /* LOCALE_SISO639LANGNAME */, buf, 8);
    check("__crtGetLocaleInfoEx ISO 639 name", n == 3 && wstreq(buf, L"en"));

    CreateFileA("crtint_link_target.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    BYTE ok = __crtCreateSymbolicLinkW(L"crtint_link.txt", L"crtint_link_target.txt", 0);
    check("__crtCreateSymbolicLinkW", ok != 0 && GetFileAttributesA("crtint_link.txt") != INVALID_FILE_ATTRIBUTES);
    DeleteFileA("crtint_link.txt");
    DeleteFileA("crtint_link_target.txt");
}

void entry(void)
{
    char num[16];
    int n = failures, i = 0;
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    test_alloc();
    test_dupenv();
    test_wcslwr();
    test_tmpnam();
    test_math();
    test_aligned();
    test_utime();
    test_chdir();
    test_itoa();
    test_startup();
    test_compare();
    test_lcmap();
    test_fls_cs();
    test_locale_link();
    n = failures;
    do {
        num[i++] = (char)('0' + n % 10);
        n /= 10;
    } while (n && i < 15);
    put("failures=");
    while (i)
        put((char[2]){ num[--i], 0 });
    put("\n");
    ExitProcess(failures ? 1 : 0);
}
