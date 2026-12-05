#!/bin/bash
# Windows path normalization: drive-relative paths and trailing spaces / periods, in GetFullPathName and
# when opening files (tests/k32_paths_probe.c), on x86-64 and x86.
# Usage: tests/k32_paths.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" k32_paths "$@"
