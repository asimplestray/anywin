// 32-bit (x86) DLL + C++ probe: a statically imported DLL (tests/x86_dll_lib.cpp) and the same DLL
// through LoadLibrary/GetProcAddress, stdcall/cdecl/varargs exports, exported data, DllMain thread
// attach, callbacks across modules, C++ exceptions (DWARF/libgcc) in the exe and in the DLL, virtual
// calls, static constructors. Prints "ok/FAIL <name>" and "done fails=N"; exit code = fails.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

extern "C" {
__declspec(dllimport) int x86lib_value;
__declspec(dllimport) LONG x86lib_thread_attaches, x86lib_process_attaches;
__declspec(dllimport) int __stdcall x86lib_add3(int, int, int);
__declspec(dllimport) long long __stdcall x86lib_mul64(long long, int);
__declspec(dllimport) double __cdecl x86lib_avg(int, ...);
__declspec(dllimport) int __stdcall x86lib_ctor_ran(void);
__declspec(dllimport) int __stdcall x86lib_call_back(int(__stdcall *)(int, int), int);
__declspec(dllimport) int __stdcall x86lib_cxx(const char *);
}

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        if (cond)                                                                                  \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            printf("FAIL %s (line %d)\n", name, __LINE__);                                         \
            fails++;                                                                               \
        }                                                                                          \
    } while (0)

struct Shape {
    virtual ~Shape() {}
    virtual int area() const = 0;
};
struct Rect : Shape {
    int w, h;
    Rect(int w, int h) : w(w), h(h) {}
    int area() const override { return w * h; }
};
struct Sq : Rect {
    Sq(int s) : Rect(s, s) {}
    int area() const override { return Rect::area() + 1; }
};

static int __stdcall cb(int a, int b) { return a * 10 + b; }
static DWORD WINAPI nop_thread(LPVOID) { return 5; }

static int thrower(int x)
{
    if (x > 2)
        throw std::out_of_range("too big: " + std::to_string(x));
    return x;
}

int main()
{
    printf("x86 dll probe\n");
    CHECK("dll_data", x86lib_value == 77 && x86lib_process_attaches == 1);
    CHECK("dll_stdcall", x86lib_add3(1, 2, 3) == 6 && x86lib_mul64(3000000000LL, 3) == 9000000000LL);
    CHECK("dll_varargs", x86lib_avg(3, 1.0, 2.0, 6.0) == 3.0);
    CHECK("dll_static_ctor", x86lib_ctor_ran() == 1234);
    CHECK("dll_callback", x86lib_call_back(cb, 4) == (4 * 10 + 5) * 2);
    CHECK("dll_cxx_exceptions", x86lib_cxx("1,2,x,,40") == 43 + 1000 + 10 * 10000);

    HMODULE h = LoadLibraryA("x86_dll_lib.dll");
    CHECK("loadlibrary", h != NULL && h == GetModuleHandleA("x86_dll_lib.dll"));
    typedef int(__stdcall * add3_t)(int, int, int);
    add3_t add3 = (add3_t)GetProcAddress(h, "x86lib_add3@12") /* MinGW decorates stdcall exports */;
    int *val = (int *)GetProcAddress(h, "x86lib_value");
    CHECK("getprocaddress", add3 == x86lib_add3 && add3(10, 20, 30) == 60 && val == &x86lib_value);
    char path[MAX_PATH];
    CHECK("dll_modulefilename", GetModuleFileNameA(h, path, sizeof path) && strstr(path, "x86_dll_lib.dll"));

    HANDLE t = CreateThread(NULL, 0, nop_thread, NULL, 0, NULL);
    WaitForSingleObject(t, 5000);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    CHECK("dll_thread_attach", code == 5 && x86lib_thread_attaches >= 1);

    std::unique_ptr<Shape> s1(new Rect(3, 4)), s2(new Sq(5));
    CHECK("virtual_calls", s1->area() == 12 && s2->area() == 26 && dynamic_cast<Rect *>(s2.get()) != nullptr);

    int caught = 0;
    std::string msg;
    try {
        thrower(1);
        thrower(7);
    } catch (const std::exception &e) {
        caught = 1;
        msg = e.what();
    }
    CHECK("exe_cxx_exception", caught && msg == "too big: 7");

    std::map<std::string, int> m;
    for (int i = 0; i < 100; i++)
        m["k" + std::to_string(i)] = i;
    CHECK("stl_map", m.size() == 100 && m["k42"] == 42);

    CHECK("freelibrary", FreeLibrary(h));
    printf("done fails=%d\n", fails);
    fflush(stdout);
    return fails;
}
