#!/bin/bash
# msvcr110 C++ runtime: relinks tests/msvcrt_cxx110_probe.c (hand-built std::exception / bad_cast /
# type_info objects) and runs it under ANYWIN_STRICT=1. Covers the std::exception family, bad_cast, the
# type_info members and __clean_type_info_names_internal, the C++ _set_new_handler, the exception_ptr
# helpers under msvcrt, __CppXcptFilter, the __crt* unhandled-exception helpers and the context captures.
# Needs clang (decorated asm labels) and MinGW-w64 (link, dlltool): SKIP without them.
# Usage: tests/msvcrt_cxx110.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/msvcrt_cxx110
log=$work/run.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "msvcrt_cxx110: run make first" >&2; exit 2; fi
for t in clang x86_64-w64-mingw32-gcc x86_64-w64-mingw32-dlltool x86_64-w64-mingw32-nm; do
    command -v $t >/dev/null 2>&1 || { echo "msvcrt_cxx110: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

clang --target=x86_64-w64-mingw32 -fms-extensions -O1 -ffreestanding -fno-builtin -mno-stack-arg-probe \
    -Wall -Wno-unused-function -c "$root/tests/msvcrt_cxx110_probe.c" -o "$work/probe.o" 2>"$work/cc.log" \
    || { cat "$work/cc.log"; echo "msvcrt_cxx110: clang compile failed"; exit 1; }

# the import library: every msvcr110 symbol the probe leaves undefined
{
    echo "LIBRARY msvcr110.dll"
    echo "EXPORTS"
    x86_64-w64-mingw32-nm -u "$work/probe.o" | sed -n 's/^.* U __imp_//p' | grep -E '^(\?|_)' | sort -u
} >"$work/msvcr110.def"
x86_64-w64-mingw32-dlltool -d "$work/msvcr110.def" -l "$work/libmsvcr110.a" -D msvcr110.dll \
    || { echo "msvcrt_cxx110: dlltool failed"; exit 1; }
x86_64-w64-mingw32-gcc -nostdlib -e entry -o "$work/probe.exe" "$work/probe.o" "$work/libmsvcr110.a" -lkernel32 \
    || { echo "msvcrt_cxx110: link failed"; exit 1; }

"$bin" -r "$rt" "$work/probe.exe" -o "$work/probe" \
    >"$work/relink.log" 2>&1 \
    || { cat "$work/relink.log"; echo "msvcrt_cxx110: relink failed"; exit 1; }
if grep -q 'not implemented' "$work/relink.log"; then
    grep 'not implemented' "$work/relink.log"
    echo "msvcrt_cxx110: unimplemented imports"
    exit 1
fi

ANYWIN_STRICT=1 timeout 60 "$work/probe" >"$log" 2>&1
rc=$?
grep -v '=ok$' "$log"
if [ $rc -ne 0 ] || ! grep -q '^failures=0$' "$log"; then
    echo "msvcrt_cxx110: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "msvcrt_cxx110: ok ($(grep -c '=ok$' "$log") checks)"
