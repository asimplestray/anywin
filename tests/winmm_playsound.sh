#!/bin/bash
# PlaySound (tests/winmm_playsound_probe.c + .rc), as a 64-bit and a 32-bit program: static, so
# without an output device. When an audio server answers, the 64-bit probe is also relinked
# dynamically (the audio exception in AGENTS.md) and run with a device: the sounds are silent.
# Usage: tests/winmm_playsound.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
gui_probe winmm_playsound "$build" -lwinmm
status=$?
[ $status = 0 ] || exit $status

work=$build/winmm_playsound.x86_64
if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1 && [ -f "$work/winmm_playsound.exe" ]; then
    "$build/anywin" --dynamic "$work/winmm_playsound.exe" -o "$work/winmm_playsound.dyn" -r "$build/libanywin.o" \
        >"$work/dyn.relink.log" 2>&1 || { cat "$work/dyn.relink.log"; echo "winmm_playsound: dynamic relink failed"; exit 1; }
    out=$(cd "$work" && timeout 60 ./winmm_playsound.dyn 2>&1)
    echo "$out" | sed 's/^/[dynamic] /'
    if echo "$out" | grep -q "^FAIL" || ! echo "$out" | tail -1 | grep -q "winmm_playsound: 0 failures"; then
        echo "winmm_playsound: dynamic FAIL"
        exit 1
    fi
    echo "$out" | grep -q "output devices: [1-9]" || echo "winmm_playsound: dynamic run found no device"
    echo "winmm_playsound: dynamic ok"
fi
exit 0
