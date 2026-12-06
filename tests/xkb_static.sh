#!/bin/bash
# The static XKB keymap parser (runtime/wayland_xkb.c) must agree with libxkbcommon -- the
# implementation it replaces -- on every keycode, level and text, for layouts with the shapes the
# Wayland backend meets: US, the two-group us+ru pair the mock compositor sends, and ABNT2 (the
# reviewer's example of a layout that must keep producing its own text).  A mismatch is a bug on
# the static side: nothing here changes libxkbcommon.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
work=$build/tests/xkb_static
mkdir -p "$work"

if ! pkg-config --exists xkbcommon 2>/dev/null && [ ! -f /usr/include/xkbcommon/xkbcommon.h ]; then
    echo "xkb_static: SKIP (no libxkbcommon development files)"
    exit 77
fi
# layouts the differential run covers; SKIP when xkeyboard-config is not installed
if [ ! -d /usr/share/X11/xkb ]; then
    echo "xkb_static: SKIP (no xkeyboard-config)"
    exit 77
fi

cc -O1 -g -I"$root/runtime" -o "$work/probe" "$root/tests/xkb_static_probe.c" \
    "$root/runtime/wayland_xkb.c" "$root/runtime/keys.c" \
    $(pkg-config --cflags --libs xkbcommon 2>/dev/null || echo -lxkbcommon) 2>"$work/build.log" || {
    echo "xkb_static: build failed (see $work/build.log)"
    exit 1
}

"$work/probe" us br:abnt2 de ru fr gb:extd pt:nodeadkeys >"$work/run.log" 2>&1
rc=$?
cat "$work/run.log"
exit $rc
