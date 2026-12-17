#!/usr/bin/env python3
"""Bench: MCU even/odd offset balance and the offset-DAC position step on the aw2 image (awto-2000#316 step 2, #326).

  il_vpos_bench.py [--n N]     aw2 image loaded, AWG wired to CH1

- Signal: AWG sine 250 MHz / 24 (24 samples per period: 96- and 240-sample windows hold whole periods), 1.6 Vpp, CH1 1 V/div, 100 ns/div (decim 0, 250 MS/s).
- Per record: mean(odd) - mean(even) in ADC codes; raw shell capture vs the SCPI frame (balanced by the firmware).
- Position: frame mean code at :CHAN1:OFFS 0 / +1 div / -1 div; the offset DAC moves the data by the code step.
- Log: <repo>/tmp/logs/il_vpos_bench.log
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
LOG = ROOT / "tmp" / "logs" / "il_vpos_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCR = HOST / "vendors/hantek/2d82/scripts"
F_SIG = 250e6 / 24
CALL_S = 40       # as minmax_bench.py: one frame < 0.1 s, the scripts bound their own replies
SETTLE_S = 1.5    # relays idle + frames after a change; offset RC 100 ms in firmware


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
    codes = []
    for ln in run("wav_dump.py", "--n", "1").splitlines():
        m = re.match(r"CH1 #\d+ \+\s*\d+: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def raw_codes():
    codes = []
    for ln in run("uart_seq.py", "fpga capture 80 250 force 0").splitlines():
        m = re.match(r"\S+\s+[0-9a-f]{4}: ((?:[0-9a-f]{2} ?)+)$", ln.strip())
        if m:
            codes += [int(x, 16) for x in m.group(1).split()]
    return codes


def odd_minus_even(c):
    ev, od = c[0::2], c[1::2]
    return (sum(od) / len(od) - sum(ev) / len(ev)) if ev and od else float("nan")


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
    scpi(":SOUR:FUNC SIN", f":SOUR:FREQ {F_SIG}", ":SOUR:VOLT 1.6", ":OUTP ON", ":CHAN1:SCAL 1", ":TIM:SCAL 1e-7", ":CHAN1:OFFS 0", ":RUN")
    time.sleep(SETTLE_S)
    for i in range(a.n):
        raw, fr = raw_codes()[:240], frame_codes()
        log(f"balance {i}: raw odd-even {odd_minus_even(raw):+.2f} codes ({len(raw)} B), frame odd-even {odd_minus_even(fr):+.2f} ({len(fr)} B)")
    for off in ("0", "1", "-1", "0"):
        scpi(f":CHAN1:OFFS {off}")
        time.sleep(SETTLE_S)
        means = []
        for _ in range(a.n):
            fr = frame_codes()
            means.append(sum(fr) / len(fr) if fr else float("nan"))
        rd = scpi(":CHAN1:OFFS?")
        log(f"position OFFS {off} V (reads {rd}): frame mean code {sum(means) / len(means):.2f} (n {a.n}, min {min(means):.2f}, max {max(means):.2f})")
    scpi(":OUTP OFF", ":CHAN1:OFFS 0", ":RUN")
    return 0


if __name__ == "__main__":
    sys.exit(main())
