#!/bin/bash
# kernel32 overlapped named pipes (tests/k32_pipe_overlapped_probe.c): pending ConnectNamedPipe with
# an OVERLAPPED, ERROR_PIPE_CONNECTED for a client that came first, CancelIoEx of a pending connect,
# DisconnectNamedPipe and reconnect, and completion through an I/O completion port. Each probe run
# must print "done fails=0". x86-64 only.
# Usage: tests/k32_pipe_overlapped.sh [build-dir]     exit 0 PASS, 77 SKIP (no mingw), else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/k32_pipe_overlapped

command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "k32_pipe_overlapped: SKIP (no mingw)"; exit 77; }
[ -x "$bin" ] && [ -f "$rt" ] || { echo "k32_pipe_overlapped: run make first" >&2; exit 2; }
rm -rf "$work"
mkdir -p "$work"

x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/probe.exe" "$root/tests/k32_pipe_overlapped_probe.c" || exit 2
"$bin" "$work/probe.exe" -o "$work/probe" -r "$rt" >"$work/relink.log" 2>&1 || { cat "$work/relink.log"; exit 1; }
if grep -q "not implemented" "$work/relink.log"; then
    grep "not implemented" "$work/relink.log"
    exit 1
fi

home=$(mktemp -d "$work/home.XXXXXX")
(cd "$work" && HOME=$home timeout 120 ./probe) >"$work/run.log" 2>&1
rc=$?
cat "$work/run.log"
if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$work/run.log"; then
    echo "k32_pipe_overlapped: FAILED (exit $rc)"
    exit 1
fi
echo "k32_pipe_overlapped: ok ($(grep -c '^ok ' "$work/run.log") checks)"
exit 0
