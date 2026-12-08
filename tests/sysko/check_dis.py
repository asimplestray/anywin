#!/usr/bin/env python3
"""Independent-decoder helper for `anywin --sys-to-ko --check`.

Uses capstone, a real x86-64 decoder: objdump's libopcodes proved unreliable
here (it splits multi-prefix nop paddings and mis-slices at least one move
instruction, so its instruction boundaries can't arbitrate a decoder).

usage: check_dis.py bounds FILE
           -> one line "RVA LEN" per decoded instruction (the caller extracted
              the section so that file offset 0 is its base RVA)
usage: check_dis.py stale FILE RVA0 DBOFF DATA_LO DATA_LEN SIZE SPANS
           -> every rip-relative reference must resolve, as an image RVA, inside
              [0,SIZE) or in the writable copy; a target >= DBOFF+DATA_LO is a
              copy-writable reference normalized to DATA_LO+(t-DBOFF), while
              anything past neither span is fatal; exits 1 on a target inside a
              stale span of SPANS (a semicolon list of "LO,HI" pairs, image RVAs),
              printing the offending instruction RVA
The sweep is total: an undecodable byte stops everything with exit 2.
"""
import sys

try:
    import capstone
except ImportError:
    print("capstone is missing (pip install capstone); --check needs it", file=sys.stderr)
    sys.exit(3)

BASE_RIP = capstone.x86_const.X86_REG_RIP


def sweep(path, rva0=0):
    with open(path, "rb") as f:
        data = f.read()
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    out = []
    pos = 0
    n = len(data)
    while pos < n:
        ins = next(md.disasm(data[pos:n], rva0 + pos), None)
        if ins is None:
            print(f"indecodable byte at file offset {pos:#x}: "
                  f"{data[pos:pos+8].hex(' ')}", file=sys.stderr)
            sys.exit(2)
        out.append(ins)
        pos += ins.size
    return out


def rip_target(ins):
    """the numeric target a rip-relative operand of this instruction resolves
    to (RVA if the disp is image-relative), or None; "MULTI" never happens in
    64-bit mode but is checked for anyway"""
    tgt = None
    for op in ins.operands:
        if op.type == capstone.x86_const.X86_OP_MEM and op.mem.base == BASE_RIP:
            t = ins.address + ins.size + op.mem.disp
            if tgt is None:
                tgt = t
            elif tgt != t:
                return "MULTI"
    return tgt


def main():
    mode = sys.argv[1]
    path = sys.argv[2]
    big_sweep = mode in ("bounds", "stale")
    insns = sweep(path, int(sys.argv[3], 0)) if big_sweep else []
    if mode == "bounds":
        for ins in insns:
            print(f"{ins.address:x} {ins.size}")
        return
    if mode == "staleruns":
        dboff = int(sys.argv[3], 0)      # DATA_BASE - IMG_BASE (numeric delta)
        data_lo = int(sys.argv[4], 0)    # first image RVA of the writable copy
        dlen = int(sys.argv[5], 0)       # length of the writable copy
        size = int(sys.argv[6], 0)       # image size (the valid RVA range)
        spans = [(int(a, 0), int(b, 0)) for pair in sys.argv[7].split(";") if pair.strip()
                 for a, b in (pair.split(","),)]
        coded = [(int(a, 0), int(b, 0)) for pair in sys.argv[8].split(";") if pair.strip()
                 for a, b in (pair.split(","),)]
        with open(path, "rb") as f:
            data = f.read()
        all_ins = []
        for c0, c1 in coded:
            ins = next(iter(capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
                            .disasm(data[c0:c1], c0)), None)
            if ins is None and c1 > c0:
                print(f"indecodable run start {c0:#x}: "
                      f"{data[c0:c0+8].hex(' ')}", file=sys.stderr)
                sys.exit(2)
        # a fresh per-byte sweep is needed for detail; do it span by span
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        md.detail = True
        for c0, c1 in coded:
            pos = c0
            while pos < c1:
                ins = next(md.disasm(data[pos:c1], pos), None)
                if ins is None:
                    print(f"indecodable byte at RVA {pos:#x}: "
                          f"{data[pos:pos+8].hex(' ')}", file=sys.stderr)
                    sys.exit(2)
                all_ins.append(ins)
                pos += ins.size
        for ins in all_ins:
            t = rip_target(ins)
            if t is None or t == "MULTI":
                if t == "MULTI":
                    print(f"MULTI at RVA {ins.address:#x}", file=sys.stderr)
                    sys.exit(1)
                continue
            if dboff <= t <= dboff + dlen:  # one past the copy: a legal
                continue                     # end-of-writable-memory pointer
            if not (0 <= t < size):
                print(f"OUT at instruction RVA {ins.address:#x}: rip target "
                      f"{t:#x} outside the image and the writable copy", file=sys.stderr)
                sys.exit(1)
            for lo, hi in spans:
                if lo <= t < hi:
                    print(f"MISS at instruction RVA {ins.address:#x}: rip target "
                          f"{t:#x} inside the stale writable span", file=sys.stderr)
                    sys.exit(1)
        return
    if mode == "stale":
        rva0 = int(sys.argv[3], 0)
        dboff = int(sys.argv[4], 0)      # DATA_BASE - IMG_BASE (numeric delta)
        data_lo = int(sys.argv[5], 0)    # first image RVA of the writable copy
        dlen = int(sys.argv[6], 0)       # length of the writable copy
        size = int(sys.argv[7], 0)       # image size (the valid RVA range)
        spans = [(int(a, 0), int(b, 0)) for pair in sys.argv[8].split(";")
                 for a, b in (pair.split(","),)]
        for ins in insns:
            t = rip_target(ins)
            if t is None or t == "MULTI":
                if t == "MULTI":
                    print(f"MULTI at RVA {ins.address:#x}", file=sys.stderr)
                    sys.exit(1)
                continue
            # a target inside the writable copy's address space is a site the
            # translation relocated (fine); an image-space target must lie
            # outside every writable span, or the image copy still carries a
            # stale reference the scan failed to replace
            if dboff <= t <= dboff + dlen:  # one past the copy: a legal
                continue                     # end-of-writable-memory pointer
            if not (0 <= t < size):
                print(f"OUT at instruction RVA {ins.address:#x}: rip target "
                      f"{t:#x} outside the image and the writable copy", file=sys.stderr)
                sys.exit(1)
            for lo, hi in spans:
                if lo <= t < hi:
                    print(f"MISS at instruction RVA {ins.address:#x}: rip target "
                          f"{t:#x} inside the stale writable span", file=sys.stderr)
                    sys.exit(1)
        return
    print("unknown mode", mode, file=sys.stderr)
    sys.exit(2)


if __name__ == "__main__":
    main()
