#!/bin/bash
# ntdll delays and timer resolution, and the 10 MHz performance counter (tests/ntdll_time_probe.c),
# on x86-64 and x86.
# Usage: tests/ntdll_time.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" ntdll_time "$@"
