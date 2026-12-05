#!/usr/bin/env python3
"""Check the x86 decorated names the 32-bit runtime exports for the MSVC C++ library.

libanywin32.o exports, for module msvcp140 and for the C++ entry points of msvcrt (operator new,
std::exception, type_info, terminate), one name per function. On x86 those names differ from the x64
ones (`QAE` for `QEAA`, no `E` pointer markers, `I` for size_t, __thiscall members), so each must be
verified against something that is not this runtime. Two sources of truth are used:

  1. the export tables of real 32-bit DLLs (Wine's i386 msvcp140.dll, vcruntime140.dll, msvcrt.dll,
     ucrtbase.dll: they implement the MSVC ABI under the original names);
  2. for the names those DLLs do not export, the symbols MSVC's name mangling produces for the
     declarations in tests/x86_cxx_names.cpp (compiled by clang for i686-pc-windows-msvc, which
     implements the Microsoft mangling scheme).

The script fails when a name the runtime exports is in neither. An oracle declaration that mangles to
a name the runtime does not export is reported as a note. Usage:

    python3 -I tools/x86/check_cxx_names.py [build/libanywin32.o] [--wine-dir DIR]

Exit status: 0 all names verified, 1 some name is unverified, 77 a needed tool is missing.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

WINE_DLLS = ['msvcp140', 'vcruntime140', 'msvcrt', 'ucrtbase', 'msvcp140_1', 'msvcp140_2',
             'msvcp140_atomic_wait', 'concrt140', 'msvcr110']
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=False).stdout


def runtime_names(obj, nm):
    """(module, export name) for the C++ part of the runtime: all of msvcp140, the decorated and the
    __std_type_info names of msvcrt."""
    names = set()
    for line in run([nm, '-g', '--defined-only', obj]).splitlines():
        m = re.match(r'^\S*\s+[A-Za-z]\s+__aw_(msvcp140|msvcrt)_(.+)$', line)
        if not m:
            continue
        mod, name = m.groups()
        if mod == 'msvcrt' and not (name.startswith('?') or name.startswith('__std_type_info')):
            continue
        names.add((mod, name))
    return names


def wine_exports(wine_dir, objdump):
    names = {}
    for dll in WINE_DLLS:
        path = os.path.join(wine_dir, dll + '.dll')
        if not os.path.exists(path):
            continue
        out = run([objdump, '-p', path])
        for m in re.finditer(r'^\s*\[\s*\d+\] \+base\[\s*\d+\]\s+[0-9a-f]+ (\S+)$', out, re.M):
            names.setdefault(m.group(1), dll)
    return names


def oracle_names(clang, llvm_nm):
    src = os.path.join(ROOT, 'tests', 'x86_cxx_names.cpp')
    if not os.path.exists(src) or not clang:
        return {}
    with tempfile.TemporaryDirectory() as d:
        obj = os.path.join(d, 'names.obj')
        r = subprocess.run([clang, '--target=i686-pc-windows-msvc', '-fms-compatibility', '-c', '-O0',
                            '-fno-exceptions', '-o', obj, src], capture_output=True, text=True)
        if r.returncode:
            sys.stderr.write(r.stderr)
            return None
        out = run([llvm_nm, '-g', '--defined-only', obj])
    names = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) != 3:
            continue
        sym = parts[2]
        if sym.startswith('?'):
            names[sym] = 'clang'
            continue
        # extern "C": a cdecl function is exported without the leading underscore of its symbol; a
        # stdcall one (`_name@N`) under the symbol, and its undecorated spelling is accepted too
        m = re.match(r'^_(.+)@\d+$', sym)
        if m:
            names[sym] = 'clang'
            names[m.group(1)] = 'clang'
        elif sym.startswith('_'):
            names[sym[1:]] = 'clang'
        else:
            names[sym] = 'clang'
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('obj', nargs='?', default=os.path.join(ROOT, 'build', 'libanywin32.o'))
    ap.add_argument('--wine-dir', default='/usr/lib/wine/i386-windows')
    ap.add_argument('-v', '--verbose', action='store_true')
    a = ap.parse_args()
    nm = shutil.which('nm')
    objdump = shutil.which('i686-w64-mingw32-objdump') or shutil.which('objdump')
    clang = shutil.which('clang')
    llvm_nm = shutil.which('llvm-nm') or nm
    if not nm or not objdump or not os.path.exists(a.obj):
        print('check_cxx_names: SKIP (need nm, objdump and %s)' % a.obj)
        return 77
    mine = runtime_names(a.obj, nm)
    if not mine:
        print('check_cxx_names: no C++ exports found in %s' % a.obj)
        return 1
    wine = wine_exports(a.wine_dir, objdump) if os.path.isdir(a.wine_dir) else {}
    oracle = oracle_names(clang, llvm_nm)
    if oracle is None:
        print('check_cxx_names: the clang oracle (tests/x86_cxx_names.cpp) does not compile')
        return 1
    if not wine:
        print('check_cxx_names: SKIP (no 32-bit DLLs to read export tables from in %s: install Wine)' % a.wine_dir)
        return 77
    bad, by_wine, by_clang = [], 0, 0
    for mod, name in sorted(mine):
        if name in wine:
            by_wine += 1
            if a.verbose:
                print('wine  %-10s %s' % (wine[name], name))
        elif name in oracle:
            by_clang += 1
            if a.verbose:
                print('clang %-10s %s' % ('', name))
        else:
            bad.append((mod, name))
    for mod, name in bad:
        print('UNVERIFIED %s: %s' % (mod, name))
    used = {n for _, n in mine}
    stale = sorted(n for n in oracle if n not in used)
    for n in stale:
        print('note: tests/x86_cxx_names.cpp mangles %s, which the runtime does not export' % n)
    print('check_cxx_names: %d names: %d in real 32-bit DLL export tables, %d by the MSVC mangler, %d unverified'
          % (len(mine), by_wine, by_clang, len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
