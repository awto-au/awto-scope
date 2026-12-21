#!/usr/bin/env python3
"""Per-block self-checks for Test & Diag against td_models: RawCapture, AwgPlayer, Meter, SpiTest.

  python3 fpga/hantek/rtl/testdiag/td_sim_blocks.py [--only capture,awg,meter,spitest]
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
from td_blocks import RawCapture, AwgPlayer, Meter, SpiTest  # noqa: E402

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
    prog = {
        "square": [M.awg_entry(M.HOLD, 0x200, 3), M.awg_entry(M.HOLD, 0xE00, 3), M.awg_entry(M.JUMP, 0, 4),
                   M.awg_entry(M.END, 0x800)],
        "trapezoid": [M.awg_entry(M.HOLD, 0x100, 2), M.awg_entry(M.RAMP, 0xF00, 6), M.awg_entry(M.HOLD, 0xF00, 3),
                      M.awg_entry(M.RAMP, 0x100, 6), M.awg_entry(M.END, 0x800)],
        "burst": [M.awg_entry(M.HOLD, 0xC00, 1), M.awg_entry(M.HOLD, 0x400, 1), M.awg_entry(M.JUMP, 0, 3),
                  M.awg_entry(M.HOLD, 0x800, 4), M.awg_entry(M.END, 0xA00)],
        "n0 entries": [M.awg_entry(M.HOLD, 0x111, 0), M.awg_entry(M.HOLD, 0x222, 0), M.awg_entry(M.RAMP, 0x333, 0),
                       M.awg_entry(M.HOLD, 0x444, 0), M.awg_entry(M.END, 0x555)],
        "jump nested-free": [M.awg_entry(M.HOLD, 0x300, 0), M.awg_entry(M.JUMP, 1, 2), M.awg_entry(M.HOLD, 0x700, 0),
                             M.awg_entry(M.JUMP, 0, 0), M.awg_entry(M.END, 0x123)],
    }
    for name, ent in prog.items():
        for div in (0,):
            dut = AwgPlayer()
            model, ended = M.awg_model(ent)
            out = []

            async def tb(ctx):
                for i, e in enumerate(ent):
                    ctx.set(dut.wr_addr, i); ctx.set(dut.wr_data, e); ctx.set(dut.wr_en, 1)
                    await ctx.tick("bus")
                ctx.set(dut.wr_en, 0)
                await ctx.tick("bus"); await ctx.tick("bus")
                ctx.set(dut.start, 1); await ctx.tick("bus"); ctx.set(dut.start, 0)
                for _ in range(len(model) * (div + 1) + 40):
                    await ctx.tick("bus")
                    out.append((ctx.get(dut.dac), ctx.get(dut.running), ctx.get(dut.ended)))
            run(Wrap(dut), tb)
            seq = [o[0] for o in out]
            # collapse the clocks of each tick, then find the model inside (leading start latency/dc hold)
            ticks = []
            lead = next(i for i, o in enumerate(out) if o[0] != 0x800 or o[2]) if any(o[0] != 0x800 for o in out) else 0
            ok = False
            for off in range(0, 8):
                cand = seq[lead - 0 + off - off:]
                # align: model tick 0 begins at the first clock whose value differs, or at lead
            # exact: the output over `div+1` clocks per tick must equal the model tick list expanded
            exp = [v for v in model for _ in range(div + 1)]
            ok = False
            for start in range(max(0, lead - 4), lead + 6):
                if seq[start:start + len(exp)] == exp:
                    ok = True
                    break
            report(f"awg {name} div {div}", ok and out[-1][2] == 1 and out[-1][1] == 0,
                   f"{len(model)} ticks, ended {out[-1][2]}")


def t_meter():
    rnd = random.Random(2)
    for sel, delay, gate in ((0, 0, 200), (1, 0, 1000), (0, 0, 1), (1, 0, 300)):
        dut = Meter()
        xa = [rnd.randrange(256) for _ in range(gate)]
        xb = [int(128 + 120 * ((i // 20) % 2 * 2 - 1)) for i in range(gate)]
        res = {}

        async def tb(ctx):
            ctx.set(dut.sel, sel)
            ctx.set(dut.gate, gate); ctx.set(dut.thr_lo, 100); ctx.set(dut.thr_hi, 160)
            await ctx.tick("bus")
            ctx.set(dut.a, 7); ctx.set(dut.b, 9)
            ctx.set(dut.start, 1); await ctx.tick("bus"); ctx.set(dut.start, 0)
            for i in range(delay):
                ctx.set(dut.a, 7); ctx.set(dut.b, 9); await ctx.tick("bus")
            for i in range(gate):
                ctx.set(dut.a, xa[i]); ctx.set(dut.b, xb[i]); await ctx.tick("bus")
            ctx.set(dut.a, 255); ctx.set(dut.b, 0)
            for _ in range(8):
                await ctx.tick("bus")
            res["done"] = ctx.get(dut.done)
            res["r"] = tuple(ctx.get(s) for s in (dut.gate, dut.sum, dut.sumsq, dut.vmin, dut.vmax, dut.cross))
        run(Wrap(dut), tb)
        exp = M.meter_model((xa, xb)[sel], 100, 160)
        ok = res.get("done") == 1 and res.get("r") == exp
        if not ok:
            print("   got", res.get("r"), "model", exp)
        report(f"meter sel {sel} delay {delay} gate {gate}", ok)


def t_spitest():
    dut = SpiTest()
    out = {}
    sync = 0xA5

    async def tb(ctx):
        async def wr_frame(data):
            for b in data:
                ctx.set(dut.rx_data, b); ctx.set(dut.wr_byte, 1); await ctx.tick("bus"); ctx.set(dut.wr_byte, 0)
                await ctx.tick("bus")
            ctx.set(dut.frame_end, 1); await ctx.tick("bus"); ctx.set(dut.frame_end, 0); await ctx.tick("bus")

        async def rd_frame(n):
            got = []
            for _ in range(n):
                await ctx.tick("bus"); await ctx.tick("bus")
                got.append(ctx.get(dut.tx_data))
                ctx.set(dut.rd_pop, 1); await ctx.tick("bus"); ctx.set(dut.rd_pop, 0)
            ctx.set(dut.frame_end, 1); await ctx.tick("bus"); ctx.set(dut.frame_end, 0); await ctx.tick("bus")
            return got

        ctx.set(dut.clr, 1); await ctx.tick("bus"); ctx.set(dut.clr, 0); await ctx.tick("bus")
        for pat in range(4):
            ctx.set(dut.pattern, pat)
            # good frames, seq 0..2 (first expected seq = 0 after clr: seq_last init 0xFF)
            for seq in range(3):
                await wr_frame(M.tx_frame(pat, 40, seq))
            out[f"rx_ok{pat}"] = tuple(ctx.get(s) for s in (dut.frames_rx, dut.err_data, dut.err_sync, dut.err_seq))
            ctx.set(dut.clr, 1); await ctx.tick("bus"); ctx.set(dut.clr, 0)
            # one wrong data byte, one wrong sync, one wrong seq
            f = M.tx_frame(pat, 40, 0); f[10] ^= 0x10; await wr_frame(f)
            f = M.tx_frame(pat, 40, 1); f[-1] = 0x5A; await wr_frame(f)
            f = M.tx_frame(pat, 40, 9); await wr_frame(f)
            out[f"rx_err{pat}"] = tuple(ctx.get(s) for s in (dut.frames_rx, dut.err_data, dut.err_sync, dut.err_seq))
            # generator
            ctx.set(dut.tx_len, 40); await wr_frame([0, 0])  # frame_end reloads the generator
            ctx.set(dut.clr, 1); await ctx.tick("bus"); ctx.set(dut.clr, 0)
            out[f"tx{pat}"] = await rd_frame(44)
            ctx.set(dut.clr, 1); await ctx.tick("bus"); ctx.set(dut.clr, 0)
            out[f"tx{pat}b"] = await rd_frame(40)
            ctx.set(dut.clr, 1); await ctx.tick("bus"); ctx.set(dut.clr, 0)
    run(Wrap(dut), tb)
    for pat in range(4):
        okrx = out[f"rx_ok{pat}"] == (3, 0, 0, 0)
        okerr = out[f"rx_err{pat}"] == (3, 1, 1, 1)
        exp = M.tx_frame(pat, 40, 0)
        tx = out[f"tx{pat}"]
        okgen = tx[:40] == exp[:40] or tx[:38] == exp[:38]
        report(f"spitest pattern {pat}: rx clean", okrx, str(out[f'rx_ok{pat}']))
        report(f"spitest pattern {pat}: rx errors counted", okerr, f"{out[f'rx_err{pat}']}")
        report(f"spitest pattern {pat}: tx stream", tx[:38] == exp[:38] and tx[39] == sync and tx[40:] == [0] * 4,
               f"seq byte {tx[38]} ({out[f'tx{pat}'][36:44]})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="capture,awg,meter,spitest")
    a = ap.parse_args()
    for name in a.only.split(","):
        {"capture": t_capture, "awg": t_awg, "meter": t_meter, "spitest": t_spitest}[name]()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(r[2] for r in results) + "\n")
    ok = all(r[1] for r in results)
    print("OVERALL:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
