#!/usr/bin/env python3
"""Timing table for oc_variant.py builds (awto-2000#374): per clock net, error count and worst logic-path overshoot.

  oc_timing.py tmp/oc_enc125 tmp/oc_enc150 ...   -> JSON lines + table. Log tmp/logs/oc_timing.log
Overshoot = largest "exceeds requirements by" in the first (setup) report; min-pulse-width / IOLOGIC internal-max items listed apart.
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]


def parse(d: Path) -> dict:
    twr = (d / "impl/aw2_impl.twr").read_text(errors="replace")
    setup = twr.split("Report Information", 2)
    body = twr[: twr.find("Hold")] if False else twr
    out = {"dir": d.name, "nets": {}}
    for m in re.finditer(r'Preference: FREQUENCY NET "(\w+)" ([\d.]+) MHz ;\s+(\d+) items scored, (\d+) timing error', twr):
        net, f, n, e = m.group(1), float(m.group(2)), int(m.group(3)), int(m.group(4))
        blk = twr[m.end(): m.end() + 200000]
        end = re.search(r"\nPreference:|\nReport Summary", blk)
        blk = blk[: end.start()] if end else blk
        items = re.findall(r"Error:\s+The following path exceeds requirements by ([\d.]+)ns[^\n]*\n([^\n]*)", blk)
        paths = [float(x) for x, nxt in items if "internal maximum frequency" not in nxt]
        mpw = [(x, re.search(r"is ([\d.]+) MHz", nxt).group(1)) for x, nxt in items if "internal maximum frequency" in nxt]
        key = net
        if key in out["nets"]:
            continue   # setup report first; later copies are the hold report
        out["nets"][key] = dict(target_mhz=f, errors=e, worst_path_over_ns=max(paths, default=0.0),
                                component_fmax_mhz=min((float(b) for _, b in mpw), default=None))
    return out


if __name__ == "__main__":
    rows = [parse(Path(a)) for a in sys.argv[1:]]
    LOG = ROOT / "tmp/logs/oc_timing.log"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        for r in rows:
            fh.write(json.dumps(r) + "\n")
    for r in rows:
        print(json.dumps(r))
