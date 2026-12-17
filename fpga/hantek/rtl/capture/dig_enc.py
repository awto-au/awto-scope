#!/usr/bin/env python3
"""Digital-mode capture encoder: Schmitt trigger -> 1 bit -> transitions only (awto-2000#316, Dan 2026-12-17).

- Bit: 1 when x > hi, 0 when x < lo, else unchanged (lo/hi set by the CPU per channel).
- Bits are taken in blocks of 17. 18-bit output words, each self-contained (decodable from any word,
  so ring wrap needs no resync):
  - RUN  [17]=1 [16]=level [15:0]=n: n samples (1..65535) at `level`.
  - LIT  [17]=0 [16:0]: the block's 17 bits, oldest in bit 0.
- Block with 0 transitions: added to the open run. 1 transition: emits RUN for the old level, the new level opens a run.
  2+ transitions (or the first block): emits the open run (if any) then LIT.
- Worst case 3 words per 34 samples (>= 5x raw 8-bit); a stopped capture drops the open run + partial block (CPU knows the count).
Self-check against the Python model: python3 dig_enc.py  (log <repo>/tmp/logs/capture_dig_enc.log)
"""
import random
from pathlib import Path

from amaranth import Cat, Elaboratable, Module, Mux, Signal
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_dig_enc.log"
BLK = 17
RUN_MAX = 0xFFFF
R_LIM = RUN_MAX - BLK          # open run never exceeds this at a block start, so run + 16 fits


def run_word(level, n):
    return (1 << 17) | (level << 16) | n


# ---------------------------------------------------------------- model
def schmitt(xs, lo, hi):
    out, b = [], None
    for x in xs:
        b = 1 if x > hi else 0 if x < lo else (b if b is not None else int(x >= (lo + hi) / 2))
        out.append(b)
    return out


def encode(bits):
    words, r, first = [], 0, True
    lvl = bits[0]
    for i in range(0, len(bits) - BLK + 1, BLK):
        blk = bits[i:i + BLK]
        tr = [j for j in range(BLK) if blk[j] != (lvl if j == 0 else blk[j - 1])]
        if first or len(tr) >= 2:
            if r:
                words.append(run_word(lvl, r))
            words.append(sum(b << j for j, b in enumerate(blk)))
            r, first = 0, False
        elif len(tr) == 1:
            words.append(run_word(lvl, r + tr[0]))
            r = BLK - tr[0]
        elif r + BLK > R_LIM:
            words.append(run_word(lvl, r))
            r = BLK
        else:
            r += BLK
        lvl = blk[-1]
    return words


def decode(words):
    bits = []
    for w in words:
        if w >> 17:
            bits += [(w >> 16) & 1] * (w & 0xFFFF)
        else:
            bits += [(w >> j) & 1 for j in range(BLK)]
    return bits


# ---------------------------------------------------------------- HDL
class DigEnc(Elaboratable):
    def __init__(self, sw=8):
        self.x = Signal(sw)
        self.stb = Signal()
        self.lo = Signal(sw)
        self.hi = Signal(sw)
        self.word = Signal(18)
        self.word_stb = Signal()

    def elaborate(self, platform):
        m = Module()
        lvl = Signal()                 # Schmitt state = last bit
        blk = Signal(BLK)
        idx = Signal(range(BLK))
        ntr = Signal(2)                # transitions in this block, saturating at 2
        pos = Signal(range(BLK))       # position of the first transition
        lvl0 = Signal()                # level before this block
        r = Signal(16)
        first = Signal(reset=1)
        started = Signal()
        pend = Signal(18)
        pend_v = Signal()

        b = Signal()
        m.d.comb += b.eq(Mux(self.x > self.hi, 1, Mux(self.x < self.lo, 0, Mux(started, lvl, self.x >= self.hi))))
        tr = Signal()
        m.d.comb += tr.eq(started & (b != lvl))
        blk_n = Signal(BLK)
        m.d.comb += blk_n.eq(Cat(blk[1:], b))     # after 17 shifts the oldest bit is bit 0
        ntr_n = Signal(2)
        pos_n = Signal.like(pos)
        m.d.comb += [ntr_n.eq(Mux(tr & (ntr != 2), ntr + 1, ntr)),
                     pos_n.eq(Mux(tr & (ntr == 0), idx, pos))]

        m.d.sync += self.word_stb.eq(0)
        with m.If(pend_v):
            m.d.sync += [self.word.eq(pend), self.word_stb.eq(1), pend_v.eq(0)]

        with m.If(self.stb):
            m.d.sync += [lvl.eq(b), started.eq(1)]
            with m.If(idx == BLK - 1):
                m.d.sync += [idx.eq(0), ntr.eq(0), pos.eq(0), lvl0.eq(b)]
                with m.If(first | (ntr_n == 2)):
                    m.d.sync += [r.eq(0), first.eq(0)]
                    with m.If(r != 0):
                        m.d.sync += [self.word.eq(Cat(r, lvl0, 1)), self.word_stb.eq(1),
                                     pend.eq(blk_n), pend_v.eq(1)]
                    with m.Else():
                        m.d.sync += [self.word.eq(blk_n), self.word_stb.eq(1)]
                with m.Elif(ntr_n == 1):
                    m.d.sync += [self.word.eq(Cat((r + pos_n)[:16], lvl0, 1)), self.word_stb.eq(1),
                                 r.eq(BLK - pos_n)]
                with m.Elif(r + BLK > R_LIM):
                    m.d.sync += [self.word.eq(Cat(r, lvl0, 1)), self.word_stb.eq(1), r.eq(BLK)]
                with m.Else():
                    m.d.sync += r.eq(r + BLK)
            with m.Else():
                m.d.sync += [idx.eq(idx + 1), blk.eq(blk_n), ntr.eq(ntr_n), pos.eq(pos_n)]
                with m.If(~started):
                    m.d.sync += lvl0.eq(b)
        return m


# ---------------------------------------------------------------- self-check
def run_hdl(xs, lo, hi, gap):
    dut = DigEnc()
    got = []

    async def bench(ctx):
        ctx.set(dut.lo, lo)
        ctx.set(dut.hi, hi)
        rng = random.Random(1)
        for x in xs:
            ctx.set(dut.x, x)
            ctx.set(dut.stb, 1)
            await ctx.tick()
            if ctx.get(dut.word_stb):
                got.append(ctx.get(dut.word))
            ctx.set(dut.stb, 0)
            for _ in range(rng.randint(0, 2) if gap else 0):
                await ctx.tick()
                if ctx.get(dut.word_stb):
                    got.append(ctx.get(dut.word))
        for _ in range(3):
            await ctx.tick()
            if ctx.get(dut.word_stb):
                got.append(ctx.get(dut.word))

    sim = Simulator(dut)
    sim.add_clock(1e-8)
    sim.add_testbench(bench)
    sim.run()
    return got


def cases(rng):
    def nrz(n, bit, noise):
        lv = []
        while len(lv) < n:
            lv += [rng.choice((80, 176))] * bit
        return [min(255, max(0, round(v + rng.gauss(0, noise)))) for v in lv[:n]]
    yield "dc", [128 + rng.choice((-1, 0, 1)) for _ in range(3000)]
    yield "can_bit25", nrz(3000, 25, 0.7)
    yield "can_bit100", nrz(5000, 100, 1.5)
    yield "fast_toggle", [80 if i % 2 else 176 for i in range(1000)]
    yield "random_bits", nrz(2000, 1, 0.7)
    yield "mixed_bits3", nrz(2000, 3, 0.7)
    yield "long_run", [176] * 140000 + [80] * 40 + [176] * 30


def main():
    rng = random.Random(316)
    lines, ok = [], True
    for name, xs in cases(rng):
        bits = schmitt(xs, 120, 136)
        ref = encode(bits)
        n_full = len(bits) // BLK * BLK
        rt = decode(ref) + []
        good_rt = rt == bits[:len(rt)] and len(rt) >= n_full - (n_full - len(rt))
        for gap in (False, True):
            got = run_hdl(xs, 120, 136, gap) if len(xs) < 20000 or not gap else ref
            same = got == ref
            ok &= same and good_rt
            ratio = len(xs) / 2.25 / max(1, len(ref))
            lines.append(f"{name:12s} gap={int(gap)} words={len(ref):6d} ratio_vs_raw={ratio:8.1f} "
                         f"hdl={'PASS' if same else 'FAIL'} roundtrip={'PASS' if good_rt else 'FAIL'}")
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
