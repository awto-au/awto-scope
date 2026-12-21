#!/usr/bin/env python3
"""Bench: :MEAS FREQ on aw2 pair frames and :WAV:MODE RAW ring read (awto-2000#327 items 1, 2).

  pair_meas_bench.py --tag aw2 [--raw]   aw2 image loaded; --raw also reads the ring (:WAV:MODE RAW)
  pair_meas_bench.py --tag v07           after `fpga load v07-refresh`: same FREQ sweep on the stock backend

- AWG sine, 3 periods in the 12 divisions per timebase (f = 0.25 / tb), 1.6 Vpp, CH1 1 V/div: n x :MEAS FREQ, error %.
- --raw: AWG sine 3 periods at 1 ms/div; :WAV:PRE?, :WAV:DATA? (6,144 B block), the frame, and the ring around byte 3072.
- Log: <repo>/tmp/logs/pair_meas_bench.log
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
LOG = ROOT / "tmp" / "logs" / "pair_meas_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCPI = HOST / "vendors/hantek/2d82/scripts/scpi_cdc.py"
TBS = (1e-5, 2e-5, 5e-5, 1e-4, 2e-4, 5e-4, 1e-3, 2e-3, 5e-3, 1e-2)
CALL_S = 40          # scpi_cdc: 3 s reply wait per query x 1.25 plus interpreter start, a few queries
SETTLE_S = 1.5       # relays idle + 2 captures after a timebase / AWG change
RAW_S = 3.0          # one capture (<= 2 x 24 ms record) + ring read 7 ms + 6144 B over FS USB (~6 ms) + margin


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def scpi(*cmds):
    r = subprocess.run([sys.executable, str(SCPI), "--reply-s", "3", *cmds], capture_output=True, text=True, timeout=CALL_S)
    return [m.group(1).strip() for m in re.finditer(r"<< (.*?)  \(", r.stdout + r.stderr)]


def block(cmd, want):
    """Send cmd, return the IEEE 488.2 block payload (None if short)."""
    import serial
    sys.path.insert(0, str(SCPI.parent))
    import scpi_cdc   # port by USB id; ttyACM numbers reorder on a hub cycle
    with serial.Serial(scpi_cdc.scpi_port(), timeout=0.2) as ser:
        ser.reset_input_buffer()
        ser.write(cmd.encode() + b"\n")
        buf, t0 = b"", time.monotonic()
        while time.monotonic() - t0 < RAW_S:
            buf += ser.read(4096)
            i = buf.find(b"#")
            if i >= 0 and len(buf) > i + 2:
                nd = int(chr(buf[i + 1]))
                n = int(buf[i + 2:i + 2 + nd]) if nd else 0
                if len(buf) >= i + 2 + nd + n:
                    return list(buf[i + 2 + nd:i + 2 + nd + n])
    return None


def kill_others():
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


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--tag", choices=("aw2", "v07"), default="aw2")
    ap.add_argument("--n", type=int, default=3)
    ap.add_argument("--raw", action="store_true")
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        kill_others()
        return 0
    scpi(":OUTP ON", ":SOUR:FUNC SIN", ":SOUR:VOLT 1.6", ":CHAN1:SCAL 1")
    for tb in TBS:
        f = 0.25 / tb
        if f > 25000 and a.tag == "v07":
            continue
        scpi(f":SOUR:FREQ {f:g}", f":TIM:SCAL {tb:g}", ":RUN")
        time.sleep(SETTLE_S)
        got = []
        for _ in range(a.n):
            r = scpi(":MEAS:ITEM? FREQ,CHAN1")
            try:
                got.append(float(r[0]))
            except (IndexError, ValueError):
                pass
        err = [100 * (g / f - 1) for g in got if g < 1e30]
        log(f"{a.tag} {tb * 1e6:g} us/div sine {f:g} Hz: FREQ {got}, error % {[round(e, 1) for e in err]}, "
            f"max |err| {max((abs(e) for e in err), default=float('nan')):.1f} %")
    if a.raw:
        scpi(":SOUR:FREQ 250", ":TIM:SCAL 1e-3", ":RUN", ":WAV:SOUR CHAN1")
        time.sleep(SETTLE_S)
        norm = block(":WAV:DATA?", 256)
        log(f"{a.tag} default :WAV:DATA? {len(norm or [])} B (mode {scpi(':WAV:MODE?')})")
        scpi(":WAV:MODE RAW")
        log(f"{a.tag} RAW mode {scpi(':WAV:MODE?')}, points {scpi(':WAV:POIN?')}, preamble {scpi(':WAV:PRE?')}")
        for i in range(a.n):
            t0 = time.monotonic()
            ring = block(":WAV:DATA?", 6144)
            dt = time.monotonic() - t0
            if ring is None:
                log(f"{a.tag} RAW read {i}: short or no block ({scpi('SYST:ERR?')})")
                continue
            log(f"{a.tag} RAW read {i}: {len(ring)} B in {dt:.2f} s, spread {max(ring) - min(ring)} [{min(ring)}..{max(ring)}], "
                f"mean {statistics.mean(ring):.1f}, bytes 3068..3075 {ring[3068:3076]}")
        scpi(":WAV:MODE NORM")
        norm = block(":WAV:DATA?", 256)
        log(f"{a.tag} back to NORM: {len(norm or [])} B, {scpi(':WAV:POIN?')}")
    scpi(":OUTP OFF")
    return 0


if __name__ == "__main__":
    sys.exit(main())
