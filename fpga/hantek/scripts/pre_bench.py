#!/usr/bin/env python3
"""Bench: pre-trigger samples of a capture armed right after a signal change are new, not stale (awto-2000#327 item 1).

  pre_bench.py [--n N]   aw2 image version >= 6 loaded, AWG wired to CH1

- Sine 250 Hz fills the ring; then AWG = DC +1 V (:SOUR:VOLT 0) and `:WAV:MODE RAW` reads the next capture's 6144 B ring.
- Ring order is oldest first: trigger byte at 6144 - 3070 - 2, pre region = the `pre` bytes before it (128 at k = 1).
- Pass: pre region is flat at the DC code (spread <= 12 codes: MINMAX pairs at 1 ms/div); older bytes show the sine remnant.
- Log: <repo>/tmp/logs/pre_bench.log
"""
import argparse
import statistics
import sys
import time

import pair_meas_bench as pm

pm.LOG = pm.LOG.with_name("pre_bench.log")
DEPTH, POST, PRE = 6144, 3070, 128
FLAT = 12


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=4)
    a = ap.parse_args()
    pm.scpi(":CHAN1:SCAL 1", ":TIM:SCAL 1e-3", ":SOUR:FUNC SIN", ":SOUR:FREQ 250", ":SOUR:VOLT 1.6", ":SOUR:VOLT:OFFS 0",
            ":OUTP ON", ":RUN", ":WAV:SOUR CHAN1")
    time.sleep(pm.SETTLE_S)
    pm.scpi(":WAV:MODE RAW")
    t0 = DEPTH - POST - 2
    for i in range(a.n):
        ring = pm.block(":SOUR:VOLT 0\n:SOUR:VOLT:OFFS 1\n:WAV:DATA?", DEPTH)   # one write: the next capture sees DC
        if not ring or len(ring) != DEPTH:
            pm.log(f"change {i}: short ring {len(ring or [])} B")
            continue
        pre, old = ring[t0 - PRE:t0], ring[:t0 - 4 * PRE]
        sp = lambda x: max(x) - min(x)
        pm.log(f"change {i}: pre region [{t0 - PRE}..{t0}) mean {statistics.mean(pre):.1f} spread {sp(pre)} "
               f"{'PASS' if sp(pre) <= FLAT else 'FAIL'}; older bytes [0..{t0 - 4 * PRE}) mean {statistics.mean(old):.1f} spread {sp(old)}")
        pm.scpi(":SOUR:VOLT:OFFS 0", ":SOUR:VOLT 1.6")
        time.sleep(pm.SETTLE_S)
    pm.scpi(":WAV:MODE NORM", ":OUTP OFF")
    return 0


if __name__ == "__main__":
    sys.exit(main())
