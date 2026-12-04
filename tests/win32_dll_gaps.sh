#!/bin/bash
# The Win32 DLL areas closed for Geometry Dash: advapi32 provider parameters/security descriptors,
# crypt32 string decoding and store objects, dbghelp symbol lookup, GDI font resources, iphlpapi,
# setupapi, shell32, user32 display configuration/SendInput/power, winmm, Winsock poll and
# overlapped send/receive, ole32 marshaling, secur32 and the locale-name/runtime lookups.
# Usage: tests/win32_dll_gaps.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/win32_dll_gaps_probe.exe
out=$build/win32_dll_gaps
log=$build/win32_dll_gaps.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "win32_dll_gaps: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "win32_dll_gaps: SKIP (no mingw)" >&2; exit 77; }

x86_64-w64-mingw32-gcc -O1 -Wall -o "$exe" "$root/tests/win32_dll_gaps_probe.c" \
    -ladvapi32 -lcrypt32 -ldbghelp -lgdi32 -liphlpapi -lole32 -lsecur32 -lsetupapi -lshell32 \
    -luser32 -lwinmm -lws2_32 -luuid || { echo "win32_dll_gaps: mingw compile failed"; exit 1; }
"$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 \
    || { cat "$out.relink.log"; echo "win32_dll_gaps: relink failed"; exit 1; }
grep -q ', 0 unimplemented' "$out.relink.log" || { grep -i unimpl "$out.relink.log"; echo "win32_dll_gaps: unimplemented imports"; exit 1; }
file "$out" | grep -q "statically linked" || { echo "win32_dll_gaps: the probe is not a static ELF"; exit 1; }

font=$(find /usr/share/fonts -name '*.ttf' 2>/dev/null | head -1)
winfont=""
if [ -n "$font" ]; then
    winfont="Z:$(echo "$font" | sed 's#/#\\#g')"
fi
ANYWIN_STRICT=1 timeout 90 "$out" "$winfont" >"$log" 2>&1
rc=$?
grep -v '^ok ' "$log"
if [ $rc -ne 0 ] || ! grep -q '^dll_gaps_probe: ok' "$log"; then
    echo "win32_dll_gaps: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "win32_dll_gaps: ok ($(grep -c '^ok ' "$log") checks)"
