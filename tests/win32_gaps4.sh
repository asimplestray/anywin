#!/bin/bash
# kernel32 / msvcrt / ws2_32 / advapi32 gaps found by the 32-bit stress tests (see
# tests/win32_gaps4_probe.c). Built for x86-64 and, when the toolchain and libanywin32.o exist, x86.
# Usage: tests/win32_gaps4.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/win32_gaps4
[ -x "$bin" ] || { echo "win32_gaps4: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "win32_gaps4: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
run() { # run ARCH RUNTIME
    local d=$work/$1 home
    mkdir -p "$d"
    $1-w64-mingw32-windres "$root/tests/win32_gaps4.rc" -O coff -o "$d/res.o" || return 1
    $1-w64-mingw32-gcc -O1 -Wall -o "$d/probe.exe" "$root/tests/win32_gaps4_probe.c" "$d/res.o" \
        -lws2_32 -lole32 -luuid -ladvapi32 || return 1
    "$bin" "$d/probe.exe" -o "$d/probe" -r "$2" >"$d/relink.log" 2>&1 || { cat "$d/relink.log"; return 1; }
    if grep -q "not implemented" "$d/relink.log"; then
        grep "not implemented" "$d/relink.log"
        return 1
    fi
    home=$(mktemp -d "$d/home.XXXXXX")
    (cd "$d" && HOME=$home timeout 60 ./probe) >"$d/run.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$d/run.log"; then
        sed 's/^/  /' "$d/run.log"
        return 1
    fi
    echo "win32_gaps4: $1 ok ($(grep -c '^ok ' "$d/run.log") checks)"
}
run x86_64 "$build/libanywin.o" || { echo "win32_gaps4: x86_64 FAILED"; fails=1; }
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run i686 "$build/libanywin32.o" || { echo "win32_gaps4: i686 FAILED"; fails=1; }
else
    echo "win32_gaps4: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi
exit $fails
