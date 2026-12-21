#!/usr/bin/env python3
"""Per-block self-checks for Test & Diag against td_models: RawCapture, SamplePlayer.

  python3 fpga/hantek/rtl/testdiag/td_sim_blocks.py [--only capture,awg]
Exit 0 = all PASS. Log: <repo>/tmp/logs/td_sim_blocks.log
"""
import argparse
import os
import random
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, ClockDomain
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import td_models as M  # noqa: E402
from td_blocks import RawCapture, SamplePlayer  # noqa: E402

LOG = Path(__file__).resolve().parents[4] / "tmp" / "logs" / "td_sim_blocks.log"
results = []


def report(name, ok, info=""):
    line = f"{'PASS' if ok else 'FAIL'}  {name} {info}"
    print(line)
    results.append((name, ok, line))
    return ok


def run(dut, tb, domains=(("sync", 8e-9), ("bus", 16e-9))):
    s = Simulator(dut)
    for d, p in domains:
        s.add_clock(p, phase=p / 2, domain=d)
    s.add_testbench(tb)
    s.run()


class Wrap(Elaboratable):
    def __init__(self, inner):
        self.inner = inner

    def elaborate(self, platform):
        m = Module()
        m.domains.sync = ClockDomain("sync"); m.domains.bus = ClockDomain("bus")
        m.submodules.i = self.inner
        return m


def t_capture():
    rnd = random.Random(1)
    for once, n_clk in ((True, 2200), (False, 2200 + 1000 + 3), (True, 4 * 7 + 2)):
        dut = RawCapture()
        a = [rnd.randrange(256) for _ in range(n_clk)]; b = [rnd.randrange(256) for _ in range(n_clk)]
        for i in (3, 77):
            if i < n_clk:
                a[i] = 0
        b[10] = 255
        ev = [1 if i in (5, 40) else 0 for i in range(n_clk)]
        got = {}

        async def tb(ctx):
            ctx.set(dut.once, once)
            await ctx.tick("sync")
            ctx.set(dut.start, 1); await ctx.tick("sync"); ctx.set(dut.start, 0)
            for i in range(n_clk):                       # clock i of the capture = the first clock after start
                ctx.set(dut.a, a[i]); ctx.set(dut.b, b[i]); ctx.set(dut.ev, ev[i])
                await ctx.tick("sync")
            ctx.set(dut.stop, 1); await ctx.tick("sync"); ctx.set(dut.stop, 0)
            for _ in range(6):
                await ctx.tick("sync")
            got["wp"] = ctx.get(dut.wp); got["full"] = ctx.get(dut.full); got["words"] = []
            for w in range(512):
                ctx.set(dut.rd_addr, w)
                await ctx.tick("bus"); await ctx.tick("bus")
                got["words"].append(ctx.get(dut.rd_data))
        run(Wrap(dut), tb)
        # stop takes effect one clock late: the clock of the stop pulse still records the held last inputs
        vals = [M.pack_value(a[i], b[i], ev[i]) for i in range(n_clk)] + [M.pack_value(a[-1], b[-1], ev[-1])]
        # the sampler sees clock i one clock after start is asserted: the first sample is a[0] (set with start low)
        mem, wp, full = M.capture_words(vals, once=once)
        bad = 0
        for w in range(512):
            for k in range(4):
                if mem[w][k] is not None and (got["words"][w] >> (18 * k) & 0x3FFFF) != mem[w][k]:
                    bad += 1
        report(f"capture once={once} n={n_clk}", bad == 0 and got["wp"] == wp and bool(got["full"]) == full,
               f"wp {got['wp']} (model {wp}) full {got['full']} mismatches {bad}")


def t_awg():
    rnd = random.Random(4)
    cases = (("len 1", 1, 3), ("len 2", 2, 1), ("len 7 div 1", 7, 1), ("len 64 div 5", 64, 5), ("len 2048 div 1", 2048, 1),
             ("len 300 div 2", 300, 2))
    for name, n, div in cases:
        samples = [rnd.randrange(4096) for _ in range(n)]
        dut = SamplePlayer()
        n_out = (n * 2 + 3) * (div + 1)
        out = []

        async def tb(ctx):
            for i, v in enumerate(samples):
                ctx.set(dut.wr_addr, i); ctx.set(dut.wr_data, v); ctx.set(dut.wr_en, 1)
                await ctx.tick("bus")
            ctx.set(dut.wr_en, 0)
            ctx.set(dut.last, n - 1); ctx.set(dut.div, div)
            await ctx.tick("bus"); await ctx.tick("bus")
            ctx.set(dut.start, 1); await ctx.tick("bus"); ctx.set(dut.start, 0)
            for _ in range(n_out + 10):
                await ctx.tick("bus")
                out.append((ctx.get(dut.dac), ctx.get(dut.running), ctx.get(dut.ev)))
            ctx.set(dut.stop, 1); await ctx.tick("bus"); ctx.set(dut.stop, 0)
            for _ in range(8):
                await ctx.tick("bus")
            out.append(("stopped", ctx.get(dut.running), ctx.get(dut.dac)))
            ctx.set(dut.dc_en, 1); ctx.set(dut.dc, 0x123); await ctx.tick("bus"); await ctx.tick("bus")
            out.append(("dc", ctx.get(dut.running), ctx.get(dut.dac)))
        run(Wrap(dut), tb)
        seq = [o[0] for o in out[:n_out + 10]]
        exp = M.awg_ticks(samples, div, n_out)
        ok = False
        for start in range(0, 8):            # latency from start to the first sample (2 clocks of EBR read + register)
            if seq[start:start + n_out] == exp:
                ok = True
                break
        # the first sample only differs from the 0x800 idle value if it is not 0x800: check the latency exactly
        lat = next((i for i, v in enumerate(seq) if v == samples[0]), None) if samples[0] != 0x800 else None
        evs = [i for i, o in enumerate(out[:n_out + 10]) if o[2]]
        ev_ok = len(evs) >= 1 and all(b - a == n * (div + 1) for a, b in zip(evs, evs[1:])) and evs[0] <= (lat or 4) + 1
        stop_ok = out[-2][1] == 0
        dc_ok = out[-1][2] == 0x123
        report(f"awg {name}", ok and ev_ok and stop_ok and dc_ok,
               f"{n_out} clocks, first sample at {lat}, loop events {len(evs)}, stopped dac {out[-2][2]:#x}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="capture,awg")
    a = ap.parse_args()
    for name in a.only.split(","):
        {"capture": t_capture, "awg": t_awg}[name]()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(r[2] for r in results) + "\n")
    ok = all(r[1] for r in results)
    print("OVERALL:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
