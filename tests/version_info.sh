#!/bin/bash
# version.dll (tests/version_info_probe.c + .rc), as a 64-bit and a 32-bit program: version
# resources of the program itself, of a DLL it links with (tests/version_info_dll.c, embedded by
# the relink) and of a plug-in DLL left on disk beside it.
# Usage: tests/version_info.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/tests/lib_gui_probe.sh"

# the DLL the probe imports, and its import library
gui_probe_prebuild() {
    local work=$2 gcc=$3 windres=$4
    (cd "$root/tests" && $windres -DVERSION_MAJOR=5 '-DVERSION_NAME=\"linked dll\"' -o "$work/dll.res.o" version_info_dll.rc) || return 1
    $gcc -O1 -shared -o "$work/version_info_dll.dll" "$root/tests/version_info_dll.c" "$work/dll.res.o" \
        -Wl,--out-implib,"$work/libversion_info_dll.a" || return 1
    echo "-L$work -lversion_info_dll -lversion" >"$work/link.args"
}

# a plug-in DLL with its own version resource, and a file that is not a PE image; the exe and the
# linked DLL are moved away, so their version information can only come from the relinked image
gui_probe_prepare() {
    local work=$2 gcc=$3 windres=${3%gcc}windres
    mkdir -p "$work/orig" && mv "$work/version_info.exe" "$work/version_info_dll.dll" "$work/orig/" || return 1
    (cd "$root/tests" && $windres -DVERSION_MAJOR=9 '-DVERSION_NAME=\"plugin dll\"' -o "$work/plugin.res.o" version_info_dll.rc) || return 1
    $gcc -O1 -shared -o "$work/plugin.dll" "$root/tests/version_info_dll.c" "$work/plugin.res.o" || return 1
    echo "not a PE file" >"$work/plain.txt"
}

gui_probe version_info "${1:-$root/build}"
