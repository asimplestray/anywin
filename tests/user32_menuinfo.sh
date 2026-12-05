#!/bin/bash
# Menus and accelerators (tests/user32_menuinfo_probe.c + .rc), as a 64-bit and a 32-bit program:
# MENUITEMINFO get/set/insert, GetMenuString, default items, LoadMenu (MENU and MENUEX templates),
# LoadMenuIndirect, LoadAccelerators, Copy/CreateAcceleratorTable and TranslateAccelerator.
# Usage: tests/user32_menuinfo.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe user32_menuinfo "${1:-$root/build}"
