#!/bin/bash
# SetDefaultDllDirectories, GetFileInformationByHandleEx and SetFileInformationByHandle on x86-64 and
# x86: every FILE_INFO_BY_HANDLE_CLASS, the SDK structure layouts, renames, dispositions, directory
# scans and the last errors. Relinks tests/k32_fileinfo_probe.c. Usage: tests/k32_fileinfo.sh [build-dir]
exec "$(dirname "$0")/probe_both.sh" k32_fileinfo "$@"
