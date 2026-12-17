#!/usr/bin/env python3
"""Bench: aw2 digital mode (run-length words) against the 8-bit SAMPLE capture of the same AWG square (awto-2000#316 step 3).

  dig_bench.py [--n N]     aw2 image (version >= 4) loaded, AWG wired to CH1

- Signal: AWG square 1 MHz and 3 MHz, 1.6 Vpp, CH1 1 V/div, FAST CH1 on (set by the scope backend).
- Digital: `fpga capture 80 30 0 0 dig` (Schmitt 120 / 136, rising edge); run lengths -> high / low times in 4 ns samples.
- Reference: `fpga capture 80 250 force 0` (8-bit samples, same thresholds); complete high / low runs inside the window.
- Frame: `fpga dig on`, SCPI frame at 100 ns/div (decim 0): level transitions per column vs the period in columns.
- Log: <repo>/tmp/logs/dig_bench.log
"""
import argparse
import os
import re
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = Path(subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"],
                           capture_output=True, text=True).stdout.strip() or HERE.parents[2])
LOG = ROOT / "tmp" / "logs" / "dig_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCR = HOST / "vendors/hantek/2d82/scripts"
CALL_S = 40       # as minmax_bench.py: the scripts bound their own replies; a 128-line word dump is < 1 s at 115200
SETTLE_S = 1.5
WORD = re.compile(r"\s(\d+)\s+(TRIG)?\s*t\s+(-?\d+)\s+a=(\d) b=(\d)\s+x(\d+) clocks")
LO, HI = 120, 136


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def run(script, *args):
    r = subprocess.run([sys.executable, str(SCR / script), *args], capture_output=True, text=True, timeout=CALL_S)
    return r.stdout + r.stderr


def scpi(*cmds):
    out = run("scpi_cdc.py", *cmds)
    return [m.group(1).strip() for m in re.finditer(r"<< (.*?)  \(", out)]


def dig_bits():
    """Words of one digital capture -> (sample bits oldest first, trigger sample index in them)."""
    bits, trig = [], None
    for ln in run("uart_seq.py", "fpga capture 80 30 0 0 dig").splitlines():
        m = WORD.search(ln)
        if m:
            if m.group(2):
                trig = len(bits)
            bits += [int(m.group(4)), int(m.group(5))] * int(m.group(6))
    return bits, trig


def raw_bits():
    codes = []
    for ln in run("uart_seq.py", "fpga capture 80 250 force 0").splitlines():
        m = re.match(r"\S+\s+[0-9a-f]{4}: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    lvl, out = 0, []
    for c in codes:
        lvl = 1 if c >= HI else 0 if c < LO else lvl
        out.append(lvl)
    return out


def runs(bits):
    """(level, length) of the complete runs (first and last are cut by the window)."""
    out, c, n = [], None, 0
    for b in bits:
        if b == c:
            n += 1
        else:
            if c is not None:
                out.append((c, n))
            c, n = b, 1
    return out[1:]


def frame_cols():
    codes = []
    for ln in run("wav_dump.py", "--n", "1").splitlines():
        m = re.match(r"CH1 #\d+ \+\s*\d+: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def stats(rs):
    hi = [n for c, n in rs if c == 1]
    lo = [n for c, n in rs if c == 0]
    f = lambda v: f"{statistics.mean(v):.1f} (n {len(v)}, min {min(v)}, max {max(v)})" if v else "none"
    return f"high {f(hi)}  low {f(lo)}"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=3)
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
    scpi(":CHAN1:SCAL 1", ":OUTP ON")
    for f_hz in (1e6, 3e6):
        scpi(":SOUR:FUNC SQU", f":SOUR:FREQ {f_hz:g}", ":SOUR:VOLT 1.6", ":TIM:SCAL 1e-7", ":RUN")
        time.sleep(SETTLE_S)
        want = 250e6 / f_hz / 2
        log(f"square {f_hz / 1e6:g} MHz: half period {want:g} samples")
        for i in range(a.n):
            bits, trig = dig_bits()
            log(f"  digital {i}: {len(bits)} samples in the words, trigger at {trig}, {stats(runs(bits))}")
        for i in range(a.n):
            log(f"  8-bit   {i}: {stats(runs(raw_bits()))}")
        scpi(":RUN")
        run("uart_seq.py", "fpga dig on")
        time.sleep(SETTLE_S)
        cols = frame_cols()
        ed = [i for i in range(1, len(cols)) if (cols[i] > 128) != (cols[i - 1] > 128) and 128 not in (cols[i], cols[i - 1])]
        log(f"  frame (100 ns/div, 4 ns/column): {len(cols)} columns, transitions at {ed}, spacing {[b - a for a, b in zip(ed, ed[1:])]}, codes {sorted(set(cols))[:4]}")
        run("uart_seq.py", "fpga dig off")
    scpi(":OUTP OFF", ":RUN")
    return 0


if __name__ == "__main__":
    sys.exit(main())
