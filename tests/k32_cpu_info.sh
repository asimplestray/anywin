#!/bin/bash
# kernel32 processor / WOW64 / job object / memory resource / thread affinity / fail-fast exports
# (tests/k32_cpu_info_probe.c). Built for x86-64 and, when libanywin32.o and an i686 mingw exist, x86.
# Each probe run must print "done fails=0"; the fail-fast run ("failfast" argument) must exit with
# status 9 and name RaiseFailFastException on stderr.
# Usage: tests/k32_cpu_info.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/k32_cpu_info
[ -x "$bin" ] || { echo "k32_cpu_info: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_cpu_info: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
run() { # run ARCH RUNTIME
    local d=$work/$1 home rc
    mkdir -p "$d"
    $1-w64-mingw32-gcc -O1 -Wall -o "$d/probe.exe" "$root/tests/k32_cpu_info_probe.c" || return 1
    "$bin" "$d/probe.exe" -o "$d/probe" -r "$2" >"$d/relink.log" 2>&1 || { cat "$d/relink.log"; return 1; }
    if grep -q "not implemented" "$d/relink.log"; then
        grep "not implemented" "$d/relink.log"
        return 1
    fi
    home=$(mktemp -d "$d/home.XXXXXX")
    (cd "$d" && HOME=$home timeout 60 ./probe) >"$d/run.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$d/run.log"; then
        sed 's/^/  /' "$d/run.log"
        return 1
    fi
    (cd "$d" && HOME=$home timeout 60 ./probe failfast) >"$d/failfast.log" 2>&1
    rc=$?
    if [ $rc -ne 9 ] || ! grep -q 'RaiseFailFastException' "$d/failfast.log"; then
        echo "  RaiseFailFastException: exit $rc (expected 9)"
        sed 's/^/  /' "$d/failfast.log"
        return 1
    fi
    echo "k32_cpu_info: $1 ok ($(grep -c '^ok ' "$d/run.log") checks, fail-fast exit 9)"
}
run x86_64 "$build/libanywin.o" || { echo "k32_cpu_info: x86_64 FAILED"; fails=1; }
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run i686 "$build/libanywin32.o" || { echo "k32_cpu_info: i686 FAILED"; fails=1; }
else
    echo "k32_cpu_info: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi
exit $fails
