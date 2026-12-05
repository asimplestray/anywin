#!/bin/bash
# shell32 file operations and ShellExecuteEx (tests/shell32_fileop_probe.c), as a 64-bit and a
# 32-bit program: SHFileOperationA/W copy, move, rename and delete, ShellExecuteExA/W errors.
# Usage: tests/shell32_fileop.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"
gui_probe shell32_fileop "${1:-$root/build}" -lshell32
