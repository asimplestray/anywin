#!/bin/bash
# Raw input: relinks tests/user32_rawinput_probe.c and drives it under Xvfb with xdotool.
# Checks: registration and device queries; WM_INPUT for mouse buttons and keys with the right
# RAWINPUT contents; legacy WM_LBUTTONDOWN kept for the mouse, legacy key messages stopped by
# RIDEV_NOLEGACY; relative motion reported while ClipCursor keeps the pointer in a 2x2 rectangle.
# Usage: tests/user32_rawinput.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/user32_rawinput_probe.exe
out=$build/user32_rawinput
log=$build/user32_rawinput.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "user32_rawinput: run make first" >&2; exit 2; fi
for t in x86_64-w64-mingw32-gcc xvfb-run xdotool; do
    command -v $t >/dev/null 2>&1 || { echo "user32_rawinput: SKIP (no $t)" >&2; exit 77; }
done
x86_64-w64-mingw32-gcc -O1 -mwindows -o "$exe" "$root/tests/user32_rawinput_probe.c" ||
    { echo "user32_rawinput: mingw compile failed"; exit 1; }
"$bin" "$exe" -o "$out" -r "$rt" >/dev/null 2>&1 || { echo "user32_rawinput: relink failed"; exit 1; }
rm -f "$log"

xvfb-run -a -s "-screen 0 800x600x24" bash -c '
    out=$1 log=$2
    "$out" >>"$log" 2>&1 &
    pid=$!
    for _ in $(seq 1 80); do grep -q "^ready" "$log" 2>/dev/null && break; kill -0 $pid 2>/dev/null || break; sleep 0.1; done
    sleep 0.3
    xdotool mousemove 100 100; sleep 0.2
    xdotool click 1; sleep 0.3
    xdotool key a; sleep 0.3
    xdotool key v; sleep 0.3
    xdotool mousemove 150 120; sleep 0.2
    xdotool key c; sleep 0.4
    xdotool mousemove 300 250; sleep 0.4
    xdotool key q
    for _ in $(seq 1 50); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
    if kill -0 $pid 2>/dev/null; then kill $pid; echo HUNG >>"$log"; fi
    wait $pid
    echo "EXIT=$?" >>"$log"
' _ "$out" "$log"

fail=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
grep -q '^ready fails=0$' "$log" && ok "registration and device queries" || bad "registration / device queries"
grep -q '^raw mouse buttons=0x1 data=0 wparam=0$' "$log" && ok "raw left button down" || bad "raw left button down"
grep -q '^raw mouse buttons=0x2 ' "$log" && ok "raw left button up" || bad "raw left button up"
grep -q '^legacy click 100 100$' "$log" && ok "legacy WM_LBUTTONDOWN kept" || bad "legacy WM_LBUTTONDOWN missing"
grep -q '^raw key make=0x1e vk=0x41 flags=0 msg=0x100$' "$log" && ok "raw key down (A)" || bad "raw key down"
grep -q '^raw key make=0x1e vk=0x41 flags=1 msg=0x101$' "$log" && ok "raw key up (A)" || bad "raw key up"
grep -q '^buffer drained ' "$log" && ok "GetRawInputBuffer drains queued records" || bad "GetRawInputBuffer drain"
grep -q '^ok GetRawInputBuffer rejects a tiny buffer$' "$log" && ok "GetRawInputBuffer insufficient buffer" || bad "GetRawInputBuffer insufficient buffer"
grep -q '^legacy key' "$log" && bad "legacy key messages despite RIDEV_NOLEGACY" || ok "RIDEV_NOLEGACY stops WM_KEYDOWN / WM_CHAR"
grep -q '^clip sum 150 130 cursor 20[01] 15[01]$' "$log" && ok "relative motion under a tiny ClipCursor rectangle" ||
    bad "clipped relative motion: $(grep '^clip sum' "$log")"
grep -qx 'EXIT=0' "$log" && ok "clean exit" || bad "exit"
if [ $fail -ne 0 ]; then
    echo "user32_rawinput: FAIL (log: $log)" >&2
    cat "$log" >&2
    exit 1
fi
echo "user32_rawinput: PASS"
