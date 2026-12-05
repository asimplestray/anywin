#!/bin/bash
# Winsock SO_EXCLUSIVEADDRUSE probe: the option must be accepted and leave the socket exclusive.
# libcurl's threaded resolver sets it before binding its wakeup socketpair and fails hard when the
# call is refused, so this is the regression test for that path. Deterministic, loopback only.
# Usage: tests/net_exclusive.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/net_exclusive_probe.exe
out=$build/net_exclusive
log=$build/net_exclusive.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "net_exclusive: run make first" >&2; exit 2; fi
if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    echo "net_exclusive: SKIP (no mingw)" >&2
    exit 77
fi

x86_64-w64-mingw32-gcc -O1 -Wall -o "$exe" "$root/tests/net_exclusive_probe.c" -lws2_32 \
    || { echo "net_exclusive: mingw compile failed"; exit 1; }
"$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 \
    || { echo "net_exclusive: relink failed (log: $out.relink.log)"; exit 1; }
timeout 60 "$out" >"$log" 2>&1
rc=$?
cat "$log"
if [ $rc -ne 0 ] || grep -q '^FAIL' "$log" || ! grep -q '^net_exclusive: ok$' "$log"; then
    echo "net_exclusive: FAILED (exit $rc)" >&2
    exit 1
fi
echo "net_exclusive: ok"
