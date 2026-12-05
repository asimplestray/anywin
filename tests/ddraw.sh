#!/bin/bash
# DirectDraw (ddraw.dll), minimal: builds tests/ddraw_probe.c with MinGW for x86-64 and x86, relinks it and runs it
# under Xvfb (the display mode comes from the screen). DirectDrawCreateEx, GetCaps, GetAvailableVidMem,
# GetDisplayMode, EnumDisplayModes, the older interfaces, enumeration, the COM class, the unsupported surface calls.
# Every run must end with "done fails=0".
# Usage: tests/ddraw.sh [build-dir]    exit 0 PASS, 77 SKIP (no MinGW or Xvfb), 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/ddraw
if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "ddraw: run make first" >&2; exit 2; fi
for t in x86_64-w64-mingw32-gcc xvfb-run; do
    command -v $t >/dev/null 2>&1 || { echo "ddraw: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"
fails=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fails=$((fails + 1)); }

# probe NAME COMPILER RUNTIME: compile, relink (no unimplemented import may be left), run under Xvfb
probe() {
    local name=$1 cc=$2 rt=$3
    $cc -O1 -Wall -o "$work/$name.exe" "$root/tests/ddraw_probe.c" -lddraw -ldxguid -lole32 || { bad "$name: compile failed"; return; }
    "$bin" "$work/$name.exe" -o "$work/$name" -r "$rt" >"$work/$name.relink.log" 2>&1 || { cat "$work/$name.relink.log"; bad "$name: relink failed"; return; }
    if grep -q "not implemented\|[1-9][0-9]* unimplemented" "$work/$name.relink.log"; then
        grep "not implemented\|unimplemented" "$work/$name.relink.log"
        bad "$name: unimplemented import"
        return
    fi
    file "$work/$name" | grep -q "statically linked" || bad "$name: not a static ELF"
    (cd "$work" && timeout 60 xvfb-run -a -s "-screen 0 1024x768x24" ./"$name") >"$work/$name.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/$name.log" || grep -q '^FAIL' "$work/$name.log"; then
        bad "$name (exit $rc)"
        sed 's/^/      /' "$work/$name.log" | tail -30
    else
        ok "$name ($(grep -c '^ok ' "$work/$name.log") checks; $(grep '^# video memory' "$work/$name.log"))"
    fi
}

probe ddraw64 x86_64-w64-mingw32-gcc "$build/libanywin.o"
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    probe ddraw32 i686-w64-mingw32-gcc "$build/libanywin32.o"
else
    echo "  skip x86 (no libanywin32.o or no i686-w64-mingw32-gcc)"
fi

if [ $fails -ne 0 ]; then
    echo "ddraw: FAILED ($fails)"
    exit 1
fi
echo "ddraw: ok"
