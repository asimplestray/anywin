#!/bin/bash
# SuspendThread / ResumeThread / Get/SetThreadContext and VirtualQuery's region start
# (tests/k32_thread_context_probe.c), on x86-64 and x86.
# Usage: tests/k32_thread_context.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" k32_thread_context "$@"
