#!/usr/bin/env python3
"""Bench: digital-mode (min, max) columns keep a narrow pulse at a slow timebase (awto-2000#316).

  dig_mm_bench.py [--n N]     aw2 image (version >= 4) loaded, AWG wired to CH1

- Signal: AWG triangle 5 kHz (the 128-word ring then spans the 12 ms screen), 1.6 Vpp; trigger level 0.4 V so the digital threshold (level + 8 codes) sits just under the
  peak: a narrow pulse (a few % of the period) once per period.
  Reference: the fraction of samples that are high in a `fpga capture ... dig` word list = what point sampling shows per column.
- `fpga dig on`, SCPI frames at 1 ms/div (65 us per column pair): pairs whose max is the high level. Point sampling would
  show about the duty fraction; (min, max) shows every pair.
- Log: <repo>/tmp/logs/dig_mm_bench.log
"""
import argparse
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = Path(subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"],
                           capture_output=True, text=True).stdout.strip() or HERE.parents[2])
LOG = ROOT / "tmp" / "logs" / "dig_mm_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCR = HOST / "vendors/hantek/2d82/scripts"
CALL_S = 40       # as dig_bench.py
SETTLE_S = 1.5


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def run(script, *args):
    r = subprocess.run([sys.executable, str(SCR / script), *args], capture_output=True, text=True, timeout=CALL_S)
    return r.stdout + r.stderr


def frame_codes():
    codes = []
    for ln in run("wav_dump.py", "--n", "1").splitlines():
        m = re.match(r"CH1 #\d+ \+\s*\d+: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=4)
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        me, mine, p = os.getpid(), set(), os.getpid()
        while p:   # own process tree is excluded
            mine.add(p)
            c = subprocess.run(["pgrep", "-P", str(p)], capture_output=True, text=True).stdout.split()
            p = int(c[0]) if c else 0
        pids = [int(x) for x in subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True,
                                               text=True).stdout.split() if int(x) not in mine]
        for pid in pids:
            os.kill(pid, signal.SIGTERM)
            print(f"killed PID {pid}")
        if not pids:
            print("no running instances found")
        return 0
    run("scpi_cdc.py", ":SOUR:FUNC TRI", ":SOUR:FREQ 5e3", ":SOUR:VOLT 1.6", ":OUTP ON", ":CHAN1:SCAL 1", ":CHAN1:OFFS 0",
        ":TRIG:EDGE:LEV 0.4", ":TIM:SCAL 1e-3", ":RUN")
    run("uart_seq.py", "fpga dig on")
    hi_s = tot_s = 0
    for ln in run("uart_seq.py", "fpga capture 8c 30 0 0 dig").splitlines():
        m = re.search(r"\s(\d+)\s+(?:TRIG)?\s*t\s+(-?\d+)\s+a=(\d) b=(\d)\s+x(\d+) clocks", ln)
        if m:
            n = int(m.group(5))
            hi_s += n * (int(m.group(3)) + int(m.group(4)))
            tot_s += 2 * n
    log(f"words: {100.0 * hi_s / max(tot_s, 1):.1f} % of the samples are high ({tot_s} samples, {tot_s * 4e-9 * 1e3:.2f} ms)")
    time.sleep(SETTLE_S)
    for i in range(a.n):
        c = frame_codes()
        pairs = list(zip(c[0::2], c[1::2]))
        hi = max(c) if c else 0
        known = [p for p in pairs if 128 not in p]
        high = [p for p in known if max(p) >= hi - 2 and hi > 140]
        log(f"frame {i}: {len(c)} B, {len(pairs)} pairs, {len(known)} with data, {len(high)} with the high level (max code {hi}); "
            f"distinct codes {sorted(set(c))[:6]}")
    run("uart_seq.py", "fpga dig off")
    run("scpi_cdc.py", ":OUTP OFF", ":TRIG:EDGE:LEV 0", ":RUN")
    return 0


if __name__ == "__main__":
    sys.exit(main())
