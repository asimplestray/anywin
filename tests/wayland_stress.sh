#!/bin/bash
# Wayland backend stress test (runtime/wayland.c).
#
# tests/wayland.sh checks that each behaviour is correct once.  This one checks that the backend stays
# correct under load: an event burst far larger than any queue, a storm of compositor resizes, a window
# destroyed while its buffers are still held, a recycled window id, many windows at once, and repeated
# clipboard ownership changes.
#
# Usage: tests/wayland_stress.sh [work-dir]      (default: build/tests/wayland_stress)
# Exit 0 = PASS, 77 = SKIP (no wayland-server / wayland-scanner), otherwise FAIL.
set -u
trap '' PIPE   # the mock exits while the script may still write a command to its fifo
root=$(cd "$(dirname "$0")/.." && pwd)
# tests/run.sh hands over the build directory; a developer may hand over a scratch directory instead.
# `work` is scratch space and must be an absolute path, because libwayland insists that
# XDG_RUNTIME_DIR (which lives under it) be absolute.
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
if [ -f "$build/libanywin.o" ]; then
    work=$build/tests/wayland_stress
else
    work=$build
    case $work in
        */tests/wayland|*/tests/wayland_stress) build=$(dirname "$(dirname "$work")") ;;
    esac
    [ -f "$build/libanywin.o" ] || build=$root/build
fi
mkdir -p "$work" || exit 1
CF="-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers \
-fno-pie -mcmodel=large -fno-stack-protector -fcf-protection=none -fno-strict-aliasing \
-D_FILE_OFFSET_BITS=64 -I$root/runtime"

fails=0
pass() { printf '%-40s PASS\n' "$1"; }
bad()  { printf '%-40s FAIL (%s)\n' "$1" "$2"; fails=$((fails + 1)); }
skip() { printf '%-40s SKIP (no %s)\n' "$1" "$2"; exit 77; }

command -v wayland-scanner >/dev/null 2>&1 || skip wayland_stress wayland-scanner
pkg-config --exists wayland-server 2>/dev/null || skip wayland_stress wayland-server

# libwayland puts its socket in XDG_RUNTIME_DIR and both sides look there; a CI container has no
# session and therefore none, so use a private directory of our own (see tests/wayland.sh).
wrt="$work/runtime"
rm -rf "$wrt"
mkdir -p "$wrt" && chmod 700 "$wrt" || exit 1
export XDG_RUNTIME_DIR="$wrt"

proto_dirs="/usr/share/qt6/wayland/protocols /usr/share/wayland-protocols"
find_xml() {
    for d in $proto_dirs; do
        f=$(find "$d" -name "$1" -print -quit 2>/dev/null)
        [ -n "$f" ] && { echo "$f"; return 0; }
    done
    return 1
}
xs_xml=$(find_xml xdg-shell.xml) || skip wayland_stress "xdg-shell.xml"
cs_xml=$(find_xml cursor-shape-v1.xml) || skip wayland_stress "cursor-shape-v1.xml"
tb_xml=$(find_xml tablet-unstable-v2.xml) || skip wayland_stress "tablet-unstable-v2.xml"

# vendored, because not every distro installs the unstable protocol XMLs (see tests/wayland.sh)
pc_xml="$root/tests/protocols/pointer-constraints-unstable-v1.xml"

wayland-scanner server-header "$xs_xml" "$work/xdg_shell_server.h" &&
    wayland-scanner private-code "$xs_xml" "$work/xdg_shell_server.c" &&
    wayland-scanner server-header "$cs_xml" "$work/cursor_shape_server.h" &&
    wayland-scanner private-code "$cs_xml" "$work/cursor_shape_server.c" &&
    wayland-scanner private-code "$tb_xml" "$work/tablet_server.c" &&
    wayland-scanner server-header "$pc_xml" "$work/pointer_constraints_server.h" &&
    wayland-scanner private-code "$pc_xml" "$work/pointer_constraints_server.c" ||
    { bad "generate server protocol" "see wayland-scanner output"; exit 1; }

if ! cc $CF -D_GNU_SOURCE -I"$work" -o "$work/mock_wayland" \
        "$root/tests/mock_wayland.c" "$work/xdg_shell_server.c" \
        "$work/cursor_shape_server.c" "$work/tablet_server.c" \
        "$work/pointer_constraints_server.c" \
        $(pkg-config --cflags --libs wayland-server xkbcommon) 2>"$work/mock_build.log"; then
    bad "build mock compositor" "see $work/mock_build.log"
    exit 1
fi
pass "build mock compositor"

if ! cc $CF -o "$work/wayland_stress" "$root/tests/wayland_stress.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/build.log"; then
    bad "build stress harness" "see $work/build.log"
    exit 1
fi
pass "build stress harness"

rm -f "$work/in" "$work/out"
mkfifo "$work/in" || exit 1
"$work/mock_wayland" <"$work/in" >"$work/out" 2>"$work/mock_err.log" &
mock_pid=$!
exec 9>"$work/in"

cleanup() {
    # The mock compositor stops reading its stdin once the last client disconnects, so "quit" may never
    # be handled.  Ask politely, give it a moment, then kill it: this is a test fixture, and the suite
    # must never hang.
    echo quit >&9 2>/dev/null || true
    exec 9>&- 2>/dev/null
    for _ in $(seq 1 20); do
        kill -0 $mock_pid 2>/dev/null || break
        sleep 0.05
    done
    kill -9 $mock_pid 2>/dev/null
    wait $mock_pid 2>/dev/null
    rm -f "$work/in"
}
trap cleanup EXIT

for _ in $(seq 1 50); do
    [ -s "$work/out" ] && break
    sleep 0.1
done
sock=$(head -1 "$work/out" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
[ -n "${sock:-}" ] || { bad "compositor startup" "no SOCKET line"; exit 1; }
pass "compositor startup"

log="$work/client.log"
WAYLAND_DISPLAY=$sock ANYWIN_BACKEND=wayland "$work/wayland_stress" 20000 \
    >"$log" 2>"$work/client_err.log" &
client_pid=$!

# wait until the client has its first window and is reading events
win=""
for _ in $(seq 1 150); do
    win=$(grep -m1 '^WINDOW ' "$log" 2>/dev/null)
    [ -n "$win" ] && break
    sleep 0.1
done
if [ -z "$win" ]; then
    bad "client window" "no WINDOW line; see $log $work/client_err.log"
    kill $client_pid 2>/dev/null
    exit 1
fi
pass "client window"

# The burst is 400 press/release pairs plus a motion per pair -- 800 events, twice the old 512-slot
# queue.  A queue that overflows by dropping events arbitrarily hands the application a release without
# its press (a key stuck down) or a press without its release.
#
# Wait for the client to say it is about to read the burst, so the events are not delivered while it is
# still draining the first window's expose.
for _ in $(seq 1 150); do
    grep -q '^BURST_READY' "$log" 2>/dev/null && break
    sleep 0.1
done
printf 'pointer ENTER 20 20\nkbd-enter\nrepeat-info 20 100\nburst 30 400\n' >&9
sleep 2.0
printf 'resize-storm 10\n' >&9

# wait for the client to finish all of its checks (it has a fixed amount of work to do)
for _ in $(seq 1 400); do
    grep -q 'STRESS RESULT' "$log" 2>/dev/null && break
    kill -0 $client_pid 2>/dev/null || break
    sleep 0.1
done

if kill -0 $client_pid 2>/dev/null; then
    bad "client finished" "still running"
    kill $client_pid 2>/dev/null
fi
wait $client_pid 2>/dev/null

backend=$(grep -m1 '^STRESS backend' "$log")
case "$backend" in
    *wayland*) pass "backend is wayland" ;;
    *)         bad "backend is wayland" "${backend:-no backend line}" ;;
esac

# Each STRESS line is a self-contained check; the harness has already decided PASS/FAIL, so just relay
# its verdict.  A missing line is a failure, not a pass.
for name in window-up burst-keys-paired burst-not-empty resize-storm destroy-in-flight id-reuse \
            id-distinct geometry-sane clipboard-last-wins clipboard-empty clipboard-cleared \
            many-windows many-windows-destroyed alive-after-stress; do
    line=$(grep -m1 "^STRESS $name " "$log" 2>/dev/null)
    case "$line" in
        *" PASS"*) pass "$name" ;;
        *" FAIL"*) bad "$name" "${line#STRESS $name }" ;;
        *)         bad "$name" "no result line" ;;
    esac
done

# The burst must actually have arrived, or burst-keys-paired would pass on an empty queue.
burst=$(grep -m1 '^BURST ' "$log")
bk=$(echo "$burst" | sed -n 's/.*keys=\([0-9]*\).*/\1/p')
if [ "${bk:-0}" -ge 300 ]; then
    pass "burst delivered (${bk} presses)"
else
    bad "burst delivered" "$burst"
fi

# A key that is never released must not leave the connection dead: the client survived everything.
if grep -q '^STRESS RESULT DONE' "$log"; then
    pass "survived stress run"
else
    bad "survived stress run" "$(grep -m1 '^STRESS RESULT' "$log" || echo 'no result')"
fi

# Nothing the client did may have made the compositor kill it: a protocol error would show up on the
# client's stderr and libwayland would abort the connection.
if [ -s "$work/client_err.log" ]; then
    bad "no client errors" "$(head -1 "$work/client_err.log")"
else
    pass "no client errors"
fi

echo
if [ $fails -eq 0 ]; then
    echo "wayland_stress: all checks passed"
    exit 0
fi
echo "wayland_stress: $fails check(s) failed"
exit 1
