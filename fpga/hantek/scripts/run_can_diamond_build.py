#!/usr/bin/env python3
"""Build the CAN decoder gateware with Diamond (headless): emit Verilog, generate LPF, run diamondc.

  run_can_diamond_build.py [--out DIR] [--iomap V07.iomap.tsv] [--bus-from-pll 0|1] [--par-cost N]

Stall guard: kill on 60 s without output. Log: --log (default <repo>/tmp/logs/can_diamond_build.log).
"""
import argparse
import os
import select
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
STALL_S = 60     # Diamond prints progress per stage; 60 s silent = hung
TOTAL_S = 1200   # backstop, 3x a generous cold build for this part


def repo_root() -> Path:
    if os.environ.get("AWTO_SCOPE_REPO"):
        return Path(os.environ["AWTO_SCOPE_REPO"])
    r = subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    return Path(r.stdout.strip()) if r.returncode == 0 else HERE.parents[2]


ROOT = repo_root()
DIA = ROOT / "fpga" / "hantek" / "diamond" / "can"
AW2 = ROOT / "fpga" / "hantek" / "diamond" / "aw2"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--diamond", default=os.environ.get("DIAMOND", "/home/dan/lscc/diamond/3.14"))
    ap.add_argument("--out", default=str(ROOT / "tmp" / "can_diamond"))
    ap.add_argument("--log", default=str(ROOT / "tmp" / "logs" / "can_diamond_build.log"))
    ap.add_argument("--awg", action="store_true", help="include the AWG test source")
    ap.add_argument("--iomap", help="V07 iomap: check pins while generating the LPF")
    ap.add_argument("--bus-from-pll", default="1", choices=["0", "1"])
    ap.add_argument("--par-cost", help="PAR cost table (placement seed); default: CAN_PAR_COST env, else Diamond default")
    ap.add_argument("--synthesis", default="lse", choices=["lse", "synplify"], help="synthesis engine")
    ap.add_argument("--syn-opts", default="", help="comma list of strategy PROP_X=value (see size_sweep.py presets)")
    ap.add_argument("--stop", choices=["map", "par"], help="stop after map/par (no bitstream)")
    a = ap.parse_args()

    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    Path(a.log).parent.mkdir(parents=True, exist_ok=True)
    pre = [[sys.executable, str(ROOT / "fpga/hantek/rtl/can/can_gateware.py"), "--emit", str(out / "can_gateware.v")] + (["--awg"] if a.awg else []),
           [sys.executable, str(AW2 / "aw2_pins.py"), "--out", str(out / "aw2_pins.lpf")] + (["--iomap", a.iomap] if a.iomap else [])]
    for c in pre:
        r = subprocess.run(c, capture_output=True, text=True)
        sys.stdout.write(r.stdout + r.stderr)
        if r.returncode:
            return r.returncode

    bindir = f"{a.diamond}/bin/lin64"
    env = dict(os.environ, CAN_OUT=str(out), bindir=bindir, CAN_BUS_FROM_PLL=a.bus_from_pll)
    env["CAN_SYNTHESIS"] = a.synthesis
    env["CAN_SYN_OPTS"] = a.syn_opts
    if a.stop:
        env["CAN_STOP"] = a.stop
    if a.par_cost:
        env["CAN_PAR_COST"] = a.par_cost
    cmd = f"source {bindir}/diamond_env && exec diamondc {DIA / 'build.tcl'}"
    p = subprocess.Popen(["bash", "-c", cmd], cwd=out, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    start = last = time.time()
    last_line = ""
    with open(a.log, "wb") as log:
        while True:
            r, _, _ = select.select([p.stdout], [], [], 5)
            now = time.time()
            if r:
                line = p.stdout.readline()
                if not line:
                    break
                log.write(line); log.flush()
                sys.stdout.buffer.write(line); sys.stdout.flush()
                last, last_line = now, line.decode(errors="replace").strip()
            if now - last > STALL_S or now - start > TOTAL_S:
                p.kill()
                msg = (f"STALL/TIMEOUT: silent {now - last:.0f}s (limit {STALL_S}s), total {now - start:.0f}s "
                       f"(limit {TOTAL_S}s), loadavg {os.getloadavg()}, last line: {last_line}\n")
                log.write(msg.encode()); sys.stderr.write(msg)
                return 2
    return p.wait()


if __name__ == "__main__":
    sys.exit(main())
