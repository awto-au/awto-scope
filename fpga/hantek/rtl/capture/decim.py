#!/usr/bin/env python3
"""Per-channel decimator for the capture pipeline (awto-2000#316, blocks from #189).

- One window = `n_m1` + 1 input samples (registers set by the CPU from the timebase).
- Modes: SAMPLE = first sample of the window; MINMAX = min and max, in the order they occurred
  (2 outputs per window, so glitches survive); AVG = sum >> `shift`; HIRES = sum >> (`shift` - `shift`/2),
  keeping the gained bits (output up to 8 + MAX_SHIFT/2 bits).
- AVG / HIRES need a window of 2^`shift` samples: the CPU sets n_m1 = 2^shift - 1.
- n_m1 = 0: every sample passes (MINMAX then emits one sample, not two).
- Output: `out_stb` one clock per result, `out` 16 bits, LSB-aligned.

Amaranth, self-checked against a Python model: python3 decim.py  (log <repo>/tmp/logs/capture_decim.log)
"""
import random
from pathlib import Path

from amaranth import Elaboratable, Module, Signal, Mux
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_decim.log"
SAMPLE, MINMAX, AVG, HIRES = range(4)


class Decim(Elaboratable):
    MAX_SHIFT = 16   # window up to 65536 samples for AVG / HIRES
    CNT_W = 24       # SAMPLE / MINMAX window up to 2^24

    def __init__(self, sw=8):
        self.sw = sw
        self.x = Signal(sw)
        self.stb = Signal()
        self.mode = Signal(2)
        self.n_m1 = Signal(self.CNT_W)
        self.shift = Signal(range(self.MAX_SHIFT + 1))
        self.out = Signal(16)
        self.out_stb = Signal()

    def elaborate(self, platform):
        m = Module()
        sw = self.sw
        cnt = Signal(self.CNT_W)
        self.win_left = cnt         # trigger phase source: raw index in window = 0 if win_left == 0 else n_m1 - win_left + 1
        acc = Signal(sw + self.MAX_SHIFT)
        first = Signal(sw)
        mn = Signal(sw); mx = Signal(sw)
        mx_last = Signal()          # the max was seen after the min: emit min first
        second = Signal(sw)         # MINMAX: the later of min/max, sent the clock after
        pend = Signal()
        start = Signal()            # this sample opens a window
        m.d.comb += start.eq(cnt == 0)

        # window-end values including the current sample
        acc_n = Signal.like(acc); mn_n = Signal(sw); mx_n = Signal(sw); mxl_n = Signal()
        m.d.comb += [
            acc_n.eq(Mux(start, self.x, acc + self.x)),
            mn_n.eq(Mux(start | (self.x < mn), self.x, mn)),
            mx_n.eq(Mux(start | (self.x > mx), self.x, mx)),
            mxl_n.eq(Mux(start, 0, Mux(self.x > mx, 1, Mux(self.x < mn, 0, mx_last)))),
        ]
        end = Signal()
        hs = Signal(range(self.MAX_SHIFT + 1))   # HIRES shift: keeps shift/2 gained bits
        m.d.comb += [end.eq(Mux(start, self.n_m1 == 0, cnt == 1)), hs.eq(self.shift - (self.shift >> 1))]

        m.d.sync += [self.out_stb.eq(0), pend.eq(0)]
        with m.If(pend):
            m.d.sync += [self.out.eq(second), self.out_stb.eq(1)]
        with m.If(self.stb):
            m.d.sync += [acc.eq(acc_n), mn.eq(mn_n), mx.eq(mx_n), mx_last.eq(mxl_n),
                         cnt.eq(Mux(start, self.n_m1, cnt - 1))]
            with m.If(start):
                m.d.sync += first.eq(self.x)
            with m.If(end):
                m.d.sync += self.out_stb.eq(1)
                with m.Switch(self.mode):
                    with m.Case(SAMPLE):
                        m.d.sync += self.out.eq(Mux(start, self.x, first))
                    with m.Case(MINMAX):
                        with m.If(start):          # one-sample window
                            m.d.sync += self.out.eq(self.x)
                        with m.Else():
                            m.d.sync += [self.out.eq(Mux(mxl_n, mn_n, mx_n)),
                                         second.eq(Mux(mxl_n, mx_n, mn_n)), pend.eq(1)]
                    with m.Case(AVG):
                        m.d.sync += self.out.eq(acc_n >> self.shift)
                    with m.Case(HIRES):
                        m.d.sync += self.out.eq(acc_n >> hs)
        return m


def model(xs, mode, n, shift):
    out = []
    for w in range(0, len(xs) - len(xs) % n, n):
        win = xs[w:w + n]
        if mode == SAMPLE:
            out.append(win[0])
        elif mode == MINMAX:
            if n == 1:
                out.append(win[0]); continue
            lo, hi = min(win), max(win)
            # order of occurrence: last update of max vs min decides (matches hardware ties)
            mxl = 0; cur_lo = cur_hi = win[0]
            for v in win[1:]:
                if v > cur_hi:
                    cur_hi = v; mxl = 1
                elif v < cur_lo:
                    cur_lo = v; mxl = 0
            out += [lo, hi] if mxl else [hi, lo]
        elif mode == AVG:
            out.append(sum(win) >> shift)
        else:
            out.append(sum(win) >> (shift - shift // 2))
    return out


def simulate():
    lines = []

    def log(s):
        print(s); lines.append(s)

    dut = Decim()
    rng = random.Random(7)
    cases = [(SAMPLE, 1, 0), (SAMPLE, 5, 0), (SAMPLE, 64, 0), (MINMAX, 1, 0), (MINMAX, 2, 0), (MINMAX, 7, 0),
             (MINMAX, 100, 0), (AVG, 1, 0), (AVG, 4, 2), (AVG, 256, 8), (HIRES, 4, 2), (HIRES, 16, 4), (HIRES, 256, 8)]
    results = []

    async def tb(ctx):
        for mode, n, shift in cases:
            ctx.set(dut.mode, mode); ctx.set(dut.n_m1, n - 1); ctx.set(dut.shift, shift); ctx.set(dut.stb, 0)
            for _ in range(4):
                await ctx.tick()
            # whole windows per case, so each case starts on a window boundary
            xs = [rng.randrange(256) for _ in range(n * 12)]
            got = []
            # gaps between strobes: 0 or 2 idle clocks, so MINMAX's second output always fits
            for i, v in enumerate(xs):
                ctx.set(dut.x, v); ctx.set(dut.stb, 1)
                await ctx.tick()
                if ctx.get(dut.out_stb):
                    got.append(ctx.get(dut.out))
                ctx.set(dut.stb, 0)
                for _ in range(rng.choice((0, 2))):
                    await ctx.tick()
                    if ctx.get(dut.out_stb):
                        got.append(ctx.get(dut.out))
            for _ in range(3):
                await ctx.tick()
                if ctx.get(dut.out_stb):
                    got.append(ctx.get(dut.out))
            results.append(((mode, n, shift), xs, got))

    sim = Simulator(dut); sim.add_clock(8e-9); sim.add_testbench(tb); sim.run()
    allok = True
    names = ["SAMPLE", "MINMAX", "AVG", "HIRES"]
    for (mode, n, shift), xs, got in results:
        want = model(xs, mode, n, shift)
        ok = got == want
        allok &= ok
        log(f"{names[mode]:6} n={n:<4} shift={shift}: {len(got)} outputs  {'PASS' if ok else 'FAIL'}")
        if not ok:
            log(f"  want {want[:12]}\n  got  {got[:12]}")
    log(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
