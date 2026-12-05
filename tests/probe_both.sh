#!/bin/bash
# Helper for console probes that must hold on x86-64 and on x86: builds tests/NAME_probe.c with
# MinGW for both, relinks each against its runtime (build/libanywin.o, build/libanywin32.o), runs it
# in its own directory, and requires "done fails=0" with no FAIL line. An architecture whose compiler
# or runtime is missing is skipped; both missing is a SKIP.
# Usage: tests/probe_both.sh NAME [build-dir] [-- extra mingw args]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
name=$1
shift
root=$(cd "$(dirname "$0")/.." && pwd)
build=$root/build
if [ $# -gt 0 ] && [ "$1" != "--" ]; then build=$1; shift; fi
[ "${1:-}" = "--" ] && shift
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
[ -x "$bin" ] || { echo "$name: run make first" >&2; exit 2; }
ran=0
fail=0
for arch in x86_64 i686; do
    cc=$arch-w64-mingw32-gcc
    rt=$build/libanywin.o
    [ $arch = i686 ] && rt=$build/libanywin32.o
    if ! command -v $cc >/dev/null 2>&1 || [ ! -f "$rt" ]; then
        echo "$name[$arch]: skipped (no $cc or $(basename "$rt"))"
        continue
    fi
    work=$build/${name}_$arch
    rm -rf "$work"
    mkdir -p "$work"
    $cc -O1 -Wall -o "$work/probe.exe" "$root/tests/${name}_probe.c" "$@" || { echo "$name[$arch]: compile failed"; fail=1; continue; }
    "$bin" "$work/probe.exe" -o "$work/probe" -r "$rt" >"$work/relink.log" 2>&1 || { cat "$work/relink.log"; echo "$name[$arch]: relink failed"; fail=1; continue; }
    if grep -q "not implemented\|[1-9][0-9]* unimplemented" "$work/relink.log"; then
        grep "not implemented\|unimplemented" "$work/relink.log"
        echo "$name[$arch]: FAIL (unimplemented import)"
        fail=1
        continue
    fi
    ran=$((ran + 1))
    (cd "$work" && HOME="$work" timeout 120 ./probe) >"$work/run.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/run.log" || grep -q '^FAIL' "$work/run.log"; then
        echo "$name[$arch]: FAILED (exit $rc)"
        sed 's/^/  /' "$work/run.log" | tail -40
        fail=1
    else
        echo "$name[$arch]: ok ($(grep -c '^ok ' "$work/run.log") checks)"
    fi
done
[ $fail -ne 0 ] && exit 1
[ $ran -eq 0 ] && { echo "$name: SKIP (no MinGW toolchain or runtime)"; exit 77; }
exit 0
