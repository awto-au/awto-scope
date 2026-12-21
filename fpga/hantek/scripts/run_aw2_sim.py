#!/usr/bin/env python3
"""Integrated sim of the aw2 Diamond top: Amaranth self-test, then iverilog tb (aw2_top + core + EFB stand-in).

Work files: --out (default <repo>/tmp/aw2_sim). Needs iverilog. Log: --log.
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DIA = HERE.parent / "diamond" / "aw2"
RTL = HERE.parent / "rtl" / "aw2_gateware.py"
STEP_LIMIT_S = 120  # iverilog + vvp of ~4k lines run in seconds; 120 s = hung


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=ROOT / "tmp" / "aw2_sim")
    ap.add_argument("--log", type=Path, default=ROOT / "tmp" / "logs" / "aw2_sim.log")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    a.log.parent.mkdir(parents=True, exist_ok=True)
    v = a.out / "aw2_gateware.v"
    steps = [[sys.executable, str(RTL), "--byte-sim"],
             [sys.executable, str(RTL), "--emit-byte", str(v)],
             ["iverilog", "-g2012", "-o", str(a.out / "sim.vvp"), str(DIA / "sim" / "tb.v"), str(DIA / "sim" / "models.v"),
              str(DIA / "aw2_top.v"), str(DIA / "spi_frontend_efb.v"), str(v)],
             ["vvp", str(a.out / "sim.vvp")]]
    out = ""
    for c in steps:
        r = subprocess.run(c, capture_output=True, text=True, timeout=STEP_LIMIT_S, cwd=a.out)   # pmi_rom reads sine_rom.mem from the cwd
        out += r.stdout + r.stderr
        if r.returncode:
            break
    a.log.write_text(out)
    print(out)
    ok = r.returncode == 0 and "\nPASS" in out and "FAIL" not in out
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
