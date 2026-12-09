#!/bin/bash
# kcoverage: regression test for tools/kcoverage/gen.py, offline.
#
# The generator writes docs/KCOVERAGE.md and tools/kcoverage/summary.json from
# three inputs: the committed denominator lists (data/*.exports.txt), the
# shim's EXPORT_SYMBOL set and the translator's ntk_apis[] table. This test
# checks the properties that a document/report bug would break, without a
# network and without touching the tree:
#   1. the aggregate count is the PLACED provided count (names that exist in
#      the denominator), not the raw accepted set: an unplaced documented DDI
#      must appear separately and must not inflate the numerator;
#   2. the per-module rows and the aggregate agree;
#   3. the generator refuses when the shim exports a Windows-named symbol the
#      translator does not accept, and when the translator accepts a name the
#      shim does not export (tests/sysko.sh asserts the same agreement; the
#      generator is a second, independent gate);
#   4. the committed summary.json agrees with the committed document.
# Usage: tests/kcoverage.sh [build-dir]   (the build dir is unused; kept for
# the common runner signature)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
gen=$root/tools/kcoverage/gen.py
data=$root/tools/kcoverage/data
sum=$root/tools/kcoverage/summary.json

fail() { echo "kcoverage: $*" >&2; exit 1; }
skip() { echo "kcoverage: SKIP ($*)" >&2; exit 77; }

command -v python3 >/dev/null 2>&1 || skip "no python3"
[ -f "$gen" ] || fail "no $gen"
for f in "$data"/*.exports.txt; do
    [ -r "$f" ] || fail "no denominator list $f"
done

# work in a copy so the test never writes the real document (gen.py resolves
# ROOT from its own path, so the copy keeps the same tree shape)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/kcoverage.XXXXXX") || fail "cannot create a temp dir"
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/tools/kcoverage"
cp -r "$root/tools/kcoverage/gen.py" "$root/tools/kcoverage/data" "$tmp/tools/kcoverage/"
mkdir -p "$tmp/docs" "$tmp/runtime/ntk" "$tmp/tool" "$tmp/tests/sysko"
cp "$root/runtime/ntk/ntk.c" "$tmp/runtime/ntk/"
cp "$root/tool/sysko.c" "$tmp/tool/"
# the corpus parsing reads probe.sys; without it the generator cannot report
# the corpus, so give it the committed fixture
cp "$root/tests/sysko/probe.sys" "$tmp/tests/sysko/"

py() { python3 "$@"; }

# 1+2. the document + summary come out consistent with the denominator
( cd "$tmp" && python3 tools/kcoverage/gen.py ) >"$tmp/gen.log" 2>&1 \
    || { cat "$tmp/gen.log"; fail "the generator failed on the committed inputs"; }
[ -f "$tmp/docs/KCOVERAGE.md" ] || fail "the generator wrote no document"
[ -f "$tmp/tools/kcoverage/summary.json" ] || fail "the generator wrote no summary"
python3 - "$tmp" <<'PY' || fail "the generated document/summary is inconsistent"
import json, pathlib, re, sys
tmp = pathlib.Path(sys.argv[1])
doc = (tmp / "docs" / "KCOVERAGE.md").read_text()
summary = json.loads((tmp / "tools/kcoverage/summary.json").read_text())
den = summary["denominator"]
total = sum(den.values())
provided = summary["provided"]
placed = summary["provided_placed"]
unplaced = summary["provided_unplaced"]

# the aggregate row must carry the PLACED count, and the counts must add up
m = re.search(r"\|\s*\*\*all modules\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*", doc)
assert m, "no aggregate row in the document"
row_p, row_t = int(m.group(1)), int(m.group(2))
assert row_t == total, (row_t, total)
assert row_p == placed, (row_p, placed)
assert placed + unplaced == provided, (placed, unplaced, provided)

# per-module rows must sum to the placed aggregate (each name is placed in
# exactly one module by construction)
row_sum = 0
for mod, n in den.items():
    mm = re.search(r"\| `%s` exports \| (\d+) \| %d \|" % (re.escape(mod), n), doc)
    assert mm, f"no row for module {mod}"
    row_sum += int(mm.group(1))
assert row_sum == placed, (row_sum, placed)

# an unplaced name must be visible separately, never inside the aggregate
if unplaced:
    assert "does not export" in doc, "unplaced names are not called out"
print(f"kcoverage doc ok: {placed}/{total} placed, {unplaced} unplaced, {provided} provided")
PY

# 3. the two disagreement directions are both refused. Each breaks one side in
# the copied tree; both must exit non-zero with a message naming the drift.
cp "$tmp/runtime/ntk/ntk.c" "$tmp/runtime/ntk/ntk.c.bak"
cp "$tmp/tool/sysko.c" "$tmp/tool/sysko.c.bak"

# (a) the shim exports a Windows-named symbol the translator does not accept
printf 'EXPORT_SYMBOL(HalDisplayString);\n' >>"$tmp/runtime/ntk/ntk.c"
if ( cd "$tmp" && python3 tools/kcoverage/gen.py ) >"$tmp/gen_a.log" 2>&1; then
    fail "the generator accepted a shim export the translator does not accept"
fi
grep -q "translator does not accept" "$tmp/gen_a.log" || {
    cat "$tmp/gen_a.log"; fail "the shim/translator refusal has no clear message"
}
cp "$tmp/runtime/ntk/ntk.c.bak" "$tmp/runtime/ntk/ntk.c"

# (b) the translator accepts a name the shim does not export
python3 - "$tmp/tool/sysko.c" <<'PY' || fail "could not edit the translator table"
import sys
p = sys.argv[1]
s = open(p).read()
i = s.index("ntk_apis[] = {")
j = s.index("};", i)
s = s[:j] + '    "HalDisplayString",\n' + s[j:]
open(p, "w").write(s)
PY
if ( cd "$tmp" && python3 tools/kcoverage/gen.py ) >"$tmp/gen_b.log" 2>&1; then
    fail "the generator accepted a translator name the shim does not export"
fi
grep -q "translator accepts names the shim does not" "$tmp/gen_b.log" || {
    cat "$tmp/gen_b.log"; fail "the translator/shim refusal has no clear message"
}
cp "$tmp/tool/sysko.c.bak" "$tmp/tool/sysko.c"

# 4. the committed summary must agree with the committed document
python3 - "$root" <<'PY' || fail "the committed summary.json disagrees with docs/KCOVERAGE.md"
import json, pathlib, re, sys
root = pathlib.Path(sys.argv[1])
doc = (root / "docs" / "KCOVERAGE.md").read_text()
summary = json.loads((root / "tools" / "kcoverage" / "summary.json").read_text())
total = sum(summary["denominator"].values())
m = re.search(r"\|\s*\*\*all modules\*\*\s*\|\s*\*\*(\d+)\*\*\s*\|\s*\*\*(\d+)\*\*", doc)
assert m, "no aggregate row in the committed document"
assert int(m.group(2)) == total, "the committed total is stale"
placed = int(m.group(1))
assert summary.get("provided_placed", placed) == placed, "the committed placed count is stale"
PY

echo "kcoverage: ok (aggregate counts placed exports, module rows agree, both"
echo "           shim/translator disagreements are refused, committed summary in sync)"
