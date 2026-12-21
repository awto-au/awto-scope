#!/usr/bin/env python3
"""Synthesise + place-and-route aw2_gateware on the target part; report LUT4/FF/EBR and Fmax.

- Target: LCMXO2-1200HC-4TG100C (the 2D82's part, IDCODE 0x012BA043).
- Fabric clock constraint 125 MHz = ADC encode clock (#227).
- Design: the shipped image, aw2_gateware.emit_byte() (byte frontend, RING_DEPTH, ram_pmi).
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
    """The shipped image: aw2_gateware.emit_byte() (byte frontend, RING_DEPTH, ram_pmi), same as the Diamond build."""
    sys.path.insert(0, str(RTL))
    from aw2_gateware import emit_byte
    path = WORK / f"{TOP}.v"
    emit_byte(str(path))
    # yosys has no Lattice PMI: read the behavioural model the simulation uses (infers the same EBR)
    models = (REPO / "fpga/hantek/diamond/aw2/sim/models.v").read_text()
    m = re.search(r"module pmi_ram_dp\b.*?endmodule\n", models, re.S)
    # the model reads its init file even for "none" (the simulator ignores that); yosys does not
    (WORK / "pmi_ram_dp.v").write_text(m.group(0).replace(
        "initial $readmemh(pmi_init_file, mem);", 'initial if (pmi_init_file != "none") $readmemh(pmi_init_file, mem);'))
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
    ap.add_argument("--all-seeds", action="store_true",
                    help=f"place with every seed in {SEEDS}; report Fmax per seed and the worst")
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
    ys = run("yosys", ["yosys", "-p", f"read_verilog -defer {WORK / 'pmi_ram_dp.v'}; read_verilog {vfile}; synth_lattice -family xo2 "
                       f"-top {TOP} -json {jfile}; stat"], WORK / "yosys.log")
    cells = {m.group(2): int(m.group(1))
             for m in re.finditer(r"^\s+(\d+)\s+(?:[\d.]+\s+)?(\S+)\s*$", ys.split("Printing statistics")[-1], re.M)}

    # nextpnr-machxo2 0.11.1 sometimes fails dedicated clock routing for a placement
    # ("Failed to route net clk ... using dedicated routing"); another seed places
    # differently. Seeds tried in order; the first that routes is reported.
    per_seed = {}
    for seed in SEEDS:
        rpath = WORK / f"report_seed{seed}.json"
        npr = run("nextpnr", [nextpnr_cmd(), "--device", DEVICE, "--json", str(jfile),
                              "--freq", "125", "--timing-allow-fail", "--seed", str(seed),
                              "--report", str(rpath)],
                  WORK / f"nextpnr_seed{seed}.log", fatal=False)
        if npr is not None:
            per_seed[seed] = json.loads(rpath.read_text())
            if not args.all_seeds:
                break
    if not per_seed:
        log(f"FAIL nextpnr: no seed of {SEEDS} placed and routed"); sys.exit(1)
    seed0 = min(per_seed)
    log(f"  reporting --seed {seed0}")
    rep = per_seed[seed0]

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
    if args.all_seeds:
        log(""); log(f"Fmax per seed (routed {len(per_seed)} of {len(SEEDS)}):")
        for clk in rep.get("fmax", {}):
            got = {sd: r["fmax"][clk]["achieved"] for sd, r in per_seed.items() if clk in r.get("fmax", {})}
            row = "  ".join(f"s{sd} {f:.1f}" for sd, f in got.items())
            log(f"  {clk:<24} {row}  worst {min(got.values()):.1f} MHz")
    _log_fh.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
