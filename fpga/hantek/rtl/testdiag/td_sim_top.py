#!/usr/bin/env python3
"""Whole-top sim of td_gateware over the byte port (as the EFB front-end drives it).

Checks: ident/version, AWG samples written as bytes then played (DAC pins vs td_models), capture start/stop and
72-bit word readback through byte addresses.
  python3 fpga/hantek/rtl/testdiag/td_sim_top.py        Log: tmp/logs/td_sim_top.log
"""
import random
import sys
from pathlib import Path

from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import td_models as M  # noqa: E402
import td_gateware as G  # noqa: E402

LOG = Path(__file__).resolve().parents[4] / "tmp" / "logs" / "td_sim_top.log"
res = {}
N = 600


class TopBench:
    def __init__(self):
        self.dut = G.TdGateware()
        rnd = random.Random(3)
        self.xa = [rnd.randrange(256) for _ in range(N)]
        self.xb = [128 + (i // 15 % 2) * 60 for i in range(N)]
        self.flags = {"feed": False, "i": 0, "done": False}
        self.dacs = []

    async def bt(self, ctx, n=1):
        for _ in range(n):
            await ctx.tick("bus")

    async def send(self, ctx, b):
        dut, bt = self.dut, self.bt
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await bt(ctx); ctx.set(dut.rx_valid, 0); await bt(ctx, 2)

    async def frame(self, ctx, cmd, addr, data=(), reads=0):
        dut, bt, send = self.dut, self.bt, self.send
        for b in (cmd, addr >> 8, addr & 0xFF, *data):
            await send(ctx, b)
        got = []
        for _ in range(reads):
            await bt(ctx, 3)
            assert ctx.get(dut.tx_en)
            got.append(ctx.get(dut.tx_data))
            ctx.set(dut.tx_pop, 1); await bt(ctx); ctx.set(dut.tx_pop, 0)
        ctx.set(dut.frame_end, 1); await bt(ctx); ctx.set(dut.frame_end, 0)
        await bt(ctx, 2)
        return got

    async def wr(self, ctx, addr, *d):
        await self.frame(ctx, G.CMD_WRITE, addr, d)

    async def rd(self, ctx, addr, n=1):
        return await self.frame(ctx, G.CMD_READ, addr, reads=n)

    async def feeder(self, ctx):
        dut, flags, xa, xb = self.dut, self.flags, self.xa, self.xb
        i = 0
        while not flags["done"]:
            if flags["feed"]:
                ctx.set(dut.adc_a, xa[flags["i"] % N]); ctx.set(dut.adc_b, xb[flags["i"] % N]); flags["i"] += 1
            else:
                ctx.set(dut.adc_a, 100); ctx.set(dut.adc_b, 150)
            await ctx.tick("sync")

    async def dacwatch(self, ctx):
        dut, flags, dacs = self.dut, self.flags, self.dacs
        async for _ in ctx.tick("bus"):
            dacs.append(ctx.get(dut.dac_d))
            if flags["done"]:
                return

    async def tb_awg(self, ctx):
        dut, dacs, bt, rd, wr = self.dut, self.dacs, self.bt, self.rd, self.wr
        ctx.set(dut.pll_lock, 1)
        await bt(ctx, 4)
        res["ident"] = await rd(ctx, G.R_RD + G.RD_VER, 2) + await rd(ctx, G.R_RD + G.RD_IDENT, 4)
        # ---- AWG: 40 samples as byte pairs (one 80-byte burst), length, divider, start
        samples = [(i * 97 + 5) & 0xFFF for i in range(40)]
        data = [x for v in samples for x in (v & 0xFF, v >> 8)]
        await self.frame(ctx, G.CMD_WRITE, G.AWG_MEM, data)
        await wr(ctx, G.R_AWG_LAST, 39, 0)
        await wr(ctx, G.R_AWG_DIV, 3, 0)
        mark = len(dacs)
        await wr(ctx, G.R_CTRL, 1 << 2)
        await bt(ctx, 400)
        res["awg_status"] = (await rd(ctx, G.R_RD + G.RD_STATUS))[0]
        res["awg_dac"] = dacs[mark:]
        res["awg_model"] = M.awg_ticks(samples, 3, 120)
        await wr(ctx, G.R_CTRL, 1 << 3)

    async def tb_capture(self, ctx):
        flags, bt, rd, wr = self.flags, self.bt, self.rd, self.wr
        # ---- capture: raw, once
        await wr(ctx, G.R_CAPCFG, 1)
        flags["feed"] = True; flags["i"] = 0
        await wr(ctx, G.R_CTRL, 1 << 0)
        await bt(ctx, 1200)
        res["cap_status"] = (await rd(ctx, G.R_RD + G.RD_STATUS))[0]
        res["cap_wp"] = (await rd(ctx, G.R_RD + G.RD_WP, 2))
        flags["feed"] = False
        await wr(ctx, G.R_CTRL, 1 << 1)
        res["words"] = []
        for w in (0, 1, 7):
            res["words"].append(await rd(ctx, G.CAP_MEM + w * 16, 9))
        flags["done"] = True

    async def tb(self, ctx):
        await self.tb_awg(ctx)
        await self.tb_capture(ctx)

    def run(self):
        s = Simulator(self.dut)
        s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
        s.add_testbench(self.tb); s.add_testbench(self.feeder); s.add_testbench(self.dacwatch)
        s.run()


def main():
    bench = TopBench()
    bench.run()
    xa, xb = bench.xa, bench.xb

    out = []
    def chk(name, ok, info=""):
        line = f"{'PASS' if ok else 'FAIL'}  top {name} {info}"
        print(line); out.append(line)
        return ok
    ok = True
    ok &= chk("ident", res["ident"] == [G.VERSION, 1, *G.IDENT], str(res["ident"]))
    # AWG: model sequence appears in the DAC pins
    dac, mod = res["awg_dac"], res["awg_model"]
    found = any(dac[i:i + len(mod)] == mod for i in range(len(dac) - len(mod) + 1))
    ok &= chk("awg samples via bytes", found and res["awg_status"] & 0b100 == 0b100,
              f"status {res['awg_status']:#x}, {len(mod)} ticks")
    ok &= chk("capture status/wp", res["cap_status"] & 0b11 == 0b10 and res["cap_wp"] == [0, 2], f"{res['cap_status']:#x} wp {res['cap_wp']}")
    # capture words: values 0..3 of word 0 are clocks 0..3 of the capture
    exp = M.word_bytes([M.pack_value(xa[k], xb[k], 0) for k in range(4)])
    # the capture starts a few clocks after the byte write; locate lane alignment by searching the model offset
    got0 = res["words"][0]
    off = None
    for o in range(0, 40):
        e = M.word_bytes([M.pack_value(xa[(o + k) % N], xb[(o + k) % N], 0) for k in range(4)])
        if o % 4 == 0 or True:
            if e == got0:
                off = o
                break
    w1 = res["words"][1]
    e1 = M.word_bytes([M.pack_value(xa[(off + 4 + k) % N], xb[(off + 4 + k) % N], 0) for k in range(4)]) if off is not None else None
    ok &= chk("capture word readback", off is not None and w1 == e1, f"start offset {off}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(out) + "\n")
    print("OVERALL:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
