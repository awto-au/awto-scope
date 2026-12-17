#!/usr/bin/env python3
"""Cheap capture-compression options: 6-bit, RLE, dead-band filter + RLE (awto-2000#316, Dan 2026-12-17).

All 18-bit words. Raw baseline = 9 samples per 4 words.
- raw6: 3 samples per word (6 b each), rounded.
- rle: run token = flag + value + run length (8-bit value: run <= 511; 6-bit value: run <= 2047);
  runs shorter than 3 go out as literals (2 x 8 b or 3 x 6 b per word, flag + count).
- digital: Schmitt trigger at mid +/-8 LSB, 1 word per transition; (n edges) = extra edges vs noise-free.\n- deadband h: output holds its value until |x - held| > h, then takes x. Error vs input <= h.
Hardware cost of all of these: compare + counter (+ a subtract for the dead band); no shifters.
Log: <repo>/tmp/logs/rle_ref.log
"""
import argparse
import math
import os
import signal
import subprocess
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from linefit_ref import signals  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "rle_ref.log"


def to6(x):
    """8-bit -> 6-bit code, rounded; returns the 8-bit reconstruction too."""
    c = np.clip(np.rint(x / 4), 0, 63)
    return c, c * 4


def deadband(x, h):
    out = np.empty_like(x)
    held = x[0]
    for i, v in enumerate(x):
        if abs(v - held) > h:
            held = v
        out[i] = held
    return out


def digital(x, lo, hi):
    """Schmitt trigger -> 1 bit; stored as one 18-bit word per transition (17-bit gap, overflow word if longer)."""
    st = int(x[0] > (lo + hi) / 2)
    edges, last, words = [], 0, 1
    for i, v in enumerate(x):
        if (st and v < lo) or (not st and v > hi):
            st ^= 1
            words += 1 + (i - last) // (1 << 17)
            edges.append(i)
            last = i
    return words, edges


def rle_words(codes, bits):
    run_max = (1 << (17 - bits)) - 1
    per_lit = 17 // bits             # literals per word (flag + count bits fit in the spare)
    words, i, lit = 0, 0, 0
    n = len(codes)
    while i < n:
        j = i
        while j < n and codes[j] == codes[i] and j - i < run_max:
            j += 1
        if j - i >= 3:
            words += math.ceil(lit / per_lit) + 1
            lit = 0
        else:
            lit += j - i
        i = j
    return words + math.ceil(lit / per_lit)


def table(n, sigma, hs):
    clean, noisy = signals(n, sigma)
    rng = np.random.default_rng(7)
    for bit in (25, 100, 500):          # CAN-like NRZ: random bits, 4-sample edges, levels 80/176
        lv = np.repeat(rng.integers(0, 2, n // bit + 1) * 96 + 80, bit)[:n].astype(float)
        c = np.convolve(lv, np.ones(4) / 4, mode="same")
        clean[f"can_bit{bit}"] = c
        noisy[f"can_bit{bit}"] = np.clip(np.rint(c + rng.normal(0, sigma, n)), 0, 255)
    raw = math.ceil(n * 4 / 9)
    lines = [f"noise sigma {sigma} LSB, {n} samples; ratio vs raw 8-bit (9 samples / 4 words); "
             "err = max |reconstruction - noise-free signal| in 8-bit LSB",
             "| signal | raw6 | rle8 | " + " | ".join(f"db{h}+rle8 | db{h}+6b+rle" for h in hs) + " | digital |",
             "|---|---|---|" + "---|---|" * len(hs) + "---|"]
    for name, x in noisy.items():
        c = clean[name]

        def err(rec):
            return "-" if np.isnan(c).any() else f"{np.max(np.abs(rec - c)):.1f}"

        c6, r6 = to6(x)
        cells = [f"{raw / math.ceil(n / 3):.2f} ({err(r6)})", f"{raw / rle_words(x, 8):.2f} ({err(x)})"]
        for h in hs:
            d = deadband(x, h)
            cells.append(f"{raw / rle_words(d, 8):.2f} ({err(d)})")
            d6, rd6 = to6(deadband(x, h))
            cells.append(f"{raw / rle_words(d6, 6):.2f} ({err(rd6)})")
        mid = (x.max() + x.min()) / 2
        w, e = digital(x, mid - 8, mid + 8)
        _, ec = digital(c, mid - 8, mid + 8) if not np.isnan(c).any() else (0, e)
        cells.append(f"{raw / w:.1f} ({len(e) - len(ec):+d} edges)")
        lines.append(f"| {name} | " + " | ".join(cells) + " |")
    return lines


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=8192)
    ap.add_argument("--sigma", default="0.7")
    ap.add_argument("--h", default="1,2")
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        pids = [int(p) for p in r.stdout.split() if int(p) != os.getpid()]
        for pid in pids:
            os.kill(pid, signal.SIGTERM)
            print(f"killed PID {pid}")
        if not pids:
            print("no running instances found")
        return 0
    lines = []
    for s in a.sigma.split(","):
        lines += table(a.n, float(s), [int(v) for v in a.h.split(",")]) + [""]
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
