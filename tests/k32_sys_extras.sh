#!/bin/bash
# kernel32 GetThreadIOPendingFlag, interrupt time, OpenSemaphore, GetCPInfoExW, console code pages,
# TzSpecificLocalTimeToSystemTime, the context RaiseException dispatches and TerminateProcess through
# OpenProcess of the own pid (tests/k32_sys_extras_probe.c), on x86-64 and x86.
# Usage: tests/k32_sys_extras.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" k32_sys_extras "$@"
