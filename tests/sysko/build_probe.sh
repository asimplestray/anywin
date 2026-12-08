#!/bin/sh
# builds the test drivers with mingw-w64 for anywin --sys-to-ko
# usage: tests/sysko/build_probe.sh [target names without .c] (default every probe)
set -e
cd "$(dirname "$0")"
root=$(cd ../.. && pwd)
CC=${CC:-x86_64-w64-mingw32-gcc}
case "$CC" in
    *x86_64*) bits=x86_64 ;;
    *i686*) bits=i686 ;;
esac
recipe() {
    name=$1
    out=$name.sys
    x86_64-w64-mingw32-dlltool -m i386:x86-64 -d "$name.def" -l "$name.def.a" 2>/dev/null || true
    if [ -f "$name.def.a" ]; then dll="$name.def.a"; else dll=libntk.a; fi
    test -f "$dll" || dll=libntk.a
    # one ABI header: the shim's, so the driver and the shim cannot drift
    $CC -O2 -ffreestanding -fno-stack-protector -fno-asynchronous-unwind-tables -fno-ident \
        -I "$root/runtime/ntk" -c "$name.c" -o "$name.o"
    $CC -nostdlib -nodefaultlibs -Wl,--entry,DriverEntry -Wl,--subsystem,native \
        -Wl,--dynamicbase -Wl,--nxcompat,--no-seh \
        -o "$out" "$name.o" -L. -l:libntk.a
    rm -f "$name.o"
    echo "built $out"
}

# the shared stub import library of the shim's ntoskrnl surface
x86_64-w64-mingw32-dlltool -m i386:x86-64 -d ntk.def -l libntk.a

for src in ${*:-*.c}; do
    # vminit.c builds on the host (static, for the microVM), never with mingw
    case "$src" in vminit.c|sysko_vm.c) continue ;; esac
    case "$src" in *.c) ;; *) src="$src.c" ;; esac
    recipe "${src%.c}"
done
