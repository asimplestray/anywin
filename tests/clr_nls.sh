#!/bin/bash
# The NLS, WinRT-initialization and unwind pieces a .NET runtime needs: relinks tests/clr_nls_probe.c
# (MinGW, no CRT) and runs it with ANYWIN_STRICT=1. Covers FindNLSStringEx/FindNLSString/FindStringOrdinal,
# IsNLSDefinedString, GetNLSVersionEx, ResolveLocaleName, NormalizeString, IsNormalizedString,
# GetCalendarInfoEx, EnumCalendarInfoExEx, EnumTimeFormatsEx, EnumDateFormatsExEx, GetTempPath2W,
# RoInitialize and RtlVirtualUnwind's context pointers.
# Usage: tests/clr_nls.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/clr_nls_probe.exe
out=$build/clr_nls_probe
log=$build/clr_nls.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "clr_nls: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "clr_nls: SKIP (no mingw)" >&2; exit 77; }

x86_64-w64-mingw32-gcc -O1 -Wall -ffreestanding -fno-builtin -mno-stack-arg-probe -nostdlib -e entry -o "$exe" \
    "$root/tests/clr_nls_probe.c" -lkernel32 -lntdll \
    || { echo "clr_nls: mingw compile failed"; exit 1; }
"$bin" -r "$rt" "$exe" -o "$out" >"$out.relink.log" 2>&1 || { cat "$out.relink.log"; echo "clr_nls: relink failed"; exit 1; }
grep -q ', 0 unimplemented' "$out.relink.log" || { grep -i unimpl "$out.relink.log"; echo "clr_nls: unimplemented imports"; exit 1; }
ANYWIN_STRICT=1 timeout 60 "$out" >"$log" 2>&1
rc=$?
grep -v '=ok$' "$log"
if [ $rc -ne 0 ] || ! grep -q '^failures=0$' "$log"; then echo "clr_nls: FAILED (exit $rc, log $log)" >&2; exit 1; fi
echo "clr_nls: ok ($(grep -c '=ok$' "$log") checks)"
