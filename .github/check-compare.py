# SPDX-License-Identifier: GPL-3.0-or-later
"""What fails with a branch's patches (head) and not with main's (base), by system and log."""
import pathlib
import re
import sys

LINE = re.compile(r"^\s*(?:TRY \d+ )?(FAIL|TIMEOUT|ABORT|SIG\w+|LEAK-FAIL)\s*\[[^]]*\]\s*(?:\([^)]*\)\s*)?(.+?)\s*$")
SUMMARY = re.compile(r"^\s*Summary\s*\[[^]]*\]\s*(.+)$")
root, bad = pathlib.Path(sys.argv[1]), False


def read(path):
    failed, summary = set(), None
    for line in path.read_text(errors="replace").splitlines():
        if m := LINE.match(line):
            failed.add(m[2])
        elif m := SUMMARY.match(line):
            summary = m[1]
    return failed, summary


for head in sorted(root.glob("*-head")):
    base = root / (head.name.removesuffix("-head") + "-base")
    print(f"## {head.name.removesuffix('-head')}")
    for name in ("plain.log", "device.log"):
        if name == "device.log" and not head.name.startswith("ubuntu"):
            continue
        if not (head / name).exists() or not (base / name).exists():
            print(f"- {name}: missing on one side")
            bad = True
            continue
        (h, hs), (b, bs) = read(head / name), read(base / name)
        print(f"- {name}: head {hs}; base {bs}")
        if hs is None or bs is None:
            print("  - a run did not come to its end")
            bad = True
        for t in sorted(h - b):
            print(f"  - **new failure**: {t}")
            bad = True
        for t in sorted(b - h):
            print(f"  - fixed: {t}")
    g = "golden_hashes.tsv"
    if (head / g).exists() and (base / g).exists():
        rows = [set((d / g).read_text().splitlines()) for d in (head, base)]
        moved = sorted({" ".join(r.split("\t")[:2]) for r in rows[0] ^ rows[1]})
        print(f"- golden hashes: {len(moved)} rows differ")
        for r in moved[:40]:
            print(f"  - {r}")
sys.exit(bad)
