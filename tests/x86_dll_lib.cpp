// 32-bit (x86) DLL for tests/x86_dll_probe.cpp: stdcall and cdecl exports, exported data, DllMain
// attach/detach counts, a callback into the exe, C++ classes, exceptions and static constructors.
#include <windows.h>
#include <stdexcept>
#include <string>
#include <vector>

static int ctor_ran;
struct StaticInit {
    StaticInit() { ctor_ran = 1234; }
} static_init;

extern "C" {
__declspec(dllexport) int x86lib_value = 77;
__declspec(dllexport) LONG x86lib_thread_attaches;
__declspec(dllexport) LONG x86lib_process_attaches;

__declspec(dllexport) int __stdcall x86lib_add3(int a, int b, int c) { return a + b + c; }
__declspec(dllexport) long long __stdcall x86lib_mul64(long long a, int b) { return a * b; }
__declspec(dllexport) double __cdecl x86lib_avg(int n, ...)
{
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; i++)
        s += va_arg(ap, double);
    va_end(ap);
    return n ? s / n : 0;
}
__declspec(dllexport) int __stdcall x86lib_ctor_ran(void) { return ctor_ran; }
__declspec(dllexport) int __stdcall x86lib_call_back(int (__stdcall *cb)(int, int), int x)
{
    return cb(x, x + 1) * 2;
}
// throws inside the DLL and catches there; returns the message length and the vector sum
__declspec(dllexport) int __stdcall x86lib_cxx(const char *s)
{
    std::vector<std::string> parts;
    std::string cur;
    for (const char *p = s; *p; p++) {
        if (*p == ',') {
            parts.push_back(cur);
            cur.clear();
        } else
            cur += *p;
    }
    parts.push_back(cur);
    int total = 0;
    for (auto &x : parts) {
        try {
            if (x.empty())
                throw std::runtime_error("empty part");
            total += std::stoi(x);
        } catch (const std::invalid_argument &) {
            total += 1000;
        } catch (const std::exception &e) {
            total += (int)std::string(e.what()).size() * 10000;
        }
    }
    return total;
}
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        InterlockedIncrement(&x86lib_process_attaches);
    else if (reason == DLL_THREAD_ATTACH)
        InterlockedIncrement(&x86lib_thread_attaches);
    return TRUE;
}
