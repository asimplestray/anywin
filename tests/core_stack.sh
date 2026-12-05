#!/bin/bash
# Windows thread stacks, TEB and first-chance exceptions (tests/core_stack_probe.c): TEB
# StackBase/StackLimit/DeallocationStack, CreateThread reserve and commit sizes, VirtualQuery's
# reserved/guard/committed view of a stack, growth through the guard page, STATUS_STACK_OVERFLOW
# (vectored handler first, __except, SetThreadStackGuarantee, _resetstkoflw), a code stub copied to
# a thread stack (execute fault, VirtualProtect, scan), and PAGE_GUARD (STATUS_GUARD_PAGE_VIOLATION).
# The x86-64 probe is built by clang for the mingw target (__try); the x86 one by i686 mingw gcc
# (a frame-based handler at fs:0) when the 32-bit runtime exists.
# Usage: tests/core_stack.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
bin=$build/anywin
status=0
work=$build/core_stack
mkdir -p "$work"

if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "core_stack: run make first" >&2; exit 2; fi
if ! command -v clang >/dev/null 2>&1 || ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    echo "core_stack: SKIP (needs clang and mingw)" >&2; exit 77
fi

run() { # arch-label compiler(clang target or "gcc") mingw-gcc runtime
    local name=$1 target=$2 gcc=$3 rt=$4
    if [ "$target" = gcc ]; then
        "$gcc" -O1 -c "$root/tests/core_stack_probe.c" -o "$work/$name.o" 2>"$work/$name.cc.log"
    else
        clang --target="$target" -fms-extensions -O1 -c "$root/tests/core_stack_probe.c" -o "$work/$name.o" \
            2>"$work/$name.cc.log"
    fi
    if [ $? != 0 ] || ! "$gcc" -O1 -o "$work/$name.exe" "$work/$name.o" 2>>"$work/$name.cc.log"; then
        echo "core_stack: SKIP $name (could not build the probe, see $work/$name.cc.log)" >&2
        return
    fi
    if ! "$bin" "$work/$name.exe" -o "$work/$name" -r "$rt" >"$work/$name.relink.log" 2>&1; then
        echo "FAIL $name: relink (log: $work/$name.relink.log)"; status=1; return
    fi
    (ulimit -c 0; timeout 60 "$work/$name" >"$work/$name.out" 2>"$work/$name.err"); local rc=$?
    sed "s/^/[$name] /" "$work/$name.out"
    if [ "$rc" = 0 ] && grep -qx 'done failures=0' "$work/$name.out"; then
        echo "PASS $name: stack/TEB/SEH probe"
    else
        echo "FAIL $name: stack/TEB/SEH probe (exit $rc, stderr: $work/$name.err)"; status=1
    fi
}

run x64 x86_64-w64-mingw32 x86_64-w64-mingw32-gcc "$build/libanywin.o"
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run x86 gcc i686-w64-mingw32-gcc "$build/libanywin32.o"
fi
exit $status
