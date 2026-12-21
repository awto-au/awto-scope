#!/usr/bin/env python3
"""Bench: pre-trigger fill register (image version >= 6): trigger position and digital time-to-first-frame (awto-2000#327).

  prefill_bench.py [--n 3]   aw2 image (version 6) loaded (`fpga load sram --yes`), AWG on CH1 -> probe
- AWG square 1 kHz at 1 ms/div, 10 kHz at 100 us/div, 100 Hz at 10 ms/div: raw frame, rising edge nearest the centre (frame byte 128 expected), time per frame.
- `fpga dig on`: seconds from the switch until the first digital frame (two levels + mid code), its known columns and edge position; `fpga dig off`.
Shell/SCPI go through uart_seq.py / scpi_cdc.py / wav_dump.py of the awto-2000 checkout (ring_bench.py helpers).
Log: <repo>/tmp/logs/prefill_bench.log
"""
import argparse
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ring_bench as rb  # noqa: E402

LOG = rb.ROOT / "tmp" / "logs" / "prefill_bench.log"
TBS = ((1e-3, 1000.0), (1e-4, 10000.0), (1e-2, 100.0))   # s/div, square Hz
FIRST_FRAME_S = 8.0   # image version 5 fill at 100 Hz: 3072 words of 4 per half period = 3.8 s; x2 for the poll loop and frame fetches


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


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


def known(c):
    return sum(abs(x - rb.MID) > rb.KNOWN for x in c)


def is_digital(c):
    """Digital frames hold only the two levels (trigger level +- 8) and the mid code; raw frames are not."""
    return len(c) == 256 and len(set(c)) <= 4


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=3)
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        kill_others()
        return 0
    rb.scpi(":OUTP ON", ":CHAN1:SCAL 1")
    for tb, f_sq in TBS:
        us = f"{tb * 1e6:g} us/div"
        rb.scpi(":SOUR:FUNC SQU", f":SOUR:FREQ {f_sq}", ":SOUR:VOLT 1.6", f":TIM:SCAL {tb:g}", ":RUN")
        time.sleep(rb.SETTLE_S)
        for i in range(a.n):
            t0 = time.monotonic()
            c = rb.frame_codes()
            log(f"raw {us} square {f_sq:g} Hz frame {i}: {time.monotonic() - t0:.2f} s, spread {rb.spread(c)[0]}, {rb.edge_report(c, True)}")
        rb.shell("fpga dig on")
        t0 = time.monotonic()
        while True:
            c = rb.frame_codes()
            k, dt = known(c), time.monotonic() - t0
            if is_digital(c) or dt > FIRST_FRAME_S:
                break
        log(f"digital {us} square {f_sq:g} Hz: first digital frame after {dt:.2f} s "
            f"(known {k} / {len(c)}, {rb.edge_report(c, True)})")
        for i in range(a.n):
            c = rb.frame_codes()
            log(f"digital {us} square {f_sq:g} Hz frame {i}: known {known(c)} / {len(c)}, {rb.edge_report(c, True)}")
        rb.shell("fpga dig off")
    rb.scpi(":OUTP OFF")
    return 0


if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    sys.exit(main())
