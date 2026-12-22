#!/usr/bin/env python3
"""Whole-top sim of can_gateware over the byte port (as the EFB front end drives it): ident, thresholds, a frame through
compare -> framer -> FIFO -> head-record read with implicit pop, timestamp snapshot, ADC snapshot, AWG test source.
  python3 can_sim_top.py     Log: tmp/logs/can_sim_top.log
"""
import sys
from pathlib import Path

from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import can_gateware as G  # noqa: E402
import can_model as cm  # noqa: E402

LOG = Path(__file__).resolve().parents[4] / "tmp" / "logs" / "can_sim_top.log"
res = {}
LO, HI = 100, 160           # ADC codes: recessive, dominant (single wire, polarity 0)
THR_HI, THR_LO = 140, 120


class TopBench:
    def __init__(self):
        self.dut = G.CanGateware(awg=True)
        self.wire = cm.frame_bits(0x123, b"\x11\x22\x33") + [1] * 3
        self.flags = {"i": 0, "done": False, "level": 1}
        self.seq = [1] * 40 + self.wire + [1] * 40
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
        dut, flags, seq = self.dut, self.flags, self.seq
        n = 0
        while not flags["done"]:
            if flags["level"] == 2:        # play the frame once, 125 sync clocks per bit
                bit = seq[min(flags["i"] // 125, len(seq) - 1)]
                flags["i"] += 1
                if flags["i"] // 125 >= len(seq):
                    flags["level"] = 1
                v = LO if bit else HI
            else:
                v = LO
            ctx.set(dut.adc_a, v); ctx.set(dut.adc_b, 128)
            await ctx.tick("sync")
            n += 1

    async def dacwatch(self, ctx):
        dut, flags, dacs = self.dut, self.flags, self.dacs
        async for _ in ctx.tick("bus"):
            dacs.append(ctx.get(dut.dac_d))
            if flags["done"]:
                return

    async def tb_frame(self, ctx):
        dut, flags, wire, bt, rd, wr = self.dut, self.flags, self.wire, self.bt, self.rd, self.wr
        ctx.set(dut.pll_lock, 1)
        await bt(ctx, 4)
        res["ident"] = bytes(await rd(ctx, G.R_RD + G.RD_IDENT, 4))
        await wr(ctx, G.R_THI, THR_HI & 255, THR_HI >> 8)
        await wr(ctx, G.R_TLO, THR_LO & 255, THR_LO >> 8)
        await wr(ctx, G.R_RATE, 0)
        await wr(ctx, G.R_CMD, 1)                       # clear
        await wr(ctx, G.R_CFG, 1 << G.CFG_EN)
        await wr(ctx, G.R_CMD, 1 << G.CMD_SNAP_ARM)
        await bt(ctx, 200)
        flags["level"] = 2
        await bt(ctx, 40 * 125 // 2 + 10)               # idle part of the sequence is over after 40 bits
        t0 = await rd(ctx, G.R_RD + G.RD_STATUS, 2)
        await bt(ctx, (len(wire) + 60) * 125 // 2)
        res["count_pre"] = (await rd(ctx, G.R_RD + G.RD_STATUS, 2))
        # timestamp snapshot
        await wr(ctx, G.R_CMD, 1 << G.CMD_TS_SNAP)
        res["ts"] = await rd(ctx, G.R_RD + G.RD_TS, 3)
        rec = await rd(ctx, G.R_RD + G.RD_HEAD, 2 * cm.REC_WORDS)
        words = [rec[2 * i] | rec[2 * i + 1] << 8 for i in range(cm.REC_WORDS)]
        res["rec"] = words
        res["count_post"] = await rd(ctx, G.R_RD + G.RD_STATUS, 2)
        res["snap_status"] = await rd(ctx, G.R_RD + G.RD_STATUS, 1)
        res["snap_wp"] = await rd(ctx, G.R_RD + G.RD_SNAPWP, 2)
        res["snap"] = await rd(ctx, G.SNAP_MEM, 16)

    async def tb_awg(self, ctx):
        flags, bt, wr = self.flags, self.bt, self.wr
        # AWG test source: 6 samples, div 3, play
        samples = [0x100, 0x200, 0x300, 0x400, 0x500, 0x600]
        await self.frame(ctx, G.CMD_WRITE, G.AWG_MEM, [x for v in samples for x in (v & 0xFF, v >> 8)])
        await wr(ctx, G.R_AWGLAST, 5, 0)
        await wr(ctx, G.R_AWGDIV, 3, 0)
        await wr(ctx, G.R_CMD, 1 << G.CMD_AWG_START)
        await bt(ctx, 80)
        await wr(ctx, G.R_CMD, 1 << G.CMD_AWG_STOP)
        flags["done"] = True

    async def tb(self, ctx):
        await self.tb_frame(ctx)
        await self.tb_awg(ctx)

    def run(self):
        sim = Simulator(self.dut)
        sim.add_clock(8e-9, domain="sync")
        sim.add_clock(16e-9, domain="bus")
        sim.add_testbench(self.tb)
        sim.add_testbench(self.feeder)
        sim.add_testbench(self.dacwatch)
        sim.run()


def main():
    bench = TopBench()
    bench.run()
    dacs = bench.dacs
    fails = []

    def chk(name, ok, info=""):
        print(("PASS " if ok else "FAIL ") + name, info)
        if not ok:
            fails.append(name)

    chk("ident CAN1", res["ident"] == b"CAN1", res["ident"])
    words = res["rec"]
    bits, info = cm.unpack_record(words)
    p = cm.parse_bits(bits, info["viol_dom"])
    chk("frame decoded through top", p["ok"] and p["id"] == 0x123 and p["data"] == b"\x11\x22\x33" and info["valid"], f"{p} {info}")
    chk("FIFO had 1 record then 0 (implicit pop)", res["count_pre"][1] == 1 and res["count_post"][1] == 0, f"{res['count_pre']} {res['count_post']}")
    chk("timestamp snapshot nonzero", sum(res["ts"]) > 0, res["ts"])
    chk("snapshot done, 16 bytes of ADC data", len(res["snap"]) == 16 and res["snap_status"][0] >> 5 & 1, f"{res['snap_status']} wp {res['snap_wp']}")
    d = [v for v in dacs if v in (0x100, 0x200, 0x300, 0x400, 0x500, 0x600)]
    seen = []
    for v in d:
        if not seen or seen[-1] != v:
            seen.append(v)
    chk("AWG plays the table in order", seen[:6] == [0x100, 0x200, 0x300, 0x400, 0x500, 0x600], seen[:8])
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("fails: %s\n" % fails)
    print("OVERALL:", "PASS" if not fails else "FAIL")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
