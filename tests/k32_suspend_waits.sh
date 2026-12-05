#!/bin/bash
# SuspendThread of a thread inside the runtime's wait and handle code, with the suspender waiting
# and signaling meanwhile (tests/k32_suspend_waits_probe.c), on x86-64 and x86.
# Usage: tests/k32_suspend_waits.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" k32_suspend_waits "$@"
