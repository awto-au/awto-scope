#!/usr/bin/env python3
"""Bench: aw2 SAMPLE vs MINMAX decimation and the V07 backend on the same AWG signal (awto-2000#316 step 1).

  minmax_bench.py --tag aw2 [--raw]    aw2 image loaded: SCPI frames (MINMAX at decim >= SCOPE_ACQ_MINMAX_DECIM);
                                       --raw adds shell captures with and without `mm` (SAMPLE reference)
  minmax_bench.py --tag v07            after `fpga load v07-refresh`: stock backend, SCPI frames

- Signal: AWG sine at f_alias = 250 MHz / 256 (a multiple of every SAMPLE rate at decim >= 8), 1.6 Vpp.
  A subsampled capture sees one phase of it (flat line); a min/max capture sees the full swing.
- Timebases 1 ms/div and 100 us/div (12 divisions, 256 samples: decim 14 and 11).
- Per frame: spread = max - min over the 256 ADC codes (DC offset removed), VPP from :MEAS.
- Shell/SCPI go through uart_seq.py / scpi_cdc.py / wav_dump.py of the awto-2000 checkout. Log: <repo>/tmp/logs/minmax_bench.log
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
LOG = ROOT / "tmp" / "logs" / "minmax_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCR = HOST / "vendors/hantek/2d82/scripts"
F_ALIAS = 976562.5
TBS = ((1e-3, 14), (1e-4, 11))     # s/div, log2 decimation the firmware picks (12 div / 256 samples)
# longest call: one fresh frame at 1 ms/div = 2 x 12 ms record + poll < 0.1 s; uart_seq/scpi_cdc bound their own replies
CALL_S = 40
SETTLE_S = 1.5   # frames after a timebase/AWG change: relays idle, 2 x 33 ms refresh + margin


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


def frame_codes():
    out = run("wav_dump.py", "--n", "1")
    codes = []
    for ln in out.splitlines():
        m = re.match(r"CH1 #\d+ \+\s*\d+: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def raw_codes(decim, mm):
    out = run("uart_seq.py", f"fpga capture 80 250 force {decim}" + (" mm" if mm else ""))
    codes = []
    for ln in out.splitlines():
        m = re.match(r"\S+\s+[0-9a-f]{4}: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def spread(c):
    return (max(c) - min(c), min(c), max(c)) if c else (0, 0, 0)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--tag", choices=("aw2", "v07"), default="aw2")
    ap.add_argument("--raw", action="store_true")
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
    scpi(":SOUR:FUNC SIN", f":SOUR:FREQ {F_ALIAS}", ":SOUR:VOLT 1.6", ":OUTP ON", ":CHAN1:SCAL 1")
    for tb, decim in TBS:
        scpi(f":TIM:SCAL {tb:g}", ":RUN")
        time.sleep(SETTLE_S)
        for i in range(a.n):
            vpp, vmax, vmin = (scpi(":MEAS:ITEM? VPP,CHAN1", ":MEAS:ITEM? VMAX,CHAN1", ":MEAS:ITEM? VMIN,CHAN1") + ["?"] * 3)[:3]
            sp = spread(frame_codes())
            log(f"{a.tag} {tb * 1e6:g} us/div SCPI frame {i}: VPP {vpp} V (max {vmax}, min {vmin}); codes spread {sp[0]} [{sp[1]}..{sp[2]}]")
        if a.raw:
            for mm in (False, True):
                for i in range(a.n):
                    sp = spread(raw_codes(decim, mm))
                    log(f"{a.tag} {tb * 1e6:g} us/div raw decim {decim} {'MINMAX' if mm else 'SAMPLE'} {i}: codes spread {sp[0]} [{sp[1]}..{sp[2]}]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
