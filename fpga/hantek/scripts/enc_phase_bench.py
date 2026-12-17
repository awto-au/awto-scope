#!/usr/bin/env python3
"""Bench: which ADC slice of the aw2 pair is the earlier sample (ENCA/ENCB phase, awto-2000#316).

- Unit runs the aw2 image in SRAM (`fpga load sram --yes`), AWG wired to CH1, FAST CH1 on (both ADCs see CH1).
- Per capture (decim 0, 250 MS/s): ring byte at an even address = slice A, odd = slice B, 4 ns apart by assumption.
- Fit a sine (common f, per-slice phase/offset) over unclipped samples; skew s = t_B - t_A = 4 ns - dphi / (2 pi f).
- s > 0: A earlier (aw2_gateware contract); s < 0: B earlier.
- Shell access goes through uart_seq.py (one UART logger only, never a second one on the port).
- Log: <repo>/tmp/logs/enc_phase_bench.log
"""
import argparse
import math
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = Path(subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"],
                           capture_output=True, text=True).stdout.strip() or HERE.parents[2])
LOG = ROOT / "tmp" / "logs" / "enc_phase_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SEQ = HOST / "vendors/hantek/2d82/scripts/uart_seq.py"
# one shell command: 250 samples read over 24 MHz SPI + arm; uart_seq's own reply limit (3 s) bounds it
CALL_S = 40
T_SAMPLE_NS = 4.0
HEX = re.compile(r"^\S+\s+([0-9a-f]{4}): ((?:[0-9a-f]{2} ?)+)$")


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def shell(*cmds):
    r = subprocess.run([sys.executable, str(SEQ), *cmds], capture_output=True, text=True, timeout=CALL_S)
    return r.stdout


def parse_capture(text):
    """Return (start_addr, bytes) of the hexdump."""
    rows = {}
    for ln in text.splitlines():
        m = HEX.match(ln.strip())
        if m:
            rows[int(m.group(1), 16)] = [int(x, 16) for x in m.group(2).split()]
    if not rows:
        return None
    start = min(rows)
    data = []
    for a in sorted(rows):
        data += rows[a]
    return start, data


def fit(start, data, fmin, fmax):
    """Sine fit, common f: grid + refine. Returns (f_hz, skew_ns, rms)."""
    n = len(data)
    addr = start + np.arange(n)
    y = np.array(data, float)
    t = addr * T_SAMPLE_NS * 1e-9
    isb = (addr & 1) == 1
    ok = (y > 1) & (y < 254)
    best = None
    for f in np.concatenate([np.linspace(fmin, fmax, 400)]):
        err, ph = lsq(f, t, y, isb, ok)
        if best is None or err < best[0]:
            best = (err, f, ph)
    f0 = best[1]
    for f in np.linspace(f0 - (fmax - fmin) / 400, f0 + (fmax - fmin) / 400, 201):
        err, ph = lsq(f, t, y, isb, ok)
        if err < best[0]:
            best = (err, f, ph)
    err, f, ph = best
    dph = (ph[1] - ph[0] + math.pi) % (2 * math.pi) - math.pi   # B phase minus A phase, wrapped
    e_s = dph / (2 * math.pi * f)
    return f, T_SAMPLE_NS - e_s * 1e9, math.sqrt(err / max(ok.sum(), 1))


def lsq(f, t, y, isb, ok):
    cols = []
    for sel in (~isb, isb):
        s = sel & ok
        cols.append((s, np.cos(2 * np.pi * f * t) * s, np.sin(2 * np.pi * f * t) * s, s.astype(float)))
    M = np.stack([c for grp in cols for c in grp[1:]], axis=1)
    sol, *_ = np.linalg.lstsq(M[ok], y[ok], rcond=None)
    err = float(np.sum((M[ok] @ sol - y[ok]) ** 2))
    ph = [math.atan2(sol[1], sol[0]), math.atan2(sol[4], sol[3])]
    return err, ph


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--hz", type=int, default=5_000_000)
    ap.add_argument("--n", type=int, default=12, help="captures")
    ap.add_argument("--setup", action="store_true", help="afe 1/2, FAST CH1, AWG sine before capturing")
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        me = os.getpid()
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        mine, p = {me}, me
        while True:   # exclude own process tree
            c = subprocess.run(["pgrep", "-P", str(p)], capture_output=True, text=True).stdout.split()
            if not c:
                break
            p = int(c[0]); mine.add(p)
        pids = [int(x) for x in r.stdout.split() if int(x) not in mine]
        for pid in pids:
            os.kill(pid, signal.SIGTERM)
            print(f"killed PID {pid}")
        if not pids:
            print("no running instances found")
        return 0
    if a.setup:
        out = shell("fpga afe 1 1000 dc", "sleep:300", "fpga afe 2 1000 dc", "sleep:300", "fpga write 1d20 01",
                    f"fpga awg sine {a.hz} 1200 0", "sleep:500")
        log("setup: " + " | ".join(ln for ln in out.splitlines() if "fpga" in ln)[-300:])
    skews = []
    for i in range(a.n):
        got = parse_capture(shell("fpga capture 80 250 force 0"))
        if not got:
            log(f"capture {i}: no data")
            continue
        f, s, rms = fit(got[0], got[1], a.hz * 0.9, a.hz * 1.1)
        skews.append(s)
        log(f"capture {i}: start {got[0]} n {len(got[1])} f {f / 1e6:.4f} MHz skew t_B-t_A {s:+.2f} ns rms {rms:.2f} codes")
    if skews:
        s = np.array(skews)
        log(f"RESULT f_awg {a.hz} Hz: t_B - t_A = {s.mean():+.2f} ns (sd {s.std():.2f}, n {len(s)}); "
            f"{'A earlier' if s.mean() > 0 else 'B earlier'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
