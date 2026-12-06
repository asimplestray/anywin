#!/bin/bash
# LoadLibrary after the last FreeLibrary, or after a DllMain that refused PROCESS_ATTACH: the DLL starts
# from a fresh image (modules.c reads its pages back from the executable and resets their protection):
# data, DllMain state, and a PE header the DLL changed through VirtualProtect. Built for x86-64 and, when the toolchain and
# libanywin32.o exist, for x86.
# Usage: tests/k32_dll_reload.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/k32_dll_reload
[ -x "$bin" ] || { echo "k32_dll_reload: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_dll_reload: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
run() { # run ARCH-PREFIX RUNTIME
    local cc=$1-w64-mingw32-gcc rt=$2 d=$work/$1
    mkdir -p "$d"
    $cc -O2 -shared -o "$d/k32_dll_reload_lib.dll" "$root/tests/k32_dll_reload_lib.c" || return 1
    $cc -O2 -shared -o "$d/k32_dll_reload_refuse.dll" "$root/tests/k32_dll_reload_refuse.c" || return 1
    $cc -O2 -o "$d/probe.exe" "$root/tests/k32_dll_reload_probe.c" || return 1
    "$bin" "$d/probe.exe" --bundle "$d/k32_dll_reload_lib.dll" --bundle "$d/k32_dll_reload_refuse.dll" -o "$d/probe" -r "$rt" >"$d/relink.log" 2>&1 \
        || { cat "$d/relink.log"; return 1; }
    (cd "$d" && timeout 60 ./probe) >"$d/run.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$d/run.log"; then
        sed 's/^/  /' "$d/run.log"
        return 1
    fi
    echo "k32_dll_reload: $1 ok ($(grep -c '^ok ' "$d/run.log") checks)"
}
run x86_64 "$build/libanywin.o" || { echo "k32_dll_reload: x86_64 FAILED"; fails=1; }
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run i686 "$build/libanywin32.o" || { echo "k32_dll_reload: i686 FAILED"; fails=1; }
else
    echo "k32_dll_reload: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi
exit $fails
