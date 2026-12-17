#!/usr/bin/env python3
"""Shared timebase + per-channel reciprocal frequency counter on the comparator output (awto-2000#325, #316).

- Timebase: free-running TS_W-bit counter in the capture clock; segment timestamps and this counter use it.
- FreqGate (shared): `start` waits for the rising edge of timebase bit `g`, opens, closes on the next one:
  exactly 2^(g+1) clocks, aligned to the timebase. `done` stays up until the next `start`.
- FreqCnt (per channel): 2-FF sync of the comparator pin; while the gate is open it counts rising edges `n`
  (saturating, `ovf`) and latches the timebase (low 32 b) at the first (`t_first`) and last (`t_last`) edge.
- CPU: f = (n - 1) / (t_last - t_first) * f_clk, valid for n >= 2 and a gate under 2^32 clocks.
  Error is one clock on (t_last - t_first), independent of the signal frequency.
Self-check: python3 freqcnt.py  (log <repo>/tmp/logs/capture_freqcnt.log)
"""
import random
from pathlib import Path

from amaranth import Elaboratable, Module, Signal
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_freqcnt.log"
TS_W = 40
N_W = 24
T_W = 32


class Timebase(Elaboratable):
    def __init__(self, width=TS_W):
        self.ts = Signal(width)

    def elaborate(self, platform):
        m = Module()
        m.d.sync += self.ts.eq(self.ts + 1)
        return m


class FreqGate(Elaboratable):
    def __init__(self):
        self.ts = Signal(T_W)
        self.g = Signal(5)
        self.start = Signal()
        self.open = Signal()
        self.done = Signal()

    def elaborate(self, platform):
        m = Module()
        bit = Signal()
        prev = Signal()
        wait = Signal()
        m.d.comb += bit.eq(self.ts.bit_select(self.g, 1))
        m.d.sync += prev.eq(bit)
        rise = bit & ~prev
        with m.If(self.start):
            m.d.sync += [wait.eq(1), self.open.eq(0), self.done.eq(0)]
        with m.Elif(rise & wait):
            m.d.sync += [wait.eq(0), self.open.eq(1)]
        with m.Elif(rise & self.open):
            m.d.sync += [self.open.eq(0), self.done.eq(1)]
        return m


class FreqCnt(Elaboratable):
    def __init__(self):
        self.pin = Signal()
        self.ts = Signal(T_W)
        self.gate_open = Signal()
        self.start = Signal()          # clears the result; pulse with FreqGate.start
        self.n = Signal(N_W)
        self.ovf = Signal()
        self.t_first = Signal(T_W)
        self.t_last = Signal(T_W)

    def elaborate(self, platform):
        m = Module()
        s1, s2, prev = Signal(), Signal(), Signal()
        m.d.sync += [s1.eq(self.pin), s2.eq(s1), prev.eq(s2)]
        rise = s2 & ~prev
        with m.If(self.start):
            m.d.sync += [self.n.eq(0), self.ovf.eq(0)]
        with m.Elif(rise & self.gate_open):
            m.d.sync += self.t_last.eq(self.ts)
            with m.If(self.n == 0):
                m.d.sync += self.t_first.eq(self.ts)
            with m.If(self.n == (1 << N_W) - 1):
                m.d.sync += self.ovf.eq(1)
            with m.Else():
                m.d.sync += self.n.eq(self.n + 1)
        return m


class Top(Elaboratable):
    def __init__(self, nch=2):
        self.nch = nch
        self.pin = [Signal(name=f"pin{i}") for i in range(nch)]
        self.g = Signal(5)
        self.start = Signal()
        self.tb = Timebase()
        self.gate = FreqGate()
        self.ch = [FreqCnt() for _ in range(nch)]

    def elaborate(self, platform):
        m = Module()
        m.submodules.tb = self.tb
        m.submodules.gate = self.gate
        m.d.comb += [self.gate.ts.eq(self.tb.ts[:T_W]), self.gate.g.eq(self.g), self.gate.start.eq(self.start)]
        for i, c in enumerate(self.ch):
            m.submodules[f"fc{i}"] = c
            m.d.comb += [c.pin.eq(self.pin[i]), c.ts.eq(self.tb.ts[:T_W]), c.gate_open.eq(self.gate.open),
                         c.start.eq(self.start)]
        return m


def edges(ratio, nclk, phase0=0.0):
    """Clock indices where a ratio = f_in / f_clk square wave (50 %) is first high; plus its per-clock level."""
    lv = [int(((k * ratio + phase0) % 1.0) < 0.5) for k in range(nclk)]
    return lv, [k for k in range(1, nclk) if lv[k] and not lv[k - 1]]


def measure(ratio, g, nclk, phase0=0.0):
    dut = Top(1)
    lv, ed = edges(ratio, nclk, phase0)
    res = {}
    opened = []

    async def tb(ctx):
        ctx.set(dut.g, g)
        ctx.set(dut.start, 1)
        await ctx.tick()
        ctx.set(dut.start, 0)
        for k in range(nclk):
            ctx.set(dut.pin[0], lv[k])
            await ctx.tick()
            opened.append(ctx.get(dut.gate.open))
        res["n"] = ctx.get(dut.ch[0].n)
        res["tf"] = ctx.get(dut.ch[0].t_first)
        res["tl"] = ctx.get(dut.ch[0].t_last)
        res["done"] = ctx.get(dut.gate.done)

    sim = Simulator(dut)
    sim.add_clock(1e-8)
    sim.add_testbench(tb)
    sim.run()
    return res, ed, opened


def main():
    lines, ok = [], True
    lines.append("| f_in / f_clk | g | gate clocks | n | t_last - t_first | f_est / f_clk | rel err | exact n,dt |")
    lines.append("|---|---|---|---|---|---|---|---|")
    for ratio, g in ((0.4999, 9), (0.31337, 10), (0.1, 10), (0.0123, 11), (0.002, 11), (0.000731, 12)):
        gate = 1 << (g + 1)
        res, ed, opened = measure(ratio, g, 4 * gate)
        # the gate is open for exactly 2^(g+1) clocks
        nopen = sum(opened)
        # sync + edge detect: an edge at clock e is counted at clock e + 2 (constant offset, cancels in dt)
        idx = [k for k, o in enumerate(opened) if o]
        a, b = idx[0] + 1, idx[-1] + 1        # opened[] is read after the edge: the logic sees it one clock later
        inside = [e for e in ed if a <= e + 2 <= b]
        exp_n = len(inside)
        exp_dt = inside[-1] - inside[0] if exp_n > 1 else 0
        dt = (res["tl"] - res["tf"]) & 0xFFFFFFFF
        exact = res["n"] == exp_n and dt == exp_dt
        r = exact and nopen == gate and res["done"] == 1
        ok &= r
        f_est = (res["n"] - 1) / dt if dt else 0
        err = abs(f_est - ratio) / ratio
        ok &= err < 2.0 / max(dt, 1) + 1e-12
        lines.append(f"| {ratio} | {g} | {gate} | {res['n']} | {dt} | {f_est:.6f} | {err:.1e} | "
                     f"{'PASS' if r else 'FAIL gate=' + str(nopen) + ' exp_n=' + str(exp_n) + ' exp_dt=' + str(exp_dt)} |")
    # no edges / one edge: n < 2 flags no result
    res, ed, _ = measure(0.00001, 8, 2048)
    r = res["n"] <= 1
    ok &= r
    lines.append(f"slow input (<2 edges in gate): n={res['n']} {'PASS' if r else 'FAIL'}")
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
