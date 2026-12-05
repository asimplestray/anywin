#!/bin/bash
# WM_GETMINMAXINFO size limits (tests/user32_minmax_probe.c) on CreateWindow, SetWindowPos,
# MoveWindow and sizes set by the window manager (xdotool), as a 64-bit and a 32-bit program.
# Usage: tests/user32_minmax.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe user32_minmax "${1:-$root/build}"
