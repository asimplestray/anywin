#!/bin/bash
# Control items (tests/controls_items_probe.c): the tab control (TCITEM get/set/insert, selection and
# notifications, owner draw) and WM_DELETEITEM from list and combo boxes, as a 64-bit and a 32-bit program.
# Usage: tests/controls_items.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe controls_items "${1:-$root/build}" -lcomctl32
