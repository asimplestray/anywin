#!/bin/bash
# Window properties, thread window lists and window regions (tests/user32_wndenum_probe.c), as a
# 64-bit and a 32-bit program: EnumProps(Ex)A/W, EnumThreadWindows, SetWindowRgn, GetWindowRgn and
# GetWindowRgnBox.
# Usage: tests/user32_wndenum.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe user32_wndenum "${1:-$root/build}" -lgdi32
