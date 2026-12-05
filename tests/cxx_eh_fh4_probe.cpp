// __CxxFrameHandler4 against code built by Visual C++: Microsoft's own msvcp140.dll (x64, FH4
// tables), loaded as an ordinary DLL under another name (the test script makes the import library
// for it). basic_ostream::flush calls the stream buffer's sync() inside try { } catch (...) that
// sets badbit and rethrows when badbit is in the exception mask. The stream buffer here is the
// library's basic_streambuf with sync() replaced by a function that throws, so:
//   1. flush() catches the exception in its FH4 catch funclet, sets badbit and returns;
//   2. with exceptions(badbit), the funclet rethrows (`throw;`) and the exception reaches this
//      program's catch clause (FH3, clang), the object intact and destroyed once.
// Prints "ok <n>" / "FAIL <n>" and "fh4: <checks> checks, <fails> failures".
#include <stddef.h>
#include <stdint.h>

extern "C" {
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(HANDLE, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);

// msvcp140 (x64 decorated names; members take `this` first)
__declspec(dllimport) void *sb_ctor(void *self) __asm__("??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ");
__declspec(dllimport) void *os_ctor(void *self, void *sb, bool isstd, int most_derived) __asm__(
    "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
__declspec(dllimport) void *os_flush(void *self) __asm__("?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ");
__declspec(dllimport) int ios_rdstate(const void *self) __asm__("?rdstate@ios_base@std@@QEBAHXZ");
__declspec(dllimport) void ios_exceptions(void *self, int mask) __asm__("?exceptions@ios_base@std@@QEAAXH@Z");
}

extern "C" {
const void *type_info_vftable[4] __asm__("??_7type_info@@6B@") = {0, 0, 0, 0};
int __cdecl atexit(void(__cdecl *)(void)) { return 0; }
}
void operator delete(void *, size_t) noexcept {}

static int checks, fails;
static void out(const char *s)
{
    unsigned long n = 0, len = 0;
    while (s[len])
        len++;
    WriteFile(GetStdHandle((unsigned long)-11), s, len, &n, 0);
}
static void outn(long v)
{
    char b[24];
    int i = 23;
    unsigned long u = v < 0 ? -v : v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (v < 0)
        b[--i] = '-';
    out(b + i);
}
static void check(int cond, int n)
{
    checks++;
    if (!cond)
        fails++;
    out(cond ? "ok " : "FAIL ");
    outn(n);
    out("\n");
}

static int boom_live, boom_dtors;
struct Boom {
    int v;
    explicit Boom(int x) : v(x) { boom_live++; }
    Boom(const Boom &o) : v(o.v) { boom_live++; }
    ~Boom()
    {
        boom_live--;
        boom_dtors++;
    }
};

static int sync_mode; // 0: returns 0, 1: throws
extern "C" int my_sync(void *self)
{
    (void)self;
    if (sync_mode)
        throw Boom(7);
    return 0;
}

enum { SB_SYNC = 13, SB_NSLOTS = 15 };
alignas(16) static unsigned char sb_mem[3][256], os_mem[3][256];
static void *vt_copy[3][SB_NSLOTS + 1];

static void *make_stream(int i)
{
    void *sb = sb_mem[i], *os = os_mem[i];
    sb_ctor(sb);
    void **base_vt = *(void ***)sb;
    for (int k = 0; k < SB_NSLOTS; k++)
        vt_copy[i][k + 1] = base_vt[k];
    vt_copy[i][0] = base_vt[-1]; // the complete object locator
    vt_copy[i][SB_SYNC + 1] = (void *)my_sync;
    *(void ***)sb = &vt_copy[i][1];
    os_ctor(os, sb, false, 1);
    return os;
}

// the basic_ios virtual base of an ostream: vbptr at +0, vbtable[1] = its offset
static void *ios_of(void *os) { return (char *)os + (*(int32_t **)os)[1]; }

extern "C" int entry()
{
    void *a = make_stream(0);
    sync_mode = 0;
    os_flush(a);
    check(ios_rdstate(ios_of(a)) == 0, 1);

    sync_mode = 1;
    boom_live = boom_dtors = 0;
    os_flush(a); // caught by flush's catch (...)
    check(ios_rdstate(ios_of(a)) == 4, 2); // badbit
    check(boom_live == 0 && boom_dtors >= 1, 3);

    void *b = make_stream(1);
    ios_exceptions(ios_of(b), 4);
    boom_live = boom_dtors = 0;
    int got = 0;
    try {
        os_flush(b); // flush's catch (...) rethrows
    } catch (const Boom &e) {
        got = e.v;
        check(boom_live == 1, 4);
    } catch (...) {
        got = -1;
    }
    check(got == 7, 5);
    check(boom_live == 0, 6);
    check(ios_rdstate(ios_of(b)) == 4, 7);

    out("fh4: ");
    outn(checks);
    out(" checks, ");
    outn(fails);
    out(" failures\n");
    ExitProcess(fails ? 1 : 0);
    return 0;
}
