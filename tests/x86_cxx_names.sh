#!/bin/bash
# The x86 decorated names the 32-bit runtime exports for the MSVC C++ library (msvcp140 and the C++ entry
# points of msvcrt) against the export tables of real 32-bit DLLs and the MSVC name mangling of clang
# (tools/x86/check_cxx_names.py, tests/x86_cxx_names.cpp).
# Usage: tests/x86_cxx_names.sh [build-dir]    exit 0 PASS, 77 SKIP (no x86 runtime, Wine's i386 DLLs or clang)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
exec python3 -I "$root/tools/x86/check_cxx_names.py" "$build/libanywin32.o"
