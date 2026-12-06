#!/bin/bash
# ole32 CoGetContextToken, CoGetObjectContext, CoWaitForMultipleHandles, initialization spies,
# CoTaskMemRealloc and oleaut32 SysAllocStringByteLen (tests/ole32_context_probe.c), on x86-64 and x86.
# Usage: tests/ole32_context.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL
exec "$(dirname "$0")/probe_both.sh" ole32_context "$@" -- -lole32 -loleaut32 -luuid
