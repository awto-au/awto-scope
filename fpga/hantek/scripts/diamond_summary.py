#!/usr/bin/env python3
"""One-line Diamond result for a run_aw2_diamond_build.py out dir: LUT4, FF, slices, EBR, timing per clock.

  diamond_summary.py OUT_DIR [OUT_DIR ...]   (default tmp/aw2_diamond). Reads impl/aw2_impl.{mrp,twr}. Log: tmp/logs/diamond_summary.log
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]


def grab(text, pat):
    m = re.search(pat, text)
    return m.group(1) if m else "?"


def summary(d: Path) -> str:
    mrp = (d / "impl" / "aw2_impl.mrp").read_text(errors="replace")
    twr = (d / "impl" / "aw2_impl.twr").read_text(errors="replace")
    res = (f"LUT4 {grab(mrp, r'Number of LUT4s:\s+(\d+)')}/1280  FF {grab(mrp, r'Number of registers:\s+(\d+)')}  "
           f"slices {grab(mrp, r'Number of SLICEs:\s+(\d+)')}/640  EBR {grab(mrp, r'Number of block RAMs:\s+(\d+)')}/7")
    clk = []
    for name in ("clkos", "clkos2"):
        m = re.search(r'FREQUENCY NET "%s" [\d.]+ MHz ;\s*\|\s*([\d.]+) MHz\|\s*([\d.]+) MHz' % name, twr)
        e = re.search(r'Preference: FREQUENCY NET "%s" [\d.]+ MHz ;\s+\d+ items scored, (\d+) timing errors' % name, twr)
        clk.append(f"{name} fmax {m.group(2)} MHz (target {m.group(1)}) {e.group(1) if e else '?'} errors" if m else f"{name} ?")
    n = re.findall(r"Error:\s+The following path exceeds requirements by ([\d.]+)ns", twr)
    return f"{d.name}: {res}  | {'; '.join(clk)} | paths over: {len(n)} worst {max(map(float, n), default=0)} ns"


if __name__ == "__main__":
    dirs = [Path(a) for a in sys.argv[1:]] or [ROOT / "tmp" / "aw2_diamond"]
    out = "\n".join(summary(d) for d in dirs)
    log = ROOT / "tmp" / "logs" / "diamond_summary.log"
    log.parent.mkdir(parents=True, exist_ok=True)
    with open(log, "a") as fh:
        fh.write(out + "\n")
    print(out)
