#!/usr/bin/env python3
"""Run Diamond builds of aw2 / Test & Diag under size-oriented option presets; print LUT4/slices/timing.

  size_sweep.py --design aw2|testdiag [--features awg,meter] [--presets a,b,c] [--jobs 4] [--stop map|par]
  size_sweep.py --kill
Results: tmp/size_sweep/<design>_<preset>/ ; log tmp/logs/size_sweep.log. Stall guard lives in the build drivers (60 s).
"""
import argparse
import concurrent.futures as cf
import os
import re
import signal
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("AWTO_SCOPE_REPO") or subprocess.run(
    ["git", "-C", str(HERE), "rev-parse", "--show-toplevel"], capture_output=True, text=True).stdout.strip())
LOG = ROOT / "tmp" / "logs" / "size_sweep.log"
LSE_AREA = "PROP_LST_OptimizeGoal=Area"
PRESETS = {  # name -> (synthesis, strategy options)
    "base": ("lse", ""),
    "area": ("lse", LSE_AREA),
    "balanced": ("lse", "PROP_LST_OptimizeGoal=Balanced"),
    "area_pack100": ("lse", LSE_AREA + ",PROP_MAP_PackLogMapDes=100"),
    "area_pfumux": ("lse", LSE_AREA + ",PROP_LST_MuxStyle=PFU Mux"),
    "area_nodup": ("lse", LSE_AREA + ",PROP_LST_RemoveDupRegs=False"),
    "area_noshare": ("lse", LSE_AREA + ",PROP_LST_ResourceShare=False"),
    "area_nocarry": ("lse", LSE_AREA + ",PROP_LST_CarryChain=False"),
    "area_fsmbin": ("lse", LSE_AREA + ",PROP_LST_FSMEncodeStyle=Binary"),
    "area_ramdist": ("lse", LSE_AREA + ",PROP_LST_RAMStyle=Distributed"),
    "t_fsmbin": ("lse", "PROP_LST_FSMEncodeStyle=Binary"),
    "t_pfumux": ("lse", "PROP_LST_MuxStyle=PFU Mux"),
    "t_pack100": ("lse", "PROP_MAP_PackLogMapDes=100"),
    "t_f125": ("lse", "PROP_LST_EdfFrequency=125"),
    "t_f62": ("lse", "PROP_LST_EdfFrequency=62"),
    "t_fsmbin_f125": ("lse", "PROP_LST_FSMEncodeStyle=Binary,PROP_LST_EdfFrequency=125"),
    "t_nodup": ("lse", "PROP_LST_RemoveDupRegs=False"),
    "syn": ("synplify", ""),
    "syn_area": ("synplify", "PROP_SYN_EdfArea=True,PROP_SYN_EdfFrequency=1"),
    "syn_area_pack": ("synplify", "PROP_SYN_EdfArea=True,PROP_SYN_EdfFrequency=1,PROP_MAP_PackLogMapDes=100"),
}


def grab(text, pat):
    m = re.search(pat, text)
    return m.group(1) if m else "?"


def summary(out: Path) -> str:
    mrp = next(iter((out / "impl").glob("*_impl.mrp")), None)
    if not mrp:
        return "no mrp (build failed)"
    t = mrp.read_text(errors="replace")
    s = (f"LUT4 {grab(t, r'Number of LUT4s:\s+(\d+)')}  FF {grab(t, r'Number of registers:\s+(\d+)')}  "
         f"slices {grab(t, r'Number of SLICEs:\s+(\d+)')}  EBR {grab(t, r'Number of block RAMs:\s+(\d+)')}")
    twr = next(iter((out / "impl").glob("*_impl.twr")), None)
    if twr:
        tt = twr.read_text(errors="replace")
        errs = re.findall(r"(\d+) items scored, (\d+) timing errors", tt)
        fm = re.findall(r'FREQUENCY NET "(\w+)" [\d.]+ MHz ;\s*\|\s*[\d.]+ MHz\|\s*([\d.]+) MHz', tt)
        s += f"  | timing errors {[e[1] for e in errs]}  fmax {dict(fm)}"
    return s


def run(design, features, preset, stop):
    synth, opts = PRESETS[preset]
    out = ROOT / "tmp" / "size_sweep" / f"{design}_{preset}"
    drv = "run_aw2_diamond_build.py" if design == "aw2" else "run_testdiag_diamond_build.py"
    cmd = [sys.executable, str(HERE / drv), "--out", str(out), "--log", str(out) + ".log",
           "--synthesis", synth, "--syn-opts", opts, "--stop", stop]
    if design == "testdiag":
        cmd += ["--features", features]
    r = subprocess.run(cmd, capture_output=True, text=True)
    line = f"{design}[{features if design == 'testdiag' else ''}] {preset:14s} rc={r.returncode} {summary(out)}"
    with open(LOG, "a") as fh:
        fh.write(line + "\n")
    print(line, flush=True)
    return line


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--design", choices=["aw2", "testdiag"])
    ap.add_argument("--features", default="awg,meter")
    ap.add_argument("--presets", default=",".join(PRESETS))
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--stop", default="par", choices=["map", "par"])
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        r = subprocess.run(["pgrep", "-f", "size_sweep.py"], capture_output=True, text=True)
        pids = [int(p) for p in r.stdout.split() if int(p) != os.getpid()]
        for p in pids:
            os.kill(p, signal.SIGTERM)
            print(f"killed PID {p}")
        if not pids:
            print("no running instances found")
        return 0
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        list(ex.map(lambda p: run(a.design, a.features, p, a.stop), a.presets.split(",")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
