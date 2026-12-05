#!/bin/bash
# comctl32 window subclassing (SetWindowSubclass / GetWindowSubclass / RemoveWindowSubclass /
# DefSubclassProc): chain order, reference data, removal, reentrancy, WM_NCDESTROY, and the same
# functions imported by ordinal 410..413. Relinks tests/comctl32_subclass_probe.c and
# tests/comctl32_subclass_ord_probe.c; they need an X server (Xvfb through xvfb-run).
# Usage: tests/comctl32_subclass.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/comctl32_subclass_work

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "comctl32_subclass: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "comctl32_subclass: SKIP (no mingw)" >&2; exit 77; }
command -v xvfb-run >/dev/null 2>&1 || { echo "comctl32_subclass: SKIP (no xvfb-run)" >&2; exit 77; }
rm -rf "$work"; mkdir -p "$work"

x86_64-w64-mingw32-gcc -O1 -Wall -mwindows -o "$work/probe.exe" "$root/tests/comctl32_subclass_probe.c" \
    -lcomctl32 -luser32 -lkernel32 || { echo "comctl32_subclass: mingw compile failed"; exit 1; }
cat >"$work/comctl32.def" <<'DEF'
LIBRARY comctl32.dll
EXPORTS
ord410 @410 NONAME
ord411 @411 NONAME
ord412 @412 NONAME
ord413 @413 NONAME
DEF
x86_64-w64-mingw32-dlltool -d "$work/comctl32.def" -l "$work/libord.a" -D comctl32.dll \
    || { echo "comctl32_subclass: dlltool failed"; exit 1; }
x86_64-w64-mingw32-gcc -O1 -Wall -mwindows -o "$work/ord.exe" "$root/tests/comctl32_subclass_ord_probe.c" \
    "$work/libord.a" -luser32 -lkernel32 || { echo "comctl32_subclass: ordinal probe compile failed"; exit 1; }

fail=0
for p in probe ord; do
    "$bin" "$work/$p.exe" -o "$work/$p" -r "$rt" >"$work/$p.relink.log" 2>&1 \
        || { cat "$work/$p.relink.log"; echo "comctl32_subclass: relink of $p failed"; exit 1; }
    grep -q ', 0 unimplemented' "$work/$p.relink.log" \
        || { grep -i unimpl "$work/$p.relink.log"; echo "comctl32_subclass: unimplemented imports in $p"; fail=1; }
    ANYWIN_STRICT=1 timeout 60 xvfb-run -a -s "-screen 0 800x600x24" "$work/$p" >"$work/$p.log" 2>&1
    rc=$?
    grep -v '^ok ' "$work/$p.log"
    if [ $rc -ne 0 ] || ! grep -q "^\(subclass\|ord\)_probe: ok" "$work/$p.log"; then
        echo "comctl32_subclass: $p FAILED (exit $rc, log $work/$p.log)" >&2
        fail=1
    fi
done
[ $fail -eq 0 ] || exit 1
echo "comctl32_subclass: ok ($(cat "$work"/probe.log "$work"/ord.log | grep -c '^ok \|_probe: ok') checks)"
