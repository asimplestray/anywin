#!/bin/bash
# ReadFileEx / WriteFileEx: completion routines as user APCs in alertable waits (SleepEx,
# WaitForSingleObjectEx, WaitForMultipleObjectsEx, MsgWaitForMultipleObjectsEx). Relinks
# tests/k32_fileex_probe.c. Usage: tests/k32_fileex.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/k32_fileex_probe.exe
out=$build/k32_fileex
log=$build/k32_fileex.log
work=$build/k32_fileex_work

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "k32_fileex: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_fileex: SKIP (no mingw)" >&2; exit 77; }

x86_64-w64-mingw32-gcc -O1 -Wall -o "$exe" "$root/tests/k32_fileex_probe.c" -lkernel32 -luser32 \
    || { echo "k32_fileex: mingw compile failed"; exit 1; }
"$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 \
    || { cat "$out.relink.log"; echo "k32_fileex: relink failed"; exit 1; }
grep -q ', 0 unimplemented' "$out.relink.log" || { grep -i unimpl "$out.relink.log"; echo "k32_fileex: unimplemented imports"; exit 1; }
rm -rf "$work"; mkdir -p "$work"
winwork="Z:$(echo "$work" | sed 's#/#\\#g')"
ANYWIN_STRICT=1 timeout 60 "$out" "$winwork" >"$log" 2>&1
rc=$?
grep -v '^ok ' "$log"
if [ $rc -ne 0 ] || ! grep -q '^fileex_probe: ok' "$log"; then
    echo "k32_fileex: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "k32_fileex: ok ($(grep -c '^ok ' "$log") checks)"
