#!/bin/bash
# MSVCR110 printf/scanf exports: vswprintf_s, _vswprintf_c_l, _vsnprintf_s, _snprintf_s, _vscprintf,
# _vsnprintf_l, _vsprintf_l, sscanf_s, _sscanf_s_l, swscanf, swscanf_s and fscanf. Relinks
# tests/msvcrt_fmt110_probe.c against an import library of exactly those names and runs the ELF under
# ANYWIN_STRICT=1. The expectations were checked against the genuine msvcr110.dll (not run here).
# Needs clang (MS ABI varargs) and MinGW-w64 (dlltool, link): SKIP without them.
# Usage: tests/msvcrt_fmt110.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/msvcrt_fmt110
log=$work/run.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "msvcrt_fmt110: run make first" >&2; exit 2; fi
for t in clang x86_64-w64-mingw32-gcc x86_64-w64-mingw32-dlltool x86_64-w64-mingw32-nm; do
    command -v $t >/dev/null 2>&1 || { echo "msvcrt_fmt110: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

clang --target=x86_64-w64-mingw32 -fms-extensions -O1 -ffreestanding -fno-builtin -mno-stack-arg-probe \
    -Wall -Wno-unused-function -c "$root/tests/msvcrt_fmt110_probe.c" -o "$work/probe.o" 2>"$work/cc.log" \
    || { cat "$work/cc.log"; echo "msvcrt_fmt110: clang compile failed"; exit 1; }

# the import library: the undefined msvcr110 symbols (kernel32 comes from the MinGW import library)
{
    echo "LIBRARY msvcr110.dll"
    echo "EXPORTS"
    x86_64-w64-mingw32-nm -u "$work/probe.o" | sed -n 's/^.* U __imp_//p' | grep -E '^[A-Za-z_]' \
        | grep -vxE 'GetStdHandle|WriteFile|ExitProcess' | sort -u
} >"$work/msvcr110.def"
x86_64-w64-mingw32-dlltool -d "$work/msvcr110.def" -l "$work/libmsvcr110.a" -D msvcr110.dll \
    || { echo "msvcrt_fmt110: dlltool failed"; exit 1; }
x86_64-w64-mingw32-gcc -nostdlib -e entry -o "$work/probe.exe" "$work/probe.o" "$work/libmsvcr110.a" -lkernel32 \
    || { echo "msvcrt_fmt110: link failed"; exit 1; }

"$bin" -r "$rt" "$work/probe.exe" -o "$work/probe" \
    >"$work/relink.log" 2>&1 \
    || { cat "$work/relink.log"; echo "msvcrt_fmt110: relink failed"; exit 1; }
if grep -q 'not implemented' "$work/relink.log"; then
    grep 'not implemented' "$work/relink.log"
    echo "msvcrt_fmt110: unimplemented imports"
    exit 1
fi

# runs in the work directory: the fscanf case writes a temporary file there
(cd "$work" && ANYWIN_STRICT=1 timeout 60 ./probe >"$log" 2>&1)
rc=$?
grep -v '=ok$' "$log"
if [ $rc -ne 0 ] || ! grep -q '^failures=0$' "$log"; then
    echo "msvcrt_fmt110: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "msvcrt_fmt110: ok ($(grep -c '=ok$' "$log") checks)"
