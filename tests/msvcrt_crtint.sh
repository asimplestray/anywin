#!/bin/bash
# MSVCR110 CRT internals (runtime/msvcrt_crtint.c): _malloc_crt, _calloc_crt, _realloc_crt, _dupenv_s,
# _wcslwr_s, tmpnam, _finitef, _HUGE (data), _aligned_msize, _utime64, _chdir, _itoa_s,
# __crtGetShowWindowMode, __crtIsPackagedApp, __crtCompareStringA/W, __crtLCMapStringA/W, the
# __crtFls* and __crtInitializeCriticalSectionEx wrappers, __crtGetLocaleInfoEx and
# __crtCreateSymbolicLinkW. Relinks tests/msvcrt_crtint_probe.c against an import library of exactly
# those names (_HUGE as data) and runs the ELF under ANYWIN_STRICT=1 in its work directory, with
# ANYWIN_CRTINT_SET=hello in the environment. Only the anywin-relinked ELF is run.
# Needs clang (MS ABI) and MinGW-w64 (dlltool, link): SKIP without them.
# Usage: tests/msvcrt_crtint.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/msvcrt_crtint
log=$work/run.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "msvcrt_crtint: run make first" >&2; exit 2; fi
for t in clang x86_64-w64-mingw32-gcc x86_64-w64-mingw32-dlltool x86_64-w64-mingw32-nm; do
    command -v $t >/dev/null 2>&1 || { echo "msvcrt_crtint: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

clang --target=x86_64-w64-mingw32 -fms-extensions -O1 -ffreestanding -fno-builtin -mno-stack-arg-probe \
    -Wall -Wno-unused-function -c "$root/tests/msvcrt_crtint_probe.c" -o "$work/probe.o" 2>"$work/cc.log" \
    || { cat "$work/cc.log"; echo "msvcrt_crtint: clang compile failed"; exit 1; }

# kernel32 comes from the MinGW import library: these names are not msvcr110 exports
kernel32='GetStdHandle|WriteFile|ExitProcess|CreateFileA|CloseHandle|GetFileAttributesA|GetCurrentDirectoryA|CreateDirectoryA|RemoveDirectoryA|GetStartupInfoA|DeleteFileA|EnterCriticalSection|LeaveCriticalSection|DeleteCriticalSection|DeleteFileW'

# the import library: the undefined msvcr110 symbols; _HUGE is a data export
{
    echo "LIBRARY msvcr110.dll"
    echo "EXPORTS"
    x86_64-w64-mingw32-nm -u "$work/probe.o" | sed -n 's/^.* U __imp_//p' | grep -E '^[A-Za-z_]' \
        | grep -vxE "$kernel32" | sed 's/^_HUGE$/_HUGE DATA/' | sort -u
} >"$work/msvcr110.def"
grep -q '^_HUGE DATA$' "$work/msvcr110.def" || { echo "msvcrt_crtint: _HUGE not imported as data"; exit 1; }
x86_64-w64-mingw32-dlltool -d "$work/msvcr110.def" -l "$work/libmsvcr110.a" -D msvcr110.dll \
    || { echo "msvcrt_crtint: dlltool failed"; exit 1; }
x86_64-w64-mingw32-gcc -nostdlib -e entry -o "$work/probe.exe" "$work/probe.o" "$work/libmsvcr110.a" -lkernel32 \
    || { echo "msvcrt_crtint: link failed"; exit 1; }

"$bin" -r "$rt" "$work/probe.exe" -o "$work/probe" \
    >"$work/relink.log" 2>&1 \
    || { cat "$work/relink.log"; echo "msvcrt_crtint: relink failed"; exit 1; }
if grep -q 'not implemented' "$work/relink.log"; then
    grep 'not implemented' "$work/relink.log"
    echo "msvcrt_crtint: unimplemented imports"
    exit 1
fi

# runs in the work directory: the probe creates and removes files and a directory there
(cd "$work" && ANYWIN_CRTINT_SET=hello ANYWIN_STRICT=1 timeout 60 ./probe >"$log" 2>&1)
rc=$?
grep -v '=ok$' "$log"
if [ $rc -ne 0 ] || ! grep -q '^failures=0$' "$log"; then
    echo "msvcrt_crtint: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "msvcrt_crtint: ok ($(grep -c '=ok$' "$log") checks)"
