#!/usr/bin/env python3
"""Generate anywin's ring-0 (kernel-mode) API coverage.

The user-mode counterpart (tools/coverage/gen.py) counts what the relinker
binds. This one counts what --sys-to-ko can accept from a real driver:

  denominator   the exports a Windows 11 kernel actually ships: the unique
                import-library symbol names of Lib/<build>/km/x64, extracted
                from the official WDK NuGet package (URL and sha256 pinned
                below) and committed as data/*.exports.txt so the generator
                runs offline. The binaries themselves (.lib, .nupkg) are
                never committed -- names are facts, binaries are not ours to
                redistribute. data/provenance.json records the pinned
                package, the extraction date and the method; --refresh
                re-extracts (and moves the pin) when a newer build is wanted.
  provided      the APIs runtime/ntk implements and tool/sysko.c accepts,
                parsed from the code: EXPORT_SYMBOL and the ntk_apis[] table.
                tests/sysko.sh already asserts the two lists agree; this
                generator refuses to produce a document when they don't.
  demanded      the import sets of the driver corpus: the test probe (parsed
                from tests/sysko/probe.sys here) and the real third-party
                drivers recorded in this generator's REAL_DRIVERS table with
                their verification record (a driver binary is not committed).

Usage:
  python3 tools/kcoverage/gen.py                # use the cache, download when missing
  python3 tools/kcoverage/gen.py --refresh      # re-download and re-extract

Outputs docs/KCOVERAGE.md and tools/kcoverage/summary.json.
"""
import hashlib
import json
import re
import struct
import sys
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
DATA = HERE / "data"

# the pinned official package the denominator comes from. The names are
# extracted on the user's machine and cached outside version control: the
# repository itself carries no Microsoft-derived data, only the method.
NUGET = {
    "package": "Microsoft.Windows.WDK.x64",
    "version": "10.0.26100.6584",  # Windows 11 24H2 (build 26100) kernel surface
    "url": "https://api.nuget.org/v3-flatcontainer/microsoft.windows.wdk.x64/"
           "10.0.26100.6584/microsoft.windows.wdk.x64.10.0.26100.6584.nupkg",
    "sha256": None,  # filled below from the recorded provenance
    "libdir": "c/Lib/10.0.26100.0/km/x64",
    "modules": ("ntoskrnl", "hal", "ndis"),
}
NUGET["sha256"] = json.loads((DATA / "provenance.json").read_text())["nupkg_sha256"]

# behaviors a driver sees that differ from the Windows semantics, in one
# line each. Everything else in the provided set aims to match the name's
# documented behavior; these are the honest exceptions.
DEVIATIONS = {
    "IofCompleteRequest": "no-op: IRP queuing/completion is not emulated; a driver whose "
                          "device-control path completes real IRPs is out of scope",
    "KeBugCheckEx":       "logs and returns by default; the shim's bugcheck_fatal=1 module "
                          "parameter turns it into a real panic",
    "__C_specific_handler": "present so the module loads; the Linux kernel does its own "
                            "unwinding, the handler itself is never invoked",
    "MmMapIoSpace":       "real memremap/ioremap; mappings over 256 MiB are refused, and "
                          "the shim unmaps anything the driver leaves open",
    "KeQuerySystemTime":  "real: the Windows epoch value from the kernel clock",
    "MmUnmapIoSpace":     "refuses to unmap a window the shim does not track",
}

# import sets of the real third-party drivers whose translation was verified
# on hardware; the binaries are not committed, the evidence is
REAL_DRIVERS = {
    "WinRing0x64.sys": {
        "module": "WinRing0x64 (OpenLibSys 1.2.0, hardware access)",
        "verified": "2026-12-07, Zorin OS kernel 7.0.0-44 (gcc build) and QEMU/KVM "
                    "microVM (CachyOS kernel, clang build); full cycle: DriverEntry "
                    "creates \\Device\\WinRing0_1_2_0 and \\DosDevices\\WinRing0_1_2_0, "
                    "unload deletes both, rmmod clean",
        "imports": {
            "ntoskrnl.exe": ["IoDeleteSymbolicLink", "RtlInitUnicodeString",
                             "IoDeleteDevice", "IoCreateDevice", "MmMapIoSpace",
                             "KeBugCheckEx", "IoCreateSymbolicLink", "MmUnmapIoSpace",
                             "IofCompleteRequest", "__C_specific_handler"],
            "HAL.dll": ["HalSetBusDataByOffset", "HalGetBusDataByOffset"],
        },
    },
}

SHIM_INTERNAL = re.compile(r"^awnt_|^ntk_")  # shim hooks, not Windows names


def lib_exports(libbytes):
    """unique __imp_ symbol names from a COFF import library"""
    return sorted(m.decode() for m in set(re.findall(
        rb"__imp_([A-Za-z_][A-Za-z0-9_@$]+)", libbytes)))


def refresh(force=False):
    """download + verify + extract the pinned package, updating data/*.exports.txt"""
    cache = DATA / f"{NUGET['package'].lower()}.{NUGET['version']}.nupkg"
    if force or not cache.exists():
        print(f"kcoverage: downloading {NUGET['package']} {NUGET['version']} "
              f"(official Microsoft package, {NUGET['url']})")
        urllib.request.urlretrieve(NUGET["url"], cache)
    digest = hashlib.sha256(cache.read_bytes()).hexdigest()
    if digest != NUGET["sha256"]:
        sys.exit(f"kcoverage: {cache.name} hash mismatch: {digest} != {NUGET['sha256']}")
    z = zipfile.ZipFile(cache)
    for mod in NUGET["modules"]:
        entry = f"{NUGET['libdir']}/{mod}.lib"
        names = lib_exports(z.read(entry))
        (DATA / f"{mod}.exports.txt").write_text("\n".join(names) + "\n")
        print(f"kcoverage: {mod}: {len(names)} exports extracted from {entry}")
    prov = json.loads((DATA / "provenance.json").read_text())
    prov["extracted"] = datetime.now(timezone.utc).strftime("%Y-%m-%d")
    (DATA / "provenance.json").write_text(json.dumps(prov, indent=2) + "\n")


def parse_pe_imports(path):
    """(module -> [names]) from a PE's import directory"""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    opt = pe + 0x18
    magic = struct.unpack_from("<H", data, opt)[0]
    ddoff = opt + (112 if magic == 0x20B else 96)
    iva, isz = struct.unpack_from("<II", data, ddoff + 8)
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    so = struct.unpack_from("<H", data, pe + 20)[0]
    secs = []
    for i in range(nsec):
        o = pe + 24 + so + 40 * i
        vs, va, rs, ro = struct.unpack_from("<IIII", data, o + 8)
        secs.append((va, max(vs, rs), ro))
    def r2o(rva):
        for va, sz, ro in secs:
            if va <= rva < va + sz:
                return ro + (rva - va)
        raise ValueError(f"RVA {rva:#x} fora da imagem")
    mods, o = {}, r2o(iva)
    while True:
        nil, _, _, namr, oft = struct.unpack_from("<IIIII", data, o)
        if nil == 0:
            break
        no = r2o(namr)
        dll = data[no:data.index(b"\0", no)].decode().lower()
        names, j = [], r2o(oft)
        while True:
            v = struct.unpack_from("<Q", data, j)[0]
            if v == 0:
                break
            e = r2o(v & 0xFFFFFFFF) + 2
            names.append(data[e:data.index(b"\0", e)].decode())
            j += 8
        mods.setdefault(dll, []).extend(names)
        o += 20
    return mods


def main():
    if "--refresh" in sys.argv[1:]:
        refresh(force=True)
    elif not any(DATA.glob("*.exports.txt")):
        refresh()
    mods = {}
    for txt in sorted(DATA.glob("*.exports.txt")):
        mods[txt.stem] = [l for l in txt.read_text().splitlines() if l]
    if not mods:
        sys.exit("kcoverage: no denominators: run with --refresh")
    total = sum(len(v) for v in mods.values())
    prov = json.loads((DATA / "provenance.json").read_text())

    # what the shim provides: the two lists must agree
    ntkc = (ROOT / "runtime" / "ntk" / "ntk.c").read_text()
    exported = set(re.findall(r"EXPORT_SYMBOL\((\w+)\)", ntkc))
    syskoc = (ROOT / "tool" / "sysko.c").read_text()
    wl = re.search(r"ntk_apis\[\] = \{(.*?)\};", syskoc, re.S).group(1)
    accepted = set(re.findall(r'"(\w+)"', wl))
    if exported - accepted - set(re.findall(r"awnt_\w+|ntk_\w+", ntkc)):
        sys.exit("kcoverage: the shim exports a Windows-named symbol the "
                 "translator does not accept: " +
                 ", ".join(sorted(exported - accepted)))
    missing = accepted - exported
    if missing:
        sys.exit("kcoverage: the translator accepts names the shim does not "
                 "export: " + ", ".join(sorted(missing)))

    # per module: which provided names belong to which Windows module
    by_mod = {}
    unplaced = []
    for api in sorted(accepted):
        placed = False
        for m, names in mods.items():
            if api in names:
                by_mod.setdefault(m, []).append(api)
                placed = True
                break
        if not placed:
            unplaced.append(api)
    # the aggregate counts only names that exist in the denominator: a
    # documented DDI with no ntoskrnl x64 export (KeQuerySystemTime) is
    # provided but cannot be a fraction of a set that does not contain it,
    # so it stays visible on its own line instead of inflating the numerator
    placed_count = len(accepted) - len(unplaced)

    # the corpus: the probe's imports parsed here + the recorded real drivers
    probe = parse_pe_imports(ROOT / "tests" / "sysko" / "probe.sys")
    demand_rows, demand_total, demand_ok = [], 0, 0
    for drv, info in REAL_DRIVERS.items():
        for m, names in info["imports"].items():
            for n in names:
                demand_total += 1
                demand_ok += n in accepted
        demand_rows.append((drv, info))
    for m, names in sorted(probe.items()):
        for n in names:
            demand_total += 1
            demand_ok += n in accepted

    now = datetime.now(timezone.utc).strftime("%Y-%m-%d")
    lines = []
    w = lines.append
    w("# Windows kernel-mode API coverage (ring 0)")
    w("")
    w(f"Generated by [`tools/kcoverage/gen.py`](../tools/kcoverage/gen.py) on {now}.")
    w("The ring-0 counterpart of [`docs/COVERAGE.md`](COVERAGE.md): what the")
    w("`--sys-to-ko` translation accepts from a real driver, against what a")
    w(f"Windows {prov['windows']} kernel actually exports.")
    w("")
    w("Denominator: " + prov["description"] + " The name lists are committed")
    w("as `data/*.exports.txt` so the document is reproducible offline; the")
    w("binaries themselves are not. `--refresh` re-extracts from the pinned")
    w("package (hash checked) and moves the pin when a newer build is wanted.")
    w("")
    w("| Metric | Provided | Total | Coverage |")
    w("|---|---:|---:|---:|")
    for m in sorted(mods):
        have = len(by_mod.get(m, []))
        w(f"| `{m}` exports | {have} | {len(mods[m])} | {have/len(mods[m])*100:.2f}% |")
    w(f"| **all modules** | **{placed_count}** | **{total}** | "
      f"**{placed_count/total*100:.2f}%** |")
    w("")
    if unplaced:
        w(f"{len(unplaced)} further provided name(s) the Windows kernel does not export")
        w("(documented DDIs; listed below) are not counted in the aggregate, so")
        w("`all modules` is provided exports placed in the denominator, not the")
        w(f"raw provided set ({len(accepted)}).")
        w("")
    w("`__C_specific_handler` is provided by the Windows kernel too and is")
    w("counted with the provided set; the shim's own `awnt_*`/`ntk_*` hooks")
    w("are not Windows names and are not part of this table.")
    w("")
    w("## The provided surface")
    w("")
    for m in sorted(by_mod):
        w(f"### {m}")
        w("")
        apis = by_mod[m]
        for i in range(0, len(apis), 6):
            w(" · ".join(f"`{a}`" for a in apis[i:i + 6]))
        w("")
    if unplaced:
        w("### Provided names the Windows denominator does not export")
        w("")
        w("(documented DDIs that have no ntoskrnl x64 export; the shim")
        w("implements them as shim-side names)")
        w("")
        w(" · ".join(f"`{a}`" for a in unplaced))
        w("")
    w("## Documented deviations")
    w("")
    w("| API | What a driver sees |")
    w("|---|---|")
    for a in sorted(DEVIATIONS):
        w(f"| `{a}` | {DEVIATIONS[a]} |")
    w("")
    w("## The driver corpus")
    w("")
    w(f"Import sets: {demand_total} imports across the corpus, {demand_ok} ")
    w(f"provided ({demand_ok/demand_total*100:.1f}%).")
    w("")
    w("| Driver | Module | Imports | Provided | Verified |")
    w("|---|---|---:|---:|---|")
    for drv, info, in demand_rows:
        n = sum(len(v) for v in info["imports"].values())
        ok = sum(1 for names in info["imports"].values() for x in names if x in accepted)
        w(f"| `{drv}` | {info['module']} | {n} | {ok} | yes |")
    w("| `probe.sys` (test) | " + " · ".join(sorted(probe)) + " | "
      + str(sum(len(v) for v in probe.values())) + " | "
      + str(sum(1 for v in probe.values() for x in v if x in accepted))
      + " | every run of tests/sysko_vm.sh |")
    w("")
    w("## What the translation refuses, on principle")
    w("")
    for item in [
        "an import the shim does not provide (the list above is the whole surface)",
        "HIGHLOW (32-bit absolute) relocations: the rebased value does not fit",
        "writable and executable code, except the pre-Win8 INIT era artifact whose write bit is dropped with a note",
        "references into sections the translation does not emit",
        "absolute 64-bit addresses outside the Windows kernel shared data page",
        "privileged hardware instructions (IN/OUT/RDMSR/WRMSR/HLT) without the operator's explicit --allow-privileged-{read,write,halt}",
        "writes to the kernel shared data page",
        "a shared-data address literal not consumed by the recognized movabs+load or moffs64 idiom",
    ]:
        w(f"- {item}")
    w("")

    out = ROOT / "docs" / "KCOVERAGE.md"
    out.write_text("\n".join(lines) + "\n")
    summary = {
        "generated": now,
        "denominator": {m: len(v) for m, v in mods.items()},
        "provided": len(accepted),
        "provided_placed": placed_count,
        "provided_unplaced": len(unplaced),
        "corpus": {"imports": demand_total, "provided": demand_ok},
        "provenance": prov,
    }
    (HERE / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"kcoverage: docs/KCOVERAGE.md: {placed_count} provided placed "
          f"({len(accepted)} provided, {len(unplaced)} unplaced), "
          f"{total} in the Windows denominator ({placed_count/total*100:.2f}%), "
          f"corpus {demand_ok}/{demand_total}")


if __name__ == "__main__":
    main()
