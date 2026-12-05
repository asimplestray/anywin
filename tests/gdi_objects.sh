#!/bin/bash
# GetObject on DIB sections / DDBs / fonts / pens, the default palette, and font enumeration
# (tests/gdi_objects_probe.c) on x86_64 and i686.
# Usage: tests/gdi_objects.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/gdi_probe_run.sh" gdi_objects "${1:-$(cd "$(dirname "$0")/.." && pwd)/build}"
