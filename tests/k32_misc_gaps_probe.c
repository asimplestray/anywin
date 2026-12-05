/* kernel32 / msvcrt exports that were missing ("not implemented (stubbed)" in the relink log), checked on
 * both architectures: OpenEventW (and OpenEventA) against CreateEventW names, GetStringTypeExW, the XState
 * and CONTEXT helpers (GetEnabledXStateFeatures, InitializeContext, InitializeContext2, Get/SetXStateFeaturesMask,
 * LocateXStateFeature), the UCRT integer-to-wide conversions (_itow_s, _ltow_s, _i64tow_s, _ui64tow_s, _ultow_s),
 * _wcserror, _putws, _flushall, _isnanf and _copysignf.
 * Prints "ok/FAIL <name>" and "done fails=N". */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winnls.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <errno.h>
#include <stdint.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

typedef int(__cdecl *itow_s_fn)(int, wchar_t *, size_t, int);
typedef int(__cdecl *ltow_s_fn)(long, wchar_t *, size_t, int);
typedef int(__cdecl *i64tow_s_fn)(__int64, wchar_t *, size_t, int);
typedef int(__cdecl *ui64tow_s_fn)(unsigned __int64, wchar_t *, size_t, int);
typedef int(__cdecl *ultow_s_fn)(unsigned long, wchar_t *, size_t, int);
typedef wchar_t *(__cdecl *wcserror_fn)(int);
typedef int(__cdecl *putws_fn)(const wchar_t *);
typedef int(__cdecl *flushall_fn)(void);
typedef int(__cdecl *isnanf_fn)(float);
typedef float(__cdecl *copysignf_fn)(float, float);

static void *crt_fn(const char *name)
{
    static HMODULE m;
    if (!m)
        m = GetModuleHandleA("msvcrt.dll");
    if (!m)
        m = LoadLibraryA("msvcrt.dll");
    return m ? (void *)GetProcAddress(m, name) : NULL;
}

int main(void)
{
    /* ---- OpenEventW / OpenEventA ---- */
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, L"aw_test_evt");
    CHECK("CreateEventW named", ev != NULL);
    SetLastError(0);
    HANDLE opened = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, L"aw_test_evt");
    CHECK("OpenEventW finds the named event", opened != NULL && GetLastError() == 0);
    if (opened && ev) {
        CHECK("wait on original not signaled", WaitForSingleObject(ev, 0) == WAIT_TIMEOUT);
        CHECK("SetEvent through the opened handle", SetEvent(opened));
        CHECK("original signaled by the opened handle", WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
    }
    SetLastError(0);
    CHECK("OpenEventW unknown name fails", OpenEventW(SYNCHRONIZE, FALSE, L"aw_no_such_evt") == NULL &&
                                               GetLastError() == ERROR_FILE_NOT_FOUND);
    SetLastError(0);
    CHECK("OpenEventW NULL name is invalid", OpenEventW(SYNCHRONIZE, FALSE, NULL) == NULL &&
                                                 GetLastError() == ERROR_INVALID_PARAMETER);
    HANDLE opened_a = OpenEventA(SYNCHRONIZE, FALSE, "aw_test_evt");
    CHECK("OpenEventA finds the named event", opened_a != NULL);
    if (opened_a)
        CloseHandle(opened_a);
    SetLastError(0);
    CHECK("OpenEventA NULL name is invalid", OpenEventA(SYNCHRONIZE, FALSE, NULL) == NULL &&
                                                 GetLastError() == ERROR_INVALID_PARAMETER);
    if (opened)
        CloseHandle(opened);
    if (ev)
        CloseHandle(ev);
    SetLastError(0);
    CHECK("name gone after the last handle closed", OpenEventW(SYNCHRONIZE, FALSE, L"aw_test_evt") == NULL &&
                                                        GetLastError() == ERROR_FILE_NOT_FOUND);

    /* ---- GetStringTypeExW forwards to GetStringTypeW ---- */
    WORD t1[3] = {0, 0, 0}, t2[3] = {0, 0, 0};
    BOOL ok1 = GetStringTypeW(CT_CTYPE1, L"A1 ", 3, t1);
    BOOL ok2 = GetStringTypeExW(MAKELCID(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), SORT_DEFAULT), CT_CTYPE1,
                                L"A1 ", 3, t2);
    CHECK("GetStringTypeExW ok", ok2);
    CHECK("GetStringTypeExW classes match GetStringTypeW", ok1 && ok2 && !memcmp(t1, t2, sizeof t1));
    CHECK("GetStringTypeExW upper/digit/space", ok2 && (t2[0] & C1_UPPER) && (t2[1] & C1_DIGIT) && (t2[2] & C1_SPACE));
    SetLastError(0);
    CHECK("GetStringTypeExW NULL source fails", !GetStringTypeExW(0, CT_CTYPE1, NULL, 1, t2));

    /* ---- XState and CONTEXT ---- */
    DWORD64 xs = GetEnabledXStateFeatures();
    CHECK("GetEnabledXStateFeatures has x87 and SSE", (xs & 3) == 3);

    /* the XSTATE request bit is 0x40 on both architectures */
    DWORD cflags = CONTEXT_FULL;
    DWORD xflags = CONTEXT_FULL | 0x40;
    DWORD need = 0;
    PCONTEXT ctx = NULL;
    SetLastError(0);
    CHECK("InitializeContext NULL buffer reports a length",
          !InitializeContext(NULL, cflags, &ctx, &need) && GetLastError() == ERROR_INSUFFICIENT_BUFFER &&
              need == sizeof(CONTEXT) + 15);
    char *buf = malloc(need + 16);
    DWORD len = need;
    SetLastError(0);
    CHECK("InitializeContext with the reported length", InitializeContext(buf, cflags, &ctx, &len));
    CHECK("context is 16-byte aligned and inside the buffer",
          ctx && ((uintptr_t)ctx & 15) == 0 && (char *)ctx >= buf && (char *)ctx + sizeof(CONTEXT) <= buf + need);
    CHECK("ContextFlags stored", ctx && ctx->ContextFlags == cflags);
    DWORD short_len = sizeof(CONTEXT) - 1;
    SetLastError(0);
    CHECK("InitializeContext too short fails with 122",
          !InitializeContext(buf, cflags, &ctx, &short_len) && GetLastError() == ERROR_INSUFFICIENT_BUFFER &&
              short_len == sizeof(CONTEXT) + 15);
    SetLastError(0);
    CHECK("InitializeContext with CONTEXT_XSTATE is not supported",
          !InitializeContext(buf, xflags, &ctx, &len) && GetLastError() == ERROR_NOT_SUPPORTED);
    len = need;
    SetLastError(0);
    CHECK("InitializeContext2 legacy mask", InitializeContext2(buf, cflags, &ctx, &len, XSTATE_MASK_LEGACY));
    len = need;
    SetLastError(0);
    CHECK("InitializeContext2 with a feature mask is not supported",
          !InitializeContext2(buf, cflags, &ctx, &len, 4) && GetLastError() == ERROR_NOT_SUPPORTED);
    ctx = NULL;
    len = need;
    InitializeContext(buf, cflags, &ctx, &len);
    SetLastError(0);
    CHECK("SetXStateFeaturesMask legacy", SetXStateFeaturesMask(ctx, 0x3));
    SetLastError(0);
    CHECK("SetXStateFeaturesMask with AVX is not supported",
          !SetXStateFeaturesMask(ctx, 0x7) && GetLastError() == ERROR_NOT_SUPPORTED);
    DWORD64 mask = 0;
    CHECK("GetXStateFeaturesMask", GetXStateFeaturesMask(ctx, &mask) && (mask & 3) == 3);
    SetLastError(0);
    CHECK("GetXStateFeaturesMask NULL mask is invalid",
          !GetXStateFeaturesMask(ctx, NULL) && GetLastError() == ERROR_INVALID_PARAMETER);
    DWORD flen = 99;
    CHECK("LocateXStateFeature finds no feature", LocateXStateFeature(ctx, 2, &flen) == NULL);
    free(buf);

    /* ---- UCRT wide integer conversions ---- */
    wchar_t wb[40];
    itow_s_fn itow_s = (itow_s_fn)crt_fn("_itow_s");
    ltow_s_fn ltow_s = (ltow_s_fn)crt_fn("_ltow_s");
    i64tow_s_fn i64tow_s = (i64tow_s_fn)crt_fn("_i64tow_s");
    ui64tow_s_fn ui64tow_s = (ui64tow_s_fn)crt_fn("_ui64tow_s");
    ultow_s_fn ultow_s = (ultow_s_fn)crt_fn("_ultow_s");
    wcserror_fn wcserror = (wcserror_fn)crt_fn("_wcserror");
    putws_fn putws = (putws_fn)crt_fn("_putws");
    flushall_fn flushall = (flushall_fn)crt_fn("_flushall");
    isnanf_fn isnanf_ = (isnanf_fn)crt_fn("_isnanf");
    copysignf_fn copysignf_ = (copysignf_fn)crt_fn("_copysignf");

    CHECK("_itow_s -42 radix 10", itow_s && itow_s(-42, wb, 16, 10) == 0 && !wcscmp(wb, L"-42"));
    CHECK("_itow_s 255 radix 16", itow_s && itow_s(255, wb, 16, 16) == 0 && !wcscmp(wb, L"ff"));
    CHECK("_itow_s -1 radix 16 shows the 32-bit pattern",
          itow_s && itow_s(-1, wb, 16, 16) == 0 && !wcscmp(wb, L"ffffffff"));
    CHECK("_itow_s INT_MIN", itow_s && itow_s(-2147483647 - 1, wb, 40, 10) == 0 && !wcscmp(wb, L"-2147483648"));
    CHECK("_itow_s too small gives ERANGE and empties the buffer",
          itow_s && itow_s(12345, wb, 4, 10) == ERANGE && wb[0] == 0);
    CHECK("_itow_s NULL buffer is EINVAL", itow_s && itow_s(1, NULL, 16, 10) == EINVAL);
    wb[0] = 'x';
    CHECK("_itow_s bad radix gives EINVAL and empties the buffer",
          itow_s && itow_s(1, wb, 16, 1) == EINVAL && wb[0] == 0);
    CHECK("_ltow_s -7 radix 10", ltow_s && ltow_s(-7, wb, 16, 10) == 0 && !wcscmp(wb, L"-7"));
    CHECK("_ltow_s too small gives ERANGE", ltow_s && ltow_s(100, wb, 3, 10) == ERANGE && wb[0] == 0);
    CHECK("_i64tow_s -9000000000", i64tow_s && i64tow_s(-9000000000LL, wb, 40, 10) == 0 &&
                                       !wcscmp(wb, L"-9000000000"));
    CHECK("_ui64tow_s max", ui64tow_s && ui64tow_s(18446744073709551615ULL, wb, 40, 10) == 0 &&
                                !wcscmp(wb, L"18446744073709551615"));
    CHECK("_ultow_s max 32-bit", ultow_s && ultow_s(4294967295UL, wb, 40, 10) == 0 && !wcscmp(wb, L"4294967295"));
    CHECK("_ultow_s radix 2", ultow_s && ultow_s(5, wb, 40, 2) == 0 && !wcscmp(wb, L"101"));

    /* ---- _wcserror, _putws, _flushall ---- */
    CHECK("_wcserror names ENOENT", wcserror && wcsstr(wcserror(2), L"No such file") != NULL);
    CHECK("_putws writes and returns 0", putws && putws(L"héllo") == 0);
    FILE *fp = fopen("aw_flushall.tmp", "w");
    CHECK("fopen for _flushall", fp != NULL);
    CHECK("_flushall counts the standard and open streams", flushall && flushall() >= 4);
    if (fp)
        fclose(fp);
    remove("aw_flushall.tmp");

    /* ---- float helpers ---- */
    CHECK("_copysignf(1, -2) == -1", copysignf_ && copysignf_(1.0f, -2.0f) == -1.0f);
    CHECK("_copysignf(-3, 4) == 3", copysignf_ && copysignf_(-3.0f, 4.0f) == 3.0f);
    CHECK("_isnanf(NaN)", isnanf_ && isnanf_(nanf("")) != 0);
    CHECK("_isnanf(1.5f) is 0", isnanf_ && isnanf_(1.5f) == 0);

    printf("done fails=%d\n", fails);
    return fails != 0;
}
