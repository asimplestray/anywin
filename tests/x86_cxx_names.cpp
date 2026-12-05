// Name oracle for tools/x86/check_cxx_names.py: the x86 decorated names of the exports of the C++
// library that Wine's 32-bit DLLs do not export. It is not linked into anything; clang compiles it for
// i686-pc-windows-msvc (the Microsoft name mangling scheme) and the script reads the symbols of the object.
// A declaration here is the C++ prototype of the function the runtime implements, so the compiler, not a
// person, decides how it is decorated (__cdecl C functions: `_name`, whose DLL export drops the underscore;
// __stdcall: `_name@N`, exported as is).
//
// Add a declaration when the script reports a name as UNVERIFIED and the real library declares that
// function, with the declaration the library's headers use (xthreads.h, new, ...).

typedef unsigned int size_t;

// <new>: the sized forms of operator delete (C++14), exported by vcruntime / msvcrt
void operator delete(void *, size_t) {}
void operator delete[](void *, size_t) {}

// <xthreads.h>
extern "C" {
// the thread layer's sleep (milliseconds)
__declspec(dllexport) void __cdecl _Thrd_sleep_for(const unsigned long) {}
// _Cnd_timedwait_for_unchecked: declared __stdcall in the STL headers, so its export is the decorated
// `__Cnd_timedwait_for_unchecked@12`. The runtime exports the undecorated spelling as well (a cdecl
// function), for a program built against a __cdecl declaration; check_cxx_names.py accepts the
// undecorated name of a function declared here as __stdcall.
__declspec(dllexport) int __stdcall _Cnd_timedwait_for_unchecked(void *, void *, unsigned int) { return 0; }
}
