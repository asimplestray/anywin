#!/bin/bash
# sysko_vm: run the translated kernel driver where kernel code belongs to run:
# inside a microVM. The script builds the shim module and the translated probe
# module on the HOST (compilation only: no kernel code runs here), packs a
# minimal initramfs whose PID 1 is a static C program (tests/sysko/vminit.c)
# that loads/unloads both modules and reads the kernel log through raw
# syscalls, and boots the machine's own kernel image under QEMU with KVM.
# Never insmod anything on the running host.
# Usage: tests/sysko_vm.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
vm=$build/sysko_vm
fail() { echo "sysko_vm: $*" >&2; exit 1; }
skip() { echo "sysko_vm: SKIP ($*)" >&2; exit 77; }

[ -x "$bin" ] || fail "run make first"
# the running host's own kernel image, under the names distributions use
kernel=
for k in "/boot/vmlinuz-$(uname -r)" /boot/vmlinuz-linux /boot/vmlinuz-linux-cachyos \
         /boot/vmlinuz /boot/vmlinuz-generic /boot/vmlinuz-lts; do
    [ -r "$k" ] || continue
    kernel=$k
    break
done
[ -n "$kernel" ] || skip "no readable kernel image under /boot"
command -v qemu-system-x86_64 >/dev/null 2>&1 || skip "no qemu-system-x86_64"
[ -w /dev/kvm ] || skip "no KVM (/dev/kvm not writable)"
command -v cpio >/dev/null 2>&1 || skip "no cpio"
command -v gzip >/dev/null 2>&1 || skip "no gzip"
krel=$(uname -r)
[ -d "/lib/modules/$krel/build" ] || skip "no kernel build tree for $krel"
# the build tree records which compiler built it; clang-built kernels
# (CachyOS, among others) must build modules with LLVM=1
kflags=
if zgrep -q '^CONFIG_CC_IS_CLANG=y' /proc/config.gz 2>/dev/null; then
    kflags="LLVM=1"
elif grep -q '^CONFIG_CC_IS_CLANG=y' "/lib/modules/$krel/build/.config" 2>/dev/null; then
    kflags="LLVM=1"
fi

rm -rf "$vm"
mkdir -p "$vm/initrd"

# the shim: copy the module sources out of the tree so the build artifacts
# stay in build/
mkdir -p "$vm/awnt"
cp "$root/runtime/ntk/ntk.c" "$root/runtime/ntk/ntk_ms.S" "$root/runtime/ntk/ntk_abi.h" "$root/runtime/ntk/Makefile" "$vm/awnt/"
make $kflags -C "/lib/modules/$krel/build" M="$vm/awnt" modules >"$vm/awnt.log" 2>&1 \
    || { tail -20 "$vm/awnt.log"; fail "the shim did not build"; }
[ -f "$vm/awnt/awnt.ko" ] || fail "awnt.ko missing"

# the translated probe; a second name of the same driver for the shim race
"$bin" --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel \
    "$root/tests/sysko/probe.sys" -o "$vm" >"$vm/translate.log" 2>&1 \
    || { cat "$vm/translate.log"; fail "the probe did not translate"; }
cp "$root/tests/sysko/probe.sys" "$vm/probe_a.sys"
cp "$root/tests/sysko/probe.sys" "$vm/probe_b.sys"
"$bin" --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel \
    "$vm/probe_a.sys" -o "$vm" >>"$vm/translate.log" 2>&1 \
    || { cat "$vm/translate.log"; fail "probe_a did not translate"; }
"$bin" --sys-to-ko --i-am-fully-aware-that-i-could-compromise-the-kernel \
    "$vm/probe_b.sys" -o "$vm" >>"$vm/translate.log" 2>&1 \
    || { cat "$vm/translate.log"; fail "probe_b did not translate"; }
# the shim's symbol table tells modpost where the driver's imports bind
for name in probe probe_a probe_b; do
    make $kflags -C "/lib/modules/$krel/build" M="$vm/$name" \
        KBUILD_EXTRA_SYMBOLS="$vm/awnt/Module.symvers" modules >"$vm/$name.log" 2>&1 \
        || { tail -20 "$vm/$name.log"; fail "the translated module did not build"; }
    [ -f "$vm/$name/$name.ko" ] || fail "$name.ko missing"
done

# a static PID 1 (threads for the concurrent-load stage)
gcc -static -O2 -Wall -pthread -o "$vm/initrd/init" "$root/tests/sysko/vminit.c" \
    || fail "the VM init did not compile"
cp "$vm/awnt/awnt.ko" "$vm/probe/probe.ko" "$vm/probe_a/probe_a.ko" \
    "$vm/probe_b/probe_b.ko" "$vm/initrd/"

# the initramfs: only what the init needs, nothing else
(cd "$vm/initrd" && find . | cpio -o -H newc --quiet) | gzip -1 >"$vm/initramfs.cpio.gz"

# boot: 30 s is generous for 512 MiB and two insmods
out=$vm/serial.log
# VM shape overridable for one-off flavors; the default is what the
# documented gate runs (4 CPUs, the memory a real machine carries)
timeout 90 qemu-system-x86_64 \
    -enable-kvm -cpu host -m "${VM_MEMMiB:-512}M" -smp "${VM_CPUS:-4}" \
    -kernel "$kernel" -initrd "$vm/initramfs.cpio.gz" \
    -append "console=ttyS0 quiet panic=-1" \
    -nographic -monitor none -no-reboot >"$out" 2>&1
qrc=$?

# the VM reported everything it needs on the serial line
if ! grep -q "sysko-vm: PASS" "$out"; then
    tail -40 "$out"
    [ $qrc -ne 0 ] && fail "qemu exited $qrc"
    fail "the VM did not report success"
fi
echo "sysko_vm: ok (shim + translated driver loaded, ran and unloaded inside the microVM; log $out)"
