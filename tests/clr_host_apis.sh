#!/bin/bash
# APIs a managed runtime host calls at startup (tests/clr_host_apis_probe.c): the WER runtime
# exception module registration (k32_wer.c), ETW provider registration, event writes and activity
# ids, per thread (advapi32_etw.c), and the locale-name NLS queries (k32_nls.c, k32_locale.c,
# k32_localedata.c). Built for x86-64 and, when libanywin32.o and an i686 mingw exist, x86.
# Each probe run must print "done fails=0".
# Usage: tests/clr_host_apis.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/clr_host_apis
[ -x "$bin" ] || { echo "clr_host_apis: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "clr_host_apis: SKIP (no mingw)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
run() { # run ARCH RUNTIME
    local d=$work/$1 home rc
    mkdir -p "$d"
    $1-w64-mingw32-gcc -O1 -Wall -o "$d/probe.exe" "$root/tests/clr_host_apis_probe.c" || return 1
    "$bin" "$d/probe.exe" -o "$d/probe" -r "$2" >"$d/relink.log" 2>&1 || { cat "$d/relink.log"; return 1; }
    if grep -q "not implemented" "$d/relink.log"; then
        grep "not implemented" "$d/relink.log"
        return 1
    fi
    home=$(mktemp -d "$d/home.XXXXXX")
    (cd "$d" && HOME=$home timeout 60 ./probe) >"$d/run.log" 2>&1
    rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$d/run.log"; then
        grep -v '^ok ' "$d/run.log" | sed 's/^/  /'
        return 1
    fi
    echo "clr_host_apis: $1 ok ($(grep -c '^ok ' "$d/run.log") checks)"
}
run x86_64 "$build/libanywin.o" || { echo "clr_host_apis: x86_64 FAILED"; fails=1; }
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run i686 "$build/libanywin32.o" || { echo "clr_host_apis: i686 FAILED"; fails=1; }
else
    echo "clr_host_apis: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi
exit $fails
