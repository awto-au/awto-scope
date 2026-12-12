#!/usr/bin/env python3
"""Power-of-two decimation of the 2-wide sample stream, before the capture ring.

- `log2` = n: keep 1 of every 2^n samples. n=0: pairs pass through (250 MSa/s).
  n>=1: keep slice A every 2^(n-1) clocks and pack two kept samples per output pair.
- Subsampling only; hres/min-max (SPI-v2 0x1C14 bits) come later.
- Output registered; `out_stb` marks a valid pair.

Amaranth, self-checked.
"""
import os
from amaranth import Elaboratable, Module, Signal
from amaranth.sim import Simulator

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "decimate.log")


class Decimate(Elaboratable):
    MAX_LOG2 = 15

    def __init__(self, sw=8):
        self.sw = sw
        self.a = Signal(sw); self.b = Signal(sw); self.stb = Signal(init=1)
        self.log2 = Signal(4)
        self.out_a = Signal(sw); self.out_b = Signal(sw); self.out_stb = Signal()

    def elaborate(self, platform):
        m = Module()
        cw = self.MAX_LOG2 - 1
        # clocks between kept samples - 1; registered: log2 changes only on a config write
        mask = Signal(cw)
        with m.Switch(self.log2):
            for n in range(1, self.MAX_LOG2 + 1):
                with m.Case(n):
                    m.d.sync += mask.eq((1 << (n - 1)) - 1)
            with m.Default():
                m.d.sync += mask.eq(0)
        # down-counter with a registered "keep this clock" flag: no compare tree feeds the CEs
        cnt = Signal(cw); keep = Signal(); mask0 = Signal(); bypass = Signal()
        half = Signal(); lo = Signal(self.sw)
        m.d.sync += [mask0.eq(mask == 0), bypass.eq(self.log2 == 0)]

        m.d.sync += self.out_stb.eq(0)
        with m.If(bypass):
            m.d.sync += [self.out_a.eq(self.a), self.out_b.eq(self.b),
                         self.out_stb.eq(self.stb), half.eq(0), cnt.eq(0), keep.eq(1)]
        with m.Elif(self.stb):
            with m.If(keep):
                m.d.sync += [cnt.eq(mask), keep.eq(mask0)]
            with m.Else():
                m.d.sync += [cnt.eq(cnt - 1), keep.eq(cnt == 1)]
            with m.If(keep):
                m.d.sync += half.eq(~half)
                with m.If(half):
                    m.d.sync += [self.out_a.eq(lo), self.out_b.eq(self.a), self.out_stb.eq(1)]
                with m.Else():
                    m.d.sync += lo.eq(self.a)
        return m


def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    dut = Decimate()
    res = {}

    async def tb(ctx):
        for n in (0, 1, 2, 4):
            ctx.set(dut.log2, n)
            for _ in range(3):
                await ctx.tick()
            got = []
            for k in range(200):
                ctx.set(dut.a, (2 * k) & 0xFF); ctx.set(dut.b, (2 * k + 1) & 0xFF)
                await ctx.tick()
                if ctx.get(dut.out_stb):
                    got += [ctx.get(dut.out_a), ctx.get(dut.out_b)]
            res[n] = got[2:]          # first pair may hold a sample from before the switch

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()

    out("═"*70); out(" DECIMATE (2-wide, power of two) — self-check"); out("═"*70)
    allok = True
    for n, got in res.items():
        steps = {(got[i + 1] - got[i]) & 0xFF for i in range(len(got) - 1)}
        want = (1 << n) & 0xFF
        rate = (len(got) + 2) / 400
        ok = steps == {want} and abs(rate - 1 / (1 << n)) < 0.02
        allok &= ok
        out(f"  log2={n}: {len(got)} of 400 samples, step {sorted(steps)} (want {want})  "
            f"{'PASS' if ok else 'FAIL'}")
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
