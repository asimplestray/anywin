#!/bin/bash
# ntdll NtQueryDirectoryFile, NtCreateFile, NtOpenFile, NtQueryInformationFile and RtlNtStatusToDosError
# (tests/ntdll_file_probe.c), on x86-64 and x86.
# Usage: tests/ntdll_file.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" ntdll_file "$@" -- -lntdll
