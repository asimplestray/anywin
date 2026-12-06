#!/bin/bash
# shlwapi, ole32, user32 and imm32 exports that a self-unpacking DLL resolves with GetProcAddress at
# attach time: PathFindFileName, PathRemoveFileSpec, PathFileExists, OleInitialize, RegisterDragDrop /
# RevokeDragDrop, ReleaseStgMedium, CreateIconFromResourceEx, ClipCursor with an empty rectangle and
# ImmGetCompositionFont (see tests/win32_shell_ole_probe.c). Built for x86-64 and, when the toolchain and
# libanywin32.o exist, x86.
# Usage: tests/win32_shell_ole.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/win32_shell_ole
[ -x "$bin" ] || { echo "win32_shell_ole: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "win32_shell_ole: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
run() { # run ARCH RUNTIME
    local d=$work/$1 home
    mkdir -p "$d"
    $1-w64-mingw32-gcc -O1 -Wall -o "$d/probe.exe" "$root/tests/win32_shell_ole_probe.c" \
        -lshlwapi -lole32 -luser32 -lgdi32 -limm32 || return 1
    "$bin" "$d/probe.exe" -o "$d/probe" -r "$2" >"$d/relink.log" 2>&1 || { cat "$d/relink.log"; return 1; }
    if grep -q "not implemented" "$d/relink.log"; then
        grep "not implemented" "$d/relink.log"
        return 1
    fi
    home=$(mktemp -d "$d/home.XXXXXX")
    (cd "$d" && HOME=$home timeout 60 ./probe) >"$d/run.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$d/run.log"; then
        sed 's/^/  /' "$d/run.log"
        return 1
    fi
    echo "win32_shell_ole: $1 ok ($(grep -c '^ok ' "$d/run.log") checks)"
}
run x86_64 "$build/libanywin.o" || { echo "win32_shell_ole: x86_64 FAILED"; fails=1; }
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run i686 "$build/libanywin32.o" || { echo "win32_shell_ole: i686 FAILED"; fails=1; }
else
    echo "win32_shell_ole: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi
exit $fails
