#!/bin/bash
# Stretching blits and DIBs: StretchBlt with the four stretch modes, StretchDIBits,
# SetDIBitsToDevice, SetDIBits, CreateDIBitmap, the DIB formats, GetDIBits, LoadBitmap and
# LoadImage(IMAGE_BITMAP) from a resource and a .bmp file (tests/gdi_stretch_probe.c), on x86_64
# and i686.  The 2x2 bitmap fixture (red green / blue white) is written here.
# Usage: tests/gdi_stretch.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
work=$build/gdi_stretch
mkdir -p "$work" || exit 2
# 24 bpp bottom-up BMP: file header (14), BITMAPINFOHEADER (40), two rows of 2 pixels + 2 pad bytes
printf 'BM\106\0\0\0\0\0\0\0\066\0\0\0' >"$work/fx.bmp"
printf '\050\0\0\0\002\0\0\0\002\0\0\0\001\0\030\0\0\0\0\0\020\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0' >>"$work/fx.bmp"
printf '\377\0\0\377\377\377\0\0' >>"$work/fx.bmp"   # bottom row: blue, white
printf '\0\0\377\0\377\0\0\0' >>"$work/fx.bmp"       # top row: red, green
printf '101 BITMAP "fx.bmp"\nPICTURE BITMAP "fx.bmp"\n' >"$work/fx.rc"
PROBE_RC=$work/fx.rc PROBE_ARGS=fx.bmp exec "$root/tests/gdi_probe_run.sh" gdi_stretch "$build"
