// /EHa (clang -fasync-exceptions): catch (...) takes a hardware fault (a null pointer read), again and
// again, and the destructors of the faulting frame run. Prints "eha: ok" or "eha: FAIL". Built by cxx_eh_msvc.sh.
extern "C" {
typedef void *HANDLE;
__declspec(dllimport) HANDLE __stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(HANDLE, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
const void *type_info_vftable[4] __asm__("??_7type_info@@6B@") = {0, 0, 0, 0};
}
static void out(const char *s) { unsigned long n = 0, l = 0; while (s[l]) l++; WriteFile(GetStdHandle((unsigned long)-11), s, l, &n, 0); }
static int dtors;
struct D { ~D() { dtors++; } };
static volatile int *volatile nullp;
__declspec(noinline) static int fault() { D d; return *nullp; }
extern "C" int entry() {
    int r = 0;
    for (int i = 0; i < 3; i++) {
        try { r += fault(); } catch (...) { r += 10; }
    }
    out(r == 30 && dtors == 3 ? "eha: ok\n" : "eha: FAIL\n");
    ExitProcess(r == 30 && dtors == 3 ? 0 : 1);
    return 0;
}
