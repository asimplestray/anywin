#!/bin/bash
# GL through the real SuperTuxKart SDL2.dll: relinks tests/stk_gl_sdl_probe.c + SDL2.dll and runs it under a
# private Xvfb.  Usage: tests/stk_gl_sdl.sh [build-dir]   exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
src=$root/tests/stk_gl_sdl_probe.c
dll=$root/build/tuxkart/build-x86_64/bin/SDL2.dll
work=$build/stk_gl_sdl.d
out=$build/stk_gl_sdl
log=$build/stk_gl_sdl.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "stk_gl_sdl: run make BUILD=$(basename "$build") first" >&2; exit 2; fi
if [ ! -f "$dll" ]; then echo "stk_gl_sdl: SKIP (no SDL2.dll)" >&2; exit 77; fi
if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then echo "stk_gl_sdl: SKIP (no mingw)" >&2; exit 77; fi
if ! command -v xvfb-run >/dev/null 2>&1; then echo "stk_gl_sdl: SKIP (no xvfb-run)" >&2; exit 77; fi

rm -rf "$work"; mkdir -p "$work"
cp "$dll" "$work/SDL2.dll"
x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/probe.exe" "$src" "$work/SDL2.dll" \
    || { echo "stk_gl_sdl: mingw compile failed"; exit 1; }
"$bin" "$work/probe.exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 \
    || { cat "$out.relink.log" >&2; echo "stk_gl_sdl: relink failed"; exit 1; }

# The program draws through GLX, so it needs the X11 backend: on a developer's Wayland session
# the backend would (correctly) pick Wayland and refuse GL, and this would test the refusal
# instead of the GL path.  Xvfb provides the X server; ANYWIN_BACKEND pins the backend.
ANYWIN_STRICT=1 ANYWIN_BACKEND=x11 timeout 120 xvfb-run -a -s "-screen 0 1280x720x24" "$out" ${GLSDL_HOLD:-} >"$log" 2>&1
status=$?
cat "$log"
if [ $status -ne 0 ]; then echo "stk_gl_sdl: FAIL (exit $status)"; exit 1; fi
if grep -q '^FAIL' "$log"; then echo "stk_gl_sdl: FAIL"; exit 1; fi
grep -q '^gl_sdl_probe: .* 0 failures' "$log" || { echo "stk_gl_sdl: FAIL (no summary)"; exit 1; }
echo "stk_gl_sdl: PASS"
exit 0
