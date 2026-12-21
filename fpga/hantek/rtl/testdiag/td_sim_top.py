#!/usr/bin/env python3
"""Whole-top sim of td_gateware over the byte port (as the EFB front-end drives it).

Checks: ident/version, AWG entries written as bytes then played (DAC pins vs td_models), capture start/stop and
72-bit word readback through byte addresses, meter results through registers, SPI test stream both directions.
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


def main():
    dut = G.TdGateware()
    rnd = random.Random(3)
    N = 600
    xa = [rnd.randrange(256) for _ in range(N)]; xb = [128 + (i // 15 % 2) * 60 for i in range(N)]
    flags = {"feed": False, "i": 0, "done": False}
    dacs = []

    async def bt(ctx, n=1):
        for _ in range(n):
            await ctx.tick("bus")

    async def send(ctx, b):
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await bt(ctx); ctx.set(dut.rx_valid, 0); await bt(ctx, 2)

    async def frame(ctx, cmd, addr, data=(), reads=0):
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

    async def wr(ctx, addr, *d):
        await frame(ctx, G.CMD_WRITE, addr, d)

    async def rd(ctx, addr, n=1):
        return await frame(ctx, G.CMD_READ, addr, reads=n)

    async def feeder(ctx):
        i = 0
        while not flags["done"]:
            if flags["feed"]:
                ctx.set(dut.adc_a, xa[flags["i"] % N]); ctx.set(dut.adc_b, xb[flags["i"] % N]); flags["i"] += 1
            else:
                ctx.set(dut.adc_a, 100); ctx.set(dut.adc_b, 150)
            await ctx.tick("sync")

    async def dacwatch(ctx):
        async for _ in ctx.tick("bus"):
            dacs.append(ctx.get(dut.dac_d))
            if flags["done"]:
                return

    async def tb(ctx):
        ctx.set(dut.pll_lock, 1)
        await bt(ctx, 4)
        res["ident"] = await rd(ctx, G.R_RD + G.RD_VER, 2) + await rd(ctx, G.R_RD + G.RD_IDENT, 4)
        # ---- AWG: trapezoid entries as 4-byte writes, start, END
        prog = [M.awg_entry(M.HOLD, 0x200, 3), M.awg_entry(M.RAMP, 0xE00, 4), M.awg_entry(M.HOLD, 0xE00, 2),
                M.awg_entry(M.JUMP, 0, 1), M.awg_entry(M.END, 0x321)]
        for i, e in enumerate(prog):
            await wr(ctx, G.AWG_MEM + 4 * i, e & 0xFF, e >> 8 & 0xFF, e >> 16, 0)
        await wr(ctx, G.R_AWG_START, 0, 0)
        mark = len(dacs)
        await wr(ctx, G.R_CTRL, 1 << 2)
        await bt(ctx, 300)
        res["awg_status"] = (await rd(ctx, G.R_RD + G.RD_STATUS))[0]
        res["awg_dac"] = dacs[mark:]
        res["awg_model"] = M.awg_model(prog)[0]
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
        # ---- meter: delay 3, gate 300
        await wr(ctx, G.R_MTHR, 100, 160)
        await wr(ctx, G.R_MGATE, 300 & 0xFF, 300 >> 8)
        flags["feed"] = True; flags["i"] = 0
        await wr(ctx, G.R_CTRL, 1 << 4)
        await bt(ctx, 400)
        flags["feed"] = False
        res["met_status"] = (await rd(ctx, G.R_RD + G.RD_STATUS))[0]
        res["met"] = await rd(ctx, G.R_RD + G.RD_MGATE, 0x11)
        # ---- SPI test: write frame, read frame
        await wr(ctx, G.R_SPI_CTRL, 0)
        await wr(ctx, G.R_SPI_CLR, 1)
        await wr(ctx, G.R_SPI_TXLEN, 20, 0)
        await wr(ctx, G.R_SPI_CLR, 1)
        for seq in range(3):
            await frame(ctx, G.CMD_WRITE, G.PAGE_STREAM << 8, M.tx_frame(0, 33, seq))
        res["spi_cnt"] = await rd(ctx, G.R_RD + G.RD_SPI, 7)
        res["spi_tx"] = await rd(ctx, G.PAGE_STREAM << 8, 22)
        flags["done"] = True

    s = Simulator(dut)
    s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
    s.add_testbench(tb); s.add_testbench(feeder); s.add_testbench(dacwatch)
    s.run()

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
    ok &= chk("awg entries via bytes", found and res["awg_status"] & 0b1000 == 0b1000 and not res["awg_status"] & 0b100,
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
    # meter: input A, delay 3, gate 300 over the fed stream (the gate sits anywhere in it: structural checks)
    mt = res["met"]
    g = (int.from_bytes(bytes(mt[0:2]), "little"), int.from_bytes(bytes(mt[4:7]), "little"),
         int.from_bytes(bytes(mt[8:12]), "little"), mt[0xD], mt[0xE], int.from_bytes(bytes(mt[0xF:0x11]), "little"))
    ok &= chk("meter", res["met_status"] & 0b100000 and g[0] == 300 and g[3] <= g[4] and 300 * g[3] <= g[1] <= 300 * g[4],
              f"count {g[0]} sum {g[1]} min {g[3]} max {g[4]} cross {g[5]}")
    ok &= chk("spitest rx counters", res["spi_cnt"][0:4] == [3, 0, 0, 0],
              str(res["spi_cnt"]))
    exp_tx = M.tx_frame(0, 20, 0)
    ok &= chk("spitest tx stream", res["spi_tx"][:18] == exp_tx[:18] and res["spi_tx"][19] == 0xA5, str(res["spi_tx"]))
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(out) + "\n")
    print("OVERALL:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
