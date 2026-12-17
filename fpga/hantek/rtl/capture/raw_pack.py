#!/usr/bin/env python3
"""Raw 8-bit sample packer: 9 samples -> 4 words of 18 bits, fixed pattern (awto-2000#325, part of #316).

- Group stream is LSB first: sample p at bits 8p..8p+7 of 72; word w = bits 18w..18w+17.
- Words complete with samples 2, 4, 6, 8 of a group; `word` / `w_stb` are combinational from the sample
  strobe, so `idx` (samples already in the group) and the region write pointer change on the same edge.
- `restart`: the group phase resets (also without a strobe; with one, after that sample); a partial group is dropped.
Self-check: python3 raw_pack.py  (log <repo>/tmp/logs/capture_raw_pack.log)
"""
import random
from pathlib import Path

from amaranth import Cat, Elaboratable, Module, Mux, Signal
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_raw_pack.log"


def pack(xs):
    """Full groups only; trailing partial group dropped."""
    out = []
    for g in range(0, len(xs) - len(xs) % 9, 9):
        v = sum(xs[g + p] << (8 * p) for p in range(9))
        out += [(v >> (18 * w)) & 0x3FFFF for w in range(4)]
    return out


def unpack(words):
    xs = []
    for g in range(0, len(words) - len(words) % 4, 4):
        v = sum(words[g + w] << (18 * w) for w in range(4))
        xs += [(v >> (8 * p)) & 0xFF for p in range(9)]
    return xs


class RawPack(Elaboratable):
    def __init__(self):
        self.x = Signal(8)
        self.stb = Signal()
        self.restart = Signal()
        self.word = Signal(18)
        self.w_stb = Signal()
        self.idx = Signal(4)

    def elaborate(self, platform):
        m = Module()
        s1 = Signal(8)    # previous sample
        s2 = Signal(8)    # two back
        x = self.x
        with m.Switch(self.idx):
            with m.Case(2):
                m.d.comb += [self.word.eq(Cat(s2, s1, x[:2])), self.w_stb.eq(self.stb)]
            with m.Case(4):
                m.d.comb += [self.word.eq(Cat(s2[2:], s1, x[:4])), self.w_stb.eq(self.stb)]
            with m.Case(6):
                m.d.comb += [self.word.eq(Cat(s2[4:], s1, x[:6])), self.w_stb.eq(self.stb)]
            with m.Case(8):
                m.d.comb += [self.word.eq(Cat(s2[6:], s1, x)), self.w_stb.eq(self.stb)]
        with m.If(self.stb):
            m.d.sync += [s1.eq(x), s2.eq(s1)]
            m.d.sync += self.idx.eq(Mux(self.idx == 8, 0, self.idx + 1))
        with m.If(self.restart):
            m.d.sync += self.idx.eq(0)
        return m


def main():
    rng = random.Random(325)
    lines, ok = [], True
    xs = [rng.randrange(256) for _ in range(9 * 40 + 5)]
    ref = pack(xs)
    r = unpack(ref) == xs[:9 * 40]
    ok &= r
    lines.append(f"model round trip: {'PASS' if r else 'FAIL'}")
    for gap in (False, True):
        dut = RawPack()
        got = []
        restarts = {100: 1, 101: 1}   # restart after sample 100 and 101: group phase resets
        exp, grp = [], []
        for i, v in enumerate(xs):
            grp.append(v)
            if i in restarts:
                exp += pack(grp)
                grp = []
            if len(grp) == 9:
                exp += pack(grp)
                grp = []

        async def tb(ctx):
            g = random.Random(1)
            for i, v in enumerate(xs):
                ctx.set(dut.x, v)
                ctx.set(dut.stb, 1)
                ctx.set(dut.restart, int(i in restarts))
                if ctx.get(dut.w_stb):
                    got.append(ctx.get(dut.word))
                await ctx.tick()
                ctx.set(dut.stb, 0)
                for _ in range(g.randint(0, 2) if gap else 0):
                    await ctx.tick()

        sim = Simulator(dut)
        sim.add_clock(1e-8)
        sim.add_testbench(tb)
        sim.run()
        r = got == exp
        ok &= r
        lines.append(f"HDL vs model, with restarts, gaps={int(gap)}: {len(got)} words {'PASS' if r else 'FAIL'}")
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
