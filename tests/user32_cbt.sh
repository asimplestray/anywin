#!/bin/bash
# WH_CBT hook codes and low-level keyboard / mouse hooks fed by SendInput (tests/user32_cbt_probe.c),
# as a 64-bit and a 32-bit program.
# Usage: tests/user32_cbt.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe user32_cbt "${1:-$root/build}"
