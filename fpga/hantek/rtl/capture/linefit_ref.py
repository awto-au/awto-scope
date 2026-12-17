#!/usr/bin/env python3
"""Lossy line-fit encoder: reference model (awto-2000#316, Dan 2026-12-17).

Where the signal is a line under noise, store one segment between two points (deliberately lossy:
keep what an experienced user reads from the trace).
- Corridor (swinging door): from the anchor, the set of slopes that keep every sample within
  +/- `tol` of the line. A sample that empties the set closes the segment.
- Centre-line anchors: a segment ends at the middle of the final corridor at its last sample,
  and the next segment starts there, so the polyline runs through the middle of the noise
  instead of through noisy samples.
- Escape: a segment shorter than `min_len` samples is not a line; such runs are stored raw.
- Output tokens: ("V", dt, y) vertex at dt samples after the previous vertex, y in 1/2 LSB;
  ("R", [samples]) raw run.
- Cost model (18-bit words): vertex = 1 word (flag, dt 9 b, y 8 b + half-LSB bit); raw run = 1 header
  word + ceil(n/2) words (2 samples per word).

Compares tolerances on the test signals: ratio vs raw (8 b/sample) and error vs the noise-free
signal (what the user should see) and vs the noisy input.
Log: <repo>/tmp/logs/linefit_ref.log
"""
import argparse
import math
import os
import signal
import subprocess
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "linefit_ref.log"
DT_MAX = 511


def fit(x, tol, min_len=4):
    n = len(x)
    toks = []
    ax, ay = 0, float(x[0])          # anchor (time, value on the fitted line)
    toks.append(("V", 0, ay))
    raw = []
    i = 1
    while i < n:
        lo, hi = -math.inf, math.inf
        j = i
        while j < n and j - ax <= DT_MAX:
            dt = j - ax
            nlo = max(lo, (x[j] - tol - ay) / dt)
            nhi = min(hi, (x[j] + tol - ay) / dt)
            if nlo > nhi:
                break
            lo, hi = nlo, nhi
            j += 1
        seg_len = j - i               # samples covered by this segment
        if seg_len >= min_len:
            if raw:
                toks.append(("R", raw)); raw = []
                toks.append(("V", 0, ay))   # restart the polyline after a raw run
            s = (lo + hi) / 2
            end = j - 1
            ey = ay + s * (end - ax)
            ey = round(ey * 2) / 2          # vertex y in 1/2 LSB
            toks.append(("V", end - ax, ey))
            ax, ay = end, ey
            i = end + 1
        else:
            raw.append(int(x[i]))
            ax, ay = i, float(x[i])
            i += 1
    if raw:
        toks.append(("R", raw))
    return toks


def reconstruct(toks, n):
    out = np.zeros(n)
    t, y, pending = 0, None, False
    for tok in toks:
        if tok[0] == "R":
            for v in tok[1]:
                t += 1
                out[t] = v
            y = None
            continue
        _, dt, vy = tok
        if y is None:                       # polyline (re)start at the current position
            if dt == 0:
                out[t] = vy
                y = vy
                continue
        for k in range(1, dt + 1):
            out[t + k] = y + (vy - y) * k / dt
        t += dt
        y = vy
    return out


def words(toks):
    w = 0
    for tok in toks:
        w += 1 + (len(tok[1]) + 1) // 2 if tok[0] == "R" else 1
    return w


def signals(n, sigma=0.7, seed=1):
    rng = np.random.default_rng(seed)
    t = np.arange(n)
    clean = {"dc": np.full(n, 128.0)}
    for f in (1 / 1000, 1 / 100, 1 / 20):
        clean[f"sine_f{f:.3g}"] = 128 + 100 * np.sin(2 * np.pi * f * t)
    clean["square_p200"] = np.where((t // 100) % 2, 200.0, 50.0)
    clean["pwm_p100_d10"] = np.where(t % 100 < 10, 200.0, 50.0)
    clean["ramp_saw_p500"] = 20 + 200 * ((t % 500) / 500)
    clean["triangle_p400"] = 128 + 100 * (4 * np.abs((t % 400) / 400 - 0.5) - 1)
    noisy = {k: np.clip(np.rint(v + rng.normal(0, sigma, n)), 0, 255) for k, v in clean.items()}
    clean["noise_uniform"] = np.full(n, np.nan)
    noisy["noise_uniform"] = rng.integers(0, 256, n).astype(float)
    return clean, noisy


def table(n, tols, sigma):
    clean, noisy = signals(n, sigma)
    lines = [f"noise sigma {sigma} LSB, {n} samples; ratio = raw words (9 samples / 4 words) / fit words",
             "| signal | tol | vertices | raw runs | ratio | max err vs clean | rms vs clean | max err vs input |",
             "|---|---|---|---|---|---|---|---|"]
    raw_words = math.ceil(n / 9 * 4)
    for name in noisy:
        for tol in tols:
            toks = fit(noisy[name], tol)
            rec = reconstruct(toks, n)
            nv = sum(1 for t in toks if t[0] == "V")
            nr = sum(len(t[1]) for t in toks if t[0] == "R")
            ratio = raw_words / words(toks)
            ei = np.max(np.abs(rec - noisy[name]))
            if np.isnan(clean[name]).any():
                ec = er = float("nan")
            else:
                d = np.abs(rec - clean[name]); ec, er = d.max(), math.sqrt((d ** 2).mean())
            lines.append(f"| {name} | {tol} | {nv} | {nr} | {ratio:.1f} | {ec:.2f} | {er:.2f} | {ei:.2f} |")
    return lines


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=8192)
    ap.add_argument("--tol", default="1,2,3")
    ap.add_argument("--sigma", type=float, default=0.7)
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
    lines = table(a.n, [float(v) for v in a.tol.split(",")], a.sigma)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
