#!/bin/bash
# 32-bit (x86) programs: builds the x86 probes, relinks them with the x86 runtime (libanywin32.o)
# and runs them.
#   x86_console_probe.c  CRT, files, threads, TLS, struct layouts, callbacks, setjmp   (static ELF)
#   x86_dll_probe.cpp    a C++ DLL: stdcall/cdecl/varargs exports, data, DllMain, exceptions
#   x86_seh_probe.c      MSVC-style SEH (clang, MSVC target): __try/__except/__finally, VEH, longjmp
#   x86_crt32_probe.c    msvcrt.dll's 32-bit time_t names: time, localtime, _stat, _findfirst, ...
#   x86_stub             unimplemented stdcall imports pop their arguments (code without frame pointer)
#   x86_gui_probe.c      windows, controls, messages, timers, GDI read-back (under Xvfb)
# Each probe prints "ok/FAIL <name>" lines and "done fails=N".
# Usage: tests/x86_basic.sh [build-dir]    exit 0 PASS, 77 SKIP (no x86 runtime or no i686 MinGW)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin32.o
work=$build/x86_basic
[ -x "$bin" ] || { echo "x86_basic: run make first" >&2; exit 2; }
[ -f "$rt" ] || { echo "x86_basic: SKIP (no libanywin32.o: no 32-bit C library to build it)"; exit 77; }
command -v i686-w64-mingw32-gcc >/dev/null 2>&1 || { echo "x86_basic: SKIP (no i686-w64-mingw32-gcc)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0

# run NAME CMD...: the probe must end with "done fails=0" and exit 0
check() {
    local name=$1
    shift
    local log=$work/$name.log
    (cd "$work" && timeout 60 "$@") >"$log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$log" || grep -q '^FAIL' "$log"; then
        echo "x86_basic: $name FAILED (exit $rc)"
        sed 's/^/  /' "$log" | tail -40
        fails=$((fails + 1))
    else
        echo "x86_basic: $name ok ($(grep -c '^ok ' "$log") checks)"
    fi
}

relink() { # relink EXE OUT: no unimplemented import may be left
    "$bin" "$1" -o "$2" -r "$rt" >"$2.relink.log" 2>&1 || { cat "$2.relink.log"; return 1; }
    if grep -q "not implemented" "$2.relink.log"; then
        grep "not implemented" "$2.relink.log"
        return 1
    fi
}

static_elf() { # the output of an ordinary program is a static i386 ELF
    file "$1" | grep -q "ELF 32-bit.*Intel 80386\|ELF 32-bit.*Intel i386" && file "$1" | grep -q "statically linked"
}

# console
i686-w64-mingw32-gcc -O1 -o "$work/x86_console.exe" "$root/tests/x86_console_probe.c" || exit 1
relink "$work/x86_console.exe" "$work/x86_console" || { echo "x86_basic: console relink failed"; exit 1; }
static_elf "$work/x86_console" || { echo "x86_basic: console output is not a static i386 ELF: $(file "$work/x86_console")"; fails=$((fails + 1)); }
check console ./x86_console

# DLL + C++ (libgcc/libstdc++ linked into each module)
i686-w64-mingw32-g++ -O1 -shared -static -o "$work/x86_dll_lib.dll" "$root/tests/x86_dll_lib.cpp" \
    -Wl,--out-implib,"$work/libx86_dll_lib.a" || exit 1
i686-w64-mingw32-g++ -O1 -static -o "$work/x86_dll.exe" "$root/tests/x86_dll_probe.cpp" "$work/libx86_dll_lib.a" || exit 1
relink "$work/x86_dll.exe" "$work/x86_dll" || { echo "x86_basic: dll relink failed"; exit 1; }
check dll ./x86_dll

# unimplemented stdcall imports: the stub must pop the arguments
cat >"$work/stub.c" <<'EOF'
#include <windows.h>
#include <stdio.h>
__attribute__((optimize("omit-frame-pointer"))) static int __attribute__((noinline)) probe(void)
{
    volatile int canary = 0x1234;
    UCHAR node = 0;
    BOOL r = GetNumaProcessorNode(0, &node);
    DWORD a = 0, b = 0;
    BOOL q = GetSystemRegistryQuota(&a, &b);
    return canary == 0x1234 && !r && !q;
}
int main(void)
{
    int ok = 1;
    for (int i = 0; i < 1000; i++)
        ok &= probe();
    printf(ok ? "ok stub_pops_arguments\n" : "FAIL stub_pops_arguments\n");
    printf("done fails=%d\n", !ok);
    return !ok;
}
EOF
i686-w64-mingw32-gcc -O2 -o "$work/stub.exe" "$work/stub.c" || exit 1
"$bin" "$work/stub.exe" -o "$work/stub" -r "$rt" >"$work/stub.relink.log" 2>&1 || { cat "$work/stub.relink.log"; exit 1; }
if nm -g --defined-only "$rt" | grep -q " __aw_kernel32_GetNumaProcessorNode$"; then
    echo "x86_basic: stub SKIP (GetNumaProcessorNode is implemented now: pick another unimplemented import)"
else
    check stub ./stub
fi

# MSVC-style SEH (needs clang for __try and lld-link for the SafeSEH-carrying object)
if command -v clang >/dev/null 2>&1 && command -v lld-link >/dev/null 2>&1; then
    lib=$(dirname "$(i686-w64-mingw32-gcc -print-libgcc-file-name)")/../../../../i686-w64-mingw32/lib
    [ -f "$lib/libkernel32.a" ] || lib=/usr/i686-w64-mingw32/lib
    clang --target=i686-pc-windows-msvc -fms-extensions -O1 -ffreestanding -fno-builtin -Wall -Wno-unused-function \
        -c "$root/tests/x86_seh_probe.c" -o "$work/seh.o" || exit 1
    lld-link -safeseh:no -entry:entry -subsystem:console -out:"$work/x86_seh.exe" "$work/seh.o" \
        "$lib/libmsvcrt-os.a" "$lib/libkernel32.a" >/dev/null || exit 1
    relink "$work/x86_seh.exe" "$work/x86_seh" || { echo "x86_basic: seh relink failed"; exit 1; }
    check seh ./x86_seh
    # msvcrt.dll's undecorated time/stat/find names use a 32-bit time_t on x86
    clang --target=i686-pc-windows-msvc -fms-extensions -O1 -ffreestanding -fno-builtin -Wall \
        -c "$root/tests/x86_crt32_probe.c" -o "$work/crt32.o" || exit 1
    lld-link -safeseh:no -entry:entry -subsystem:console -out:"$work/x86_crt32.exe" "$work/crt32.o" \
        "$lib/libmsvcrt-os.a" "$lib/libkernel32.a" >/dev/null || exit 1
    relink "$work/x86_crt32.exe" "$work/x86_crt32" || { echo "x86_basic: crt32 relink failed"; exit 1; }
    check crt32 ./x86_crt32
else
    echo "x86_basic: seh SKIP (no clang or lld-link)"
fi

# GUI under a private X server
if command -v xvfb-run >/dev/null 2>&1; then
    i686-w64-mingw32-gcc -O1 -mwindows -o "$work/x86_gui.exe" "$root/tests/x86_gui_probe.c" || exit 1
    relink "$work/x86_gui.exe" "$work/x86_gui" || { echo "x86_basic: gui relink failed"; exit 1; }
    check gui xvfb-run -a ./x86_gui
else
    echo "x86_basic: gui SKIP (no xvfb-run)"
fi

if [ $fails -ne 0 ]; then
    echo "x86_basic: FAILED ($fails)"
    exit 1
fi
echo "x86_basic: ok"
