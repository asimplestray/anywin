#!/bin/bash
# Regions from shapes, hatched brushes and paths (tests/gdi_shapes_probe.c) on x86_64 and i686.
# Usage: tests/gdi_shapes.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/gdi_probe_run.sh" gdi_shapes "${1:-$(cd "$(dirname "$0")/.." && pwd)/build}"
