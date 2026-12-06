#!/bin/bash
# anywin --list reports the P/Invokes of a managed assembly next to the program (tool/anywin.c,
# read_pinvokes): each method's library and function, whether the runtime implements it (the exact
# name, or with the W/A suffix of its charset unless ExactSpelling), and nothing for a library the
# runtime does not emulate. The assembly (tests/managed_pinvoke_probe.cs) is compiled here with the
# SDK's csc against the shared framework's System.Private.CoreLib: no binary is checked in.
# Usage: tests/managed_pinvoke.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
[ -x "$bin" ] || { echo "managed_pinvoke: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "managed_pinvoke: SKIP (no mingw)"; exit 77; }
command -v dotnet >/dev/null 2>&1 || { echo "managed_pinvoke: SKIP (no dotnet)"; exit 77; }
dn=$(dirname "$(readlink -f "$(command -v dotnet)")")
csc=$(ls "$dn"/sdk/*/Roslyn/bincore/csc.dll 2>/dev/null | tail -n 1)
corelib=$(ls "$dn"/shared/Microsoft.NETCore.App/*/System.Private.CoreLib.dll 2>/dev/null | tail -n 1)
[ -n "$csc" ] && [ -n "$corelib" ] || { echo "managed_pinvoke: SKIP (no csc.dll or CoreLib next to dotnet)"; exit 77; }

work=$build/managed_pinvoke
rm -rf "$work"
mkdir -p "$work"
dotnet "$csc" -nologo -nostdlib -noconfig -target:library -out:"$work/ManagedPinvokeProbe.dll" \
    -r:"$corelib" "$root/tests/managed_pinvoke_probe.cs" >"$work/csc.log" 2>&1 || {
    cat "$work/csc.log"
    echo "managed_pinvoke: FAIL (the assembly did not compile)"
    exit 1
}
x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/host.exe" "$root/tests/managed_pinvoke_host.c" || exit 1

out=$("$bin" --list -r "$rt" "$work/host.exe" 2>"$work/list.err")
rc=$?
printf '%s\n' "$out" | grep -E '^pinv|^# managed' | sed 's/^/  /'

fails=0
expect() { # expect DESCRIPTION REGEX: a line of the listing matches
    if printf '%s\n' "$out" | grep -qE "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}
absent() { # absent DESCRIPTION REGEX: no line matches
    if printf '%s\n' "$out" | grep -qE "$2"; then echo "FAIL $1"; fails=$((fails + 1)); else echo "ok   $1"; fi
}
[ $rc -eq 0 ] || { echo "FAIL --list exits $rc"; fails=$((fails + 1)); }
# the library is written as in the metadata: "kernel32.dll" or "kernel32"
K='kernel32(\.dll)?'
expect "exact name is implemented" "^pinv ok +ManagedPinvokeProbe\\.dll +${K} +GetLastError\$"
expect "Unicode charset: CreateFile is implemented as CreateFileW" "^pinv ok +ManagedPinvokeProbe\\.dll +${K} +CreateFile\$"
expect "ExactSpelling: CreateFile is not implemented under its exact name" "^pinv MISS +ManagedPinvokeProbe\\.dll +${K} +CreateFile\$"
expect "a missing function of an emulated library is MISS" "^pinv MISS +ManagedPinvokeProbe\\.dll +${K} +AnywinNoSuchFunction\$"
absent "a library that is not a Windows DLL is not listed" 'SystemNative|libSystem|SDL_Init|SDL2'
expect "summary counts the four P/Invokes and the two missing" \
    '^# managed P/Invokes: 4 \(2 not implemented\), from 1 managed assembly$'
[ $fails -eq 0 ] && echo "managed_pinvoke: PASS" || { echo "managed_pinvoke: FAIL ($fails)"; exit 1; }
