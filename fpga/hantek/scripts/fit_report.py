#!/usr/bin/env python3
"""Synthesise + place-and-route aw2_gateware on the target part; report LUT4/FF/EBR and Fmax.

- Target: LCMXO2-1200HC-4TG100C (the 2D82's part, IDCODE 0x012BA043).
- Flow: Amaranth -> Verilog (tmp) -> yosys synth_lattice -family xo2 -> nextpnr-machxo2.
- I/O unconstrained (no LPF yet): numbers are fabric use + an Fmax estimate, not a board fit.
- Tools: `yosys`, `yowasp-nextpnr-machxo2` (pip) or `nextpnr-machxo2` on PATH.
- Log: tmp/logs/fit_report.log; work files: tmp/fit_report/.
"""
import argparse
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

DEVICE = "LCMXO2-1200HC-4TG100C"
TOP = "aw2_gateware"
# Stall guard (host-process rule): no output line for 60 s = hung.
STALL_S = 60
# Overall backstop: 3x measured cold worst case per tool (see fit_report.log for the run times).
LIMIT_S = {"yosys": 3, "nextpnr": 5}
SEEDS = (1, 2, 3, 4, 5)


def repo_root() -> Path:
    env = os.environ.get("AWTO_SCOPE_REPO")
    if env and Path(env).is_dir():
        return Path(env).resolve()
    here = Path(__file__).resolve().parent
    try:
        out = subprocess.run(["git", "-C", str(here), "rev-parse", "--show-toplevel"],
                             capture_output=True, text=True, timeout=0.25)
        if out.returncode == 0 and out.stdout.strip():
            return Path(out.stdout.strip())
    except (OSError, subprocess.SubprocessError):
        pass
    return here.parents[2]


REPO = repo_root()
RTL = REPO / "fpga" / "hantek" / "rtl"
WORK = REPO / "tmp" / "fit_report"
LOG = REPO / "tmp" / "logs" / "fit_report.log"
_log_fh = None


def log(msg=""):
    print(msg, flush=True)
    _log_fh.write(msg + "\n"); _log_fh.flush()


def run(name, argv, out_path, fatal=True):
    """Run a tool with a stall guard + overall limit; full output to out_path."""
    t0 = time.monotonic(); last = [t0, ""]
    with open(out_path, "w") as fh:
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        os.set_blocking(p.stdout.fileno(), False)
        while True:
            line = p.stdout.readline()
            now = time.monotonic()
            if line:
                fh.write(line); last[:] = [now, line.rstrip()]
                continue
            if p.poll() is not None:
                fh.write(p.stdout.read() or "")
                break
            if now - last[0] > STALL_S or now - t0 > LIMIT_S[name]:
                p.kill(); p.wait()
                why = "stalled" if now - last[0] > STALL_S else "over limit"
                log(f"FAIL {name}: {why} after {now - t0:.1f} s (limit {LIMIT_S[name]} s, "
                    f"stall {STALL_S} s); last line: {last[1]!r}; loadavg {os.getloadavg()}")
                sys.exit(2)
            time.sleep(0.05)
    dt = time.monotonic() - t0
    log(f"  {name}: rc={p.returncode} in {dt:.1f} s -> {out_path.relative_to(REPO)}")
    if p.returncode:
        log(f"FAIL {name}: see {out_path}")
        if fatal:
            sys.exit(1)
        return None
    return out_path.read_text()


def emit_verilog() -> Path:
    sys.path.insert(0, str(RTL))
    from amaranth.back import verilog
    from aw2_gateware import Aw2Gateware
    dut = Aw2Gateware(depth=256)
    v = verilog.convert(dut, name=TOP, ports=dut.ports())
    path = WORK / f"{TOP}.v"
    path.write_text(v)
    return path


def nextpnr_cmd():
    for exe in ("nextpnr-machxo2", "yowasp-nextpnr-machxo2"):
        if shutil.which(exe):
            return exe
    log("FAIL: no nextpnr-machxo2 (pip install yowasp-nextpnr-machxo2)"); sys.exit(1)


def main():
    global _log_fh
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kill", action="store_true", help="kill running instances and exit")
    args = ap.parse_args()
    if args.kill:
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        pids = [int(x) for x in r.stdout.split() if int(x) != os.getpid()]
        for pid in pids:
            os.kill(pid, signal.SIGTERM); print(f"killed PID {pid}")
        print("no running instances found" if not pids else "")
        return 0

    WORK.mkdir(parents=True, exist_ok=True); LOG.parent.mkdir(parents=True, exist_ok=True)
    _log_fh = open(LOG, "w")
    log(f"fit_report: {TOP} on {DEVICE}")
    vfile = emit_verilog()
    log(f"  emitted {vfile.relative_to(REPO)}")

    jfile = WORK / f"{TOP}.json"
    ys = run("yosys", ["yosys", "-p", f"read_verilog {vfile}; synth_lattice -family xo2 "
                       f"-top {TOP} -json {jfile}; stat"], WORK / "yosys.log")
    cells = {m.group(2): int(m.group(1))
             for m in re.finditer(r"^\s+(\d+)\s+(?:[\d.]+\s+)?(\S+)\s*$", ys.split("Printing statistics")[-1], re.M)}

    # nextpnr-machxo2 0.11.1 sometimes fails dedicated clock routing for a placement
    # ("Failed to route net clk ... using dedicated routing"); another seed places
    # differently. Seeds tried in order; the one used is logged.
    for seed in SEEDS:
        npr = run("nextpnr", [nextpnr_cmd(), "--device", DEVICE, "--json", str(jfile),
                              "--freq", "100", "--timing-allow-fail", "--seed", str(seed),
                              "--report", str(WORK / "report.json")],
                  WORK / f"nextpnr_seed{seed}.log", fatal=False)
        if npr is not None:
            log(f"  placed with --seed {seed}")
            break
    else:
        log(f"FAIL nextpnr: no seed of {SEEDS} placed and routed"); sys.exit(1)
    rep = json.loads((WORK / "report.json").read_text())

    log(""); log("yosys cells (pre-pack):")
    for k in sorted(cells):
        if k.isupper() or k.startswith("TRELLIS") or k.startswith("$"):
            log(f"  {k:<16} {cells[k]}")
    log(""); log(f"nextpnr utilisation ({DEVICE}):")
    for k, v in sorted(rep.get("utilization", {}).items()):
        if v["used"]:
            log(f"  {k:<16} {v['used']:>5} / {v['available']:<5} ({100 * v['used'] / v['available']:.0f} %)")
    log(""); log("Fmax:")
    for clk, v in rep.get("fmax", {}).items():
        log(f"  {clk:<24} achieved {v['achieved']:.1f} MHz (constraint {v['constraint']:.0f} MHz)")
    _log_fh.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
