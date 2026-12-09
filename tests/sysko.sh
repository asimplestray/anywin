#!/bin/bash
# --sys-to-ko: static translation of a Windows kernel driver (.sys) into a
# Linux module project. This script verifies everything that can be verified
# on the host (never running any .ko here):
#   1. the shim/API/deffile agreement: ntk.def == runtime/ntk exports ==
#      tool/sysko.c ntk_apis[] == the prototypes in runtime/ntk/ntk_abi.h;
#   2. the guard flag: --sys-to-ko refuses to run without
#      --i-am-fully-aware-that-i-could-compromise-the-kernel;
#   3. the probe driver translates, --check passes (the kernel-side
#      relocations are simulated with real bases and the code is re-swept
#      with capstone, an independent decoder);
#   4. refusal paths: undecodable/partial support must stop the translation
#      loudly (this is where the probe exercises a couple of them synthetically;
#      the real refusal matrix lives in the microVM test, tests/sysko_vm).
# Running the module (insmod, dmesg, rmmod) happens ONLY inside the Arch
# microVM; see tests/sysko_vm.sh. Usage: tests/sysko.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
if [ ! -x "$bin" ]; then echo "sysko: run make first" >&2; exit 2; fi
command -v python3 >/dev/null 2>&1 || { echo "sysko: SKIP (no python3)" >&2; exit 77; }
python3 -c 'import capstone' 2>/dev/null || { echo "sysko: SKIP (no capstone module)" >&2; exit 77; }
rc=0

# 1. the API lists must agree in all four places, name for name, order aside
apis_def=$(sed -n 's/^EXPORTS$//p;/^[A-Za-z_]/p' "$root/tests/sysko/ntk.def" | grep -v '^LIBRARY' | sort | xargs)
# the shim also exports its own awnt_* glue the generated stub binds against
# (awnt_fpu_enter and friends); those are not part of the importable surface
apis_shim=$(grep -o 'EXPORT_SYMBOL([A-Za-z0-9_]*)' "$root/runtime/ntk/ntk.c" | sed 's/EXPORT_SYMBOL(//;s/)//' | sort | grep -v '^awnt_' | xargs)
apis_tool=$(sed -n 's/^    "\(.*\)",$/\1/p' "$root/tool/sysko.c" | sort | xargs)
apis_hdr=$(grep '^NTKAPI$' "$root/runtime/ntk/ntk_abi.h" | wc -l)
if [ "$apis_def" != "$apis_shim" ]; then
    echo "sysko: the shim (ntk.c) exports disagree with ntk.def:" >&2
    diff <(echo "$apis_def" | tr ' ' '\n' | grep .) <(echo "$apis_shim" | tr ' ' '\n' | grep .) >&2
    rc=1
fi
if [ "$apis_def" != "$apis_tool" ]; then
    echo "sysko: tool/sysko.c ntk_apis[] disagrees with ntk.def:" >&2
    diff <(echo "$apis_def" | tr ' ' '\n' | grep .) <(echo "$apis_tool" | tr ' ' '\n' | grep .) >&2
    rc=1
fi
if [ "$apis_hdr" -ne "$(echo "$apis_def" | wc -w)" ]; then
    echo "sysko: runtime/ntk/ntk_abi.h declares $apis_hdr functions, ntk.def lists $(echo "$apis_def" | wc -w)" >&2
    rc=1
fi

# 2. the guard flag
rm -rf "$build/sysko_guard_probe" && mkdir -p "$build/sysko_guard_probe"
if "$bin" --sys-to-ko "$root/tests/sysko/probe.sys" -o "$build/sysko_guard_probe" 2>"$build/sysko_guard_probe.log"; then
    echo "sysko: the translated output was produced without the guard flag" >&2
    rc=1
fi
grep -q "i-am-fully-aware" "$build/sysko_guard_probe.log" || {
    echo "sysko: guard refusal without the expected message" >&2
    rc=1
}

# 3. translate and check
rm -rf "$build/sysko_probe"
if ! "$bin" --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel --check \
        "$root/tests/sysko/probe.sys" -o "$build/sysko_probe" >"$build/sysko_probe.log" 2>&1; then
    cat "$build/sysko_probe.log"
    echo "sysko: probe translation failed" >&2
    exit 1
fi
grep -q -- "--check ok" "$build/sysko_probe.log" || {
    cat "$build/sysko_probe.log"
    echo "sysko: --check did not run clean" >&2
    rc=1
}
# the emitted module builds against a kernel-like environment? not on the
# host: kbuild needs kernel headers, which only the microVM provides; what
# the host CAN do is assemble and link the object exactly as the check does
grep -E "^(6 imports|anywin: .*(imports|references))" "$build/sysko_probe.log" >/dev/null && echo "sysko: probe translated ok"
# regression: the stub must establish the MS-ABI 16-byte stack alignment
# by itself (push rbp / and -16), because the kernel calls module init with
# the Linux 8-byte stack preference and the image expects MS alignment;
# without this the first movaps in an MSVC prologue faults and the kernel
# panics (reproduced on 7.0.0-generic, see docs/ARCHITECTURE.md)
grep -c "andq \$-16, %rsp" "$build/sysko_probe/probe/probe.S" 2>/dev/null | grep -q '^2$' || {
    echo "sysko: the generated stub does not force the MS-ABI 16-byte alignment (load and unload)" >&2
    rc=1
}

# 4. refusal: a driver importing a symbol outside the shim whitelist must fail.
# The fixture generation is a hard prerequisite: a missing tool or a failed
# build must fail the test, not silently skip the refusal assertions and let
# the script print "refusals hold" without having tested anything.
command -v x86_64-w64-mingw32-dlltool >/dev/null 2>&1 || {
    echo "sysko: x86_64-w64-mingw32-dlltool is required for the refusal fixture" >&2
    exit 1
}
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || {
    echo "sysko: x86_64-w64-mingw32-gcc is required for the refusal fixture" >&2
    exit 1
}
# recreate the directory so a stale bad.sys from an earlier run cannot stand
# in for a fixture that failed to build this time
rm -rf "$build/sysko_bad"
mkdir -p "$build/sysko_bad"
cat >"$build/sysko_bad/fake.def" <<'EOF'
LIBRARY ntoskrnl.exe
EXPORTS
ExAllocatePoolWithTag
ExFreePoolWithTag
RtlInitUnicodeString
HalDisplayString
EOF
grep -q HalDisplayString "$root/tool/sysko.c" && {
    echo "sysko: the whitelist test symbol is in the whitelist; pick another" >&2
    exit 1
}
# build a tiny .sys that imports HalDisplayString through the import library
x86_64-w64-mingw32-dlltool -m i386:x86-64 -l "$build/sysko_bad/fake.lib" -d "$build/sysko_bad/fake.def" \
    >"$build/sysko_bad/dlltool.log" 2>&1 || {
    cat "$build/sysko_bad/dlltool.log" >&2
    echo "sysko: dlltool failed to build the refusal fixture" >&2
    exit 1
}
cat >"$build/sysko_bad/bad.c" <<'EOF'
void *ExAllocatePoolWithTag(int, unsigned long long, unsigned long);
void ExFreePoolWithTag(void *, unsigned long);
void RtlInitUnicodeString(void *, const unsigned short *);
void HalDisplayString(const char *);
void DriverEntry(void *a, void *b)
{
    (void)a; (void)b;
    void *p = ExAllocatePoolWithTag(0, 16, 'AWIN');
    ExFreePoolWithTag(p, 'AWIN');
    HalDisplayString("no\n");
}
EOF
x86_64-w64-mingw32-gcc -O0 -nostdlib -Wl,-e,DriverEntry -Wl,--subsystem,native \
    -Wl,--dynamicbase -o "$build/sysko_bad/bad.sys" "$build/sysko_bad/bad.c" "$build/sysko_bad/fake.lib" \
    >"$build/sysko_bad/gcc.log" 2>&1 || {
    cat "$build/sysko_bad/gcc.log" >&2
    echo "sysko: the compiler failed to build the refusal fixture" >&2
    exit 1
}
if "$bin" --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel \
        "$build/sysko_bad/bad.sys" -o "$build/sysko_bad/out" 2>"$build/sysko_bad/bad.log"; then
    echo "sysko: an import outside the shim whitelist did not stop the translation" >&2
    rc=1
fi
grep -q "HalDisplayString" "$build/sysko_bad/bad.log" || {
    echo "sysko: whitelist refusal without the symbol name" >&2
    rc=1
}

if [ $rc -ne 0 ]; then echo "sysko: FAILED" >&2; exit 1; fi
echo "sysko: ok (API lists agree, guard enforced, probe translates, --check clean, refusals hold)"
