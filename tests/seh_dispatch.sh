#!/bin/bash
# Exception dispatch details a managed runtime and MSVC's C++ runtime rely on
# (tests/seh_dispatch_probe.c): unwind consolidation, handlers on the thread's own stack, nested
# faults, handlers that leave the dispatch on their own, the RaiseException context, unwinding
# from a frame handler through the dispatcher, ExitThread from a broken or nested procedure.
# The probe must print "done fails=0". x86-64.
# Usage: tests/seh_dispatch.sh [build-dir]     exit 0 PASS, 77 SKIP (no mingw), else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/seh_dispatch
[ -x "$bin" ] || { echo "seh_dispatch: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "seh_dispatch: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/probe.exe" "$root/tests/seh_dispatch_probe.c" || exit 1
"$bin" "$work/probe.exe" -o "$work/probe" -r "$build/libanywin.o" >"$work/relink.log" 2>&1 \
    || { cat "$work/relink.log"; exit 1; }
(cd "$work" && ulimit -c 0 && timeout 60 ./probe) >"$work/run.log" 2>&1
rc=$?
cat "$work/run.log"
if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/run.log"; then
    echo "seh_dispatch: FAIL (rc=$rc)"
    exit 1
fi
echo "seh_dispatch: PASS"
