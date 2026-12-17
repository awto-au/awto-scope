#!/usr/bin/env python3
"""Rice block codec: reference model for the capture pipeline (awto-2000#316).

Format v0, one block = K samples, bit-packed MSB first, blocks back to back:
- header 14 b: mode (2) | order (1) | k (3) | first sample raw (8)
  - mode 0 RAW: K-1 more samples, 8 b each.
  - mode 1 RICE: K-1 codes; mode 2 = curve-fit (reserved); mode 3 reserved.
- RICE code per sample: residual e = (x - pred) mod 256 as signed 8 b, zigzag u (0..255).
  - q = u >> k. q < QMAX: q ones, a zero, k LSBs of u. q >= QMAX: QMAX ones, then x raw (8 b).
  - pred: order 0 -> x[n-1]; order 1 -> 2x[n-1] - x[n-2] (x[n-1] for the second sample).
- Block lengths are kept out of band (FPGA block index), so no length field here.

Strategies (how the encoder picks mode/order/k), compared by `--table`:
- 2pass_exact: buffer the block, exact cost of every (order, k), RAW if cheaper.
- 2pass_est: buffer the block, k from the residual sum, RAW when the sum bound reaches raw cost.
- 1pass: no buffer; order and k from the previous block's sums; k = 8 selects RAW.

Log: <repo>/tmp/logs/rice_ref.log
"""
import argparse
import os
import signal
import subprocess
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "rice_ref.log"
HDR_BITS = 14
RAW, RICE = 0, 1


class BitWriter:
    def __init__(self):
        self.bits = []

    def put(self, v, n):
        self.bits.extend((v >> (n - 1 - i)) & 1 for i in range(n))


class BitReader:
    def __init__(self, bits):
        self.bits, self.pos = bits, 0

    def get(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | self.bits[self.pos]
            self.pos += 1
        return v


def zigzag(e):
    e = ((e + 128) & 0xFF) - 128
    return (e << 1) if e >= 0 else ((-e << 1) - 1)


def unzigzag(u):
    return (u >> 1) if not u & 1 else -((u + 1) >> 1)


def pred(order, x, n):
    if order == 0 or n < 2:
        return x[n - 1]
    return 2 * x[n - 1] - x[n - 2]


def residuals(blk, order):
    return [zigzag(blk[n] - pred(order, blk, n)) for n in range(1, len(blk))]


def rice_bits(us, k, qmax):
    return sum((u >> k) + 1 + k if (u >> k) < qmax else qmax + 8 for u in us)


def raw_bits(k_samples):
    return HDR_BITS + 8 * (k_samples - 1)


def emit(w, blk, mode, order, k, qmax):
    w.put(mode, 2); w.put(order, 1); w.put(k, 3); w.put(blk[0], 8)
    if mode == RAW:
        for x in blk[1:]:
            w.put(x, 8)
        return
    for n in range(1, len(blk)):
        u = zigzag(blk[n] - pred(order, blk, n))
        q = u >> k
        if q < qmax:
            w.put((1 << (q + 1)) - 2, q + 1)   # q ones, then a zero
            w.put(u & ((1 << k) - 1), k)
        else:
            w.put((1 << qmax) - 1, qmax)
            w.put(blk[n], 8)


def k_from_sum(s, n):
    """Largest k with 2^k <= mean u: one comparator chain in hardware."""
    k = 0
    while k < 7 and (n << (k + 1)) <= s:
        k += 1
    return k


def encode(x, K, qmax, strategy):
    """x: uint8 samples (len multiple of K). Returns (bits, per-block bit counts, per-block choices)."""
    w = BitWriter()
    sizes, choices = [], []
    prev = (0, 0, 7)   # 1pass state: (order, k, raw?) from the previous block
    for b in range(0, len(x), K):
        blk = [int(v) for v in x[b:b + K]]
        r0, r1 = residuals(blk, 0), residuals(blk, 1)
        start = len(w.bits)
        if strategy == "2pass_exact":
            best = (raw_bits(K), RAW, 0, 0)
            for order, us in ((0, r0), (1, r1)):
                for k in range(8):
                    c = HDR_BITS + rice_bits(us, k, qmax)
                    if c < best[0]:
                        best = (c, RICE, order, k)
            _, mode, order, k = best
        elif strategy == "2pass_est":
            s0, s1 = sum(r0), sum(r1)
            order, s = (0, s0) if s0 <= s1 else (1, s1)
            k = k_from_sum(s, K - 1)
            bound = HDR_BITS + (K - 1) * (1 + k) + (s >> k)   # sum(u >> k) <= sum(u) >> k ... +K-1 rounding
            mode = RICE if bound + (K - 1) < raw_bits(K) else RAW
        else:   # 1pass
            order, k, raw = prev
            mode = RAW if raw else RICE
            s0, s1 = sum(r0), sum(r1)   # hardware accumulates these while emitting
            no, ns = (0, s0) if s0 <= s1 else (1, s1)
            nk = k_from_sum(ns, K - 1)
            prev = (no, nk, (K - 1) * (1 + nk) + (ns >> nk) >= 8 * (K - 1))
        emit(w, blk, mode, order, k, qmax)
        sizes.append(len(w.bits) - start)
        choices.append((mode, order, k))
    return w.bits, sizes, choices


def decode(bits, n_samples, K, qmax):
    r = BitReader(bits)
    out = []
    while len(out) < n_samples:
        mode, order, k, first = r.get(2), r.get(1), r.get(3), r.get(8)
        blk = [first]
        for n in range(1, K):
            if mode == RAW:
                blk.append(r.get(8))
                continue
            q = 0
            while q < qmax and r.get(1):
                q += 1
            if q == qmax:
                blk.append(r.get(8))
                continue
            u = (q << k) | r.get(k)
            blk.append((pred(order, blk, n) + unzigzag(u)) & 0xFF)
        out.extend(blk)
    return out


def signals(n, seed=1):
    rng = np.random.default_rng(seed)
    t = np.arange(n)
    noise = rng.normal(0, 0.7, n)

    def q8(v):
        return np.clip(np.rint(v), 0, 255).astype(np.uint8)

    sig = {"dc_noise": q8(128 + noise)}
    for f in (1 / 1000, 1 / 100, 1 / 20, 1 / 5, 0.45):
        sig[f"sine_f{f:.3g}"] = q8(128 + 100 * np.sin(2 * np.pi * f * t) + noise)
    sig["square_p200"] = q8(np.where((t // 100) % 2, 200, 50) + noise)
    sig["pwm_p100_d10"] = q8(np.where(t % 100 < 10, 200, 50) + noise)
    sig["noise_uniform"] = rng.integers(0, 256, n).astype(np.uint8)
    half = n // 2
    sig["sine_then_noise"] = np.concatenate([sig["sine_f0.01"][:half], sig["noise_uniform"][half:]])
    return sig


def table(K_list, qmax_list, strategies, n):
    sig = signals(n)
    lines = []
    ok_all = True
    for K in K_list:
        for qmax in qmax_list:
            lines.append(f"## K={K} QMAX={qmax}  (bits/sample; raw = 8.00; worst block = max block bits / raw block bits)")
            lines.append("| signal | " + " | ".join(strategies) + " |")
            lines.append("|---|" + "---|" * len(strategies))
            worst = {s: 0.0 for s in strategies}
            for name, x in sig.items():
                x = x[: len(x) - len(x) % K]
                cells = []
                for s in strategies:
                    bits, sizes, _ = encode(x, K, qmax, s)
                    ok = decode(bits, len(x), K, qmax) == [int(v) for v in x]
                    ok_all &= ok
                    worst[s] = max(worst[s], max(sizes) / raw_bits(K))
                    cells.append(f"{len(bits) / len(x):.2f}" + ("" if ok else " ROUNDTRIP-FAIL"))
                lines.append(f"| {name} | " + " | ".join(cells) + " |")
            lines.append("| **worst block vs raw** | " + " | ".join(f"{worst[s]:.3f}" for s in strategies) + " |")
            lines.append("")
    lines.append(f"round trip: {'PASS' if ok_all else 'FAIL'} (all signals, strategies, K, QMAX)")
    return lines, ok_all


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--K", default="64,256")
    ap.add_argument("--qmax", default="2,4,8")
    ap.add_argument("--n", type=int, default=8192)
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
    lines, ok = table([int(v) for v in a.K.split(",")], [int(v) for v in a.qmax.split(",")],
                      ["2pass_exact", "2pass_est", "1pass"], a.n)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
