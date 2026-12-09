#!/bin/bash
# sysko_fuzz: robustness of the refusal path, on the host, where no kernel
# code runs. Mutated copies of the probe driver go through --sys-to-ko; the
# translator must never hang, never crash, must refuse what it cannot vouch
# for, and every mutant it DOES translate must still pass --check (capstone
# re-sweep + loader simulation), which is where refuse-rather-than-guess is
# actually enforced. Running modules stays in tests/sysko_vm.sh.
# Usage: tests/sysko_fuzz.sh [build-dir] [rounds]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
rounds=${2:-64}
bin=$build/anywin
fz=$build/sysko_fuzz

fail() { echo "sysko_fuzz: $*" >&2; exit 1; }
skip() { echo "sysko_fuzz: SKIP ($*)" >&2; exit 77; }

[ -x "$bin" ] || fail "run make first"
[ -r "$root/tests/sysko/probe.sys" ] || fail "no probe.sys (build it with tests/sysko/build_probe.sh)"
command -v python3 >/dev/null 2>&1 || skip "no python3"
# the vouching half of this test IS --check, so without capstone the rounds
# would be silently weaker: skip loudly instead of claiming coverage
python3 -c 'import capstone' 2>/dev/null || skip "no capstone module (--check needs it)"
# without timeout(1) the invocation below returns 127 without ever running
# the translator, and every round would count as a refusal
command -v timeout >/dev/null 2>&1 || fail "timeout(1) is required to bound each translator run"

mkdir -p "$fz"
flags="--sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel"

refused=0
translated=0
for i in $(seq 1 "$rounds"); do
    out="$fz/m$i"
    rm -rf "$out"; mkdir -p "$out"
    python3 - "$root/tests/sysko/probe.sys" "$out/mutant.sys" "$i" <<'PYEOF' || fail "the mutation helper failed"
import sys
src, dst, seed = sys.argv[1], sys.argv[2], int(sys.argv[3])
with open(src, 'rb') as f:
    d = bytearray(f.read())
# deterministic per-seed mutations: truncation, bit flip, byte overwrite,
# and a two-byte swap; each must either refuse or still survive --check
kind = seed & 3
if kind == 0:
    d = d[:max(0x100, len(d) * (seed % 97) // 100)]
elif kind == 1:
    p = seed * 7919 % len(d)
    d[p] ^= 1 + (seed % 0xff)
elif kind == 2:
    p = seed * 104729 % len(d)
    d[p] = (seed * 31) & 0xff
else:
    a = seed * 15485863 % len(d)
    b = seed * 7919 % len(d)
    d[a], d[b] = d[b], d[a]
with open(dst, 'wb') as f:
    f.write(d)
PYEOF
    rc=0
    timeout 25 "$bin" $flags "$out/mutant.sys" -o "$out" >/dev/null 2>"$out/t.log" || rc=$?
    # 126/127 mean the translator could not be launched at all: that is a
    # harness failure, never a refusal by the translator
    if [ $rc -eq 126 ] || [ $rc -eq 127 ]; then
        sed -n 1,5p "$out/t.log" >&2
        fail "the translator could not be launched on mutant $i (rc=$rc)"
    fi
    if [ $rc -ge 128 ]; then
        sed -n 1,5p "$out/t.log" >&2
        fail "the translator crashed on mutant $i (signal $((rc - 128)))"
    fi
    [ $rc -eq 124 ] && fail "the translator hung on mutant $i"
    if [ $rc -ne 0 ]; then
        refused=$((refused + 1))
        continue
    fi
    # it translated: the independent check must vouch for the result
    crc=0
    timeout 25 "$bin" $flags "$out/mutant.sys" -o "$out" --check >/dev/null 2>"$out/c.log" || crc=$?
    if [ $crc -eq 126 ] || [ $crc -eq 127 ]; then
        sed -n 1,5p "$out/c.log" >&2
        fail "--check could not be launched on mutant $i (rc=$crc)"
    fi
    if [ $crc -ge 128 ]; then
        sed -n 1,5p "$out/c.log" >&2
        fail "--check crashed on mutant $i"
    fi
    [ $crc -eq 124 ] && fail "--check hung on mutant $i"
    if [ $crc -ne 0 ]; then
        sed -n 1,8p "$out/c.log" >&2
        fail "mutant $i translated but --check refused it"
    fi
    translated=$((translated + 1))
    rm -rf "$out"
done

rm -rf "$fz"
echo "sysko_fuzz: ok ($rounds mutations: $refused refused, $translated translated and vouched by --check, no hangs, no crashes)"
