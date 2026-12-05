#!/bin/bash
# kernel32 CreateFileMapping(SEC_IMAGE) + MapViewOfFile(Ex) of a PE DLL (tests/k32_mapimage_probe.c).
# A small mingw DLL (an exported pointer to an exported variable, so it has a base relocation, a
# .data and a .text section) is built here and the probe maps it: the views must lay the image out
# the way the loader does. Each probe run must print "done fails=0". x86-64 only.
# Usage: tests/k32_mapimage.sh [build-dir]     exit 0 PASS, 77 SKIP (no mingw), else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/k32_mapimage

command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_mapimage: SKIP (no mingw)"; exit 77; }
[ -x "$bin" ] && [ -f "$rt" ] || { echo "k32_mapimage: run make first" >&2; exit 2; }
rm -rf "$work"
mkdir -p "$work"

cat >"$work/imgtest.c" <<'EOF'
__declspec(dllexport) int aw_target = 42;
__declspec(dllexport) void *aw_ptr = &aw_target;
__declspec(dllexport) const char aw_text[] = "anywin image view";
__declspec(dllexport) int aw_fn(void) { return aw_target; }
EOF
x86_64-w64-mingw32-gcc -O1 -shared -o "$work/imgtest.dll" "$work/imgtest.c" || exit 2
x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/probe.exe" "$root/tests/k32_mapimage_probe.c" || exit 2

"$bin" "$work/probe.exe" -o "$work/probe" -r "$rt" >"$work/relink.log" 2>&1 || { cat "$work/relink.log"; exit 1; }
if grep -q "not implemented" "$work/relink.log"; then
    grep "not implemented" "$work/relink.log"
    exit 1
fi

home=$(mktemp -d "$work/home.XXXXXX")
(cd "$work" && HOME=$home timeout 60 ./probe imgtest.dll) >"$work/run.log" 2>&1
rc=$?
cat "$work/run.log"
if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/run.log"; then
    echo "k32_mapimage: FAILED (exit $rc)"
    exit 1
fi
echo "k32_mapimage: ok ($(grep -c '^ok ' "$work/run.log") checks)"
exit 0
