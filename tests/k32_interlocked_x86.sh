#!/bin/bash
# 32-bit (x86): the kernel32 Interlocked exports (runtime/k32_interlocked_x86.c). Builds
# tests/k32_interlocked_x86_probe.c with i686 MinGW, checks that its import table names the functions,
# relinks it against build/libanywin32.o and runs it (values, compare-exchange, 64-bit, threads).
# Usage: tests/k32_interlocked_x86.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin32.o
work=$build/k32_interlocked_x86
[ -x "$bin" ] || { echo "k32_interlocked_x86: run make first" >&2; exit 2; }
[ -f "$rt" ] || { echo "k32_interlocked_x86: SKIP (no libanywin32.o: no 32-bit C library to build it)"; exit 77; }
command -v i686-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_interlocked_x86: SKIP (no i686-w64-mingw32-gcc)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"

i686-w64-mingw32-gcc -O1 -Wall -o "$work/probe.exe" "$root/tests/k32_interlocked_x86_probe.c" -lkernel32 || exit 1

# the probe must call the functions through the import table (not intrinsics)
imports=$(i686-w64-mingw32-objdump -p "$work/probe.exe")
for f in InterlockedIncrement InterlockedDecrement InterlockedExchange InterlockedExchangeAdd \
    InterlockedCompareExchange InterlockedCompareExchange64; do
    if ! grep -q "$f" <<<"$imports"; then
        echo "k32_interlocked_x86: FAIL (the probe does not import $f)"
        exit 1
    fi
done

# relink: no unimplemented import may be left
"$bin" "$work/probe.exe" -o "$work/probe" -r "$rt" >"$work/relink.log" 2>&1 || { cat "$work/relink.log"; exit 1; }
if grep -q "not implemented" "$work/relink.log"; then
    grep "not implemented" "$work/relink.log"
    echo "k32_interlocked_x86: FAIL (unimplemented import)"
    exit 1
fi

# run: every check must print ok and the probe must end with "done fails=0"
(cd "$work" && timeout 120 ./probe) >"$work/run.log" 2>&1
rc=$?
if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/run.log" || grep -q '^FAIL' "$work/run.log"; then
    echo "k32_interlocked_x86: FAILED (exit $rc)"
    sed 's/^/  /' "$work/run.log" | tail -40
    exit 1
fi
echo "k32_interlocked_x86: ok ($(grep -c '^ok ' "$work/run.log") checks)"
exit 0
