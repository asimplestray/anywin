#!/bin/bash
# Registry default values (RegOpenKey, RegSetValue, RegQueryValue: A and W), GetDriveTypeA and
# GetVolumeInformation (A and W), and FatalAppExitA/W. Relinks tests/reg_volume_probe.c and
# tests/fatal_appexit_probe.c for x86 (against libanywin32.o) and x86-64 (against libanywin.o),
# runs them with a private HOME (the registry lives there), and checks the exit codes.
# The fatal probe must exit 255 and print its message on stderr.
# Usage: tests/reg_volume.sh [build-dir]   exit 0 PASS, 1 FAIL, 2 build missing, 77 SKIP
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/reg_volume
status=0

if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "reg_volume: run make first" >&2; exit 2; fi
for t in x86_64-w64-mingw32-gcc i686-w64-mingw32-gcc; do
    command -v "$t" >/dev/null 2>&1 || { echo "reg_volume: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

relink() { # relink EXE RUNTIME OUT: no unimplemented import may be left
    "$bin" "$1" -o "$3" -r "$2" >"$3.relink.log" 2>&1 || { cat "$3.relink.log"; return 1; }
    if grep -q "not implemented" "$3.relink.log"; then
        grep "not implemented" "$3.relink.log"
        return 1
    fi
}

check() { # name, exit status of the test
    if [ "$2" = 0 ]; then echo "PASS $1"; else echo "FAIL $1"; status=1; fi
}

for arch in x64 x86; do
    if [ $arch = x64 ]; then
        cc=x86_64-w64-mingw32-gcc
        rt=$build/libanywin.o
    else
        cc=i686-w64-mingw32-gcc
        rt=$build/libanywin32.o
        [ -f "$rt" ] || { echo "reg_volume: SKIP x86 (no libanywin32.o: no 32-bit C library to build it)" >&2; continue; }
    fi
    for probe in reg_volume fatal_appexit; do
        exe=$work/${probe}_${arch}.exe
        out=$work/${probe}_${arch}
        "$cc" -O1 -Wall -o "$exe" "$root/tests/${probe}_probe.c" || { echo "reg_volume: $cc compile failed"; status=1; continue; }
        relink "$exe" "$rt" "$out" || { echo "reg_volume: $probe $arch relink failed"; status=1; continue; }
    done

    # registry and volumes: a private HOME, so the registry starts empty
    home=$work/home_$arch
    mkdir -p "$home"
    log=$work/reg_volume_$arch.log
    HOME="$home" timeout 60 "$work/reg_volume_$arch" >"$log" 2>&1
    rc=$?
    cat "$log"
    ok=1
    [ $rc -eq 0 ] && grep -q '^done fails=0$' "$log" && ! grep -q '^FAIL' "$log" || ok=0
    check "registry, drives and volumes ($arch, exit $rc)" $((1 - ok))

    # FatalAppExit: exit 255 and the message on stderr
    for mode in A W; do
        if [ $mode = A ]; then arg=; msg="anywin fatal ansi message"; else arg=w; msg="anywin fatal wide message"; fi
        err=$work/fatal_${arch}_$mode.err
        HOME="$home" timeout 60 "$work/fatal_appexit_$arch" $arg >/dev/null 2>"$err"
        rc=$?
        ok=1
        [ $rc -eq 255 ] && grep -qxF "$msg" "$err" || ok=0
        check "FatalAppExit$mode ($arch, exit $rc, stderr in $err)" $((1 - ok))
    done
done

exit $status
