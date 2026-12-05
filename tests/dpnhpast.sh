#!/bin/bash
# The DirectPlay NAT Helper module (dpnhpast.dll) without a NAT helper (tests/dpnhpast_probe.c), on
# x86-64 and x86.
# Usage: tests/dpnhpast.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" dpnhpast "$@" -- -luuid -lole32
