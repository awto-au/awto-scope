#!/usr/bin/env python3
"""Self-checks of aw2_gateware: SPI frontend end-to-end and byte-frontend bench (run via aw2_gateware.py options)."""
import os
from amaranth.back import verilog
from amaranth.sim import Simulator
from aw2_gateware import (Aw2Gateware, AWG_PTS, CMD_READ, CMD_WRITE, R_AWG_TAB, VERSION)
from aw2_sim_bus import ByteBus
from afe_shift import Hc595Model

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "aw2_gateware.log")


class SpiSim:
    DEPTH = 256
    T = 3
    DECIMS = (0, 2)                     # log2 decimation per capture

    def __init__(self):
        self.dut = Aw2Gateware(depth=self.DEPTH)
        self.res = {}
        self.hc = [Hc595Model(), Hc595Model()]

    async def xfer(self, ctx, byte_out):
        dut, T = self.dut, self.T
        rxv = 0
        for i in range(8):
            ctx.set(dut.mosi, (byte_out >> (7 - i)) & 1)
            for _ in range(T): await ctx.tick()
            rxv = (rxv << 1) | ctx.get(dut.miso)
            ctx.set(dut.sck, 1)
            for _ in range(T): await ctx.tick()
            ctx.set(dut.sck, 0)
        return rxv

    async def frame(self, ctx, cmd, ah, al, data=(), reads=0):
        dut, xfer, T = self.dut, self.xfer, self.T
        ctx.set(dut.cs_n, 0)
        for _ in range(T): await ctx.tick()
        await xfer(ctx, cmd); await xfer(ctx, ah); await xfer(ctx, al)
        for d in data: await xfer(ctx, d)
        got = [await xfer(ctx, 0xFF) for _ in range(reads)]
        ctx.set(dut.cs_n, 1)
        for _ in range(T): await ctx.tick()
        return got

    async def tb(self, ctx):
        dut, res, frame, DECIMS = self.dut, self.res, self.frame, self.DECIMS
        ctx.set(dut.cs_n, 1); ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 60)
        for _ in range(4): await ctx.tick()
        # configure trigger over SPI: level=128, hyst=8, edge=rising, post=30
        await frame(ctx, CMD_WRITE, 0x1C, 0x11, data=[128])   # level
        await frame(ctx, CMD_WRITE, 0x1C, 0x12, data=[8])     # hyst
        await frame(ctx, CMD_WRITE, 0x1C, 0x10, data=[0])     # edge=rising
        await frame(ctx, CMD_WRITE, 0x1C, 0x18, data=[30])    # post_delay
        for d in DECIMS:
            await frame(ctx, CMD_WRITE, 0x1C, 0x14, data=[d])
            ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 60)
            await frame(ctx, CMD_WRITE, 0x1C, 0x01, data=[1])  # arm
            # step past the fill hold-off (256 - post 30 - 2 = 224 kept samples)
            edge_at = 300 << d
            for k in range(edge_at):
                base = [60 if 2 * k + j < edge_at else 200 for j in (0, 1)]
                ctx.set(dut.adc_a, base[0]); ctx.set(dut.adc_b, base[1])
                await ctx.tick()
            status = 0
            for _ in range(4):                          # poll STATUS until frozen (bit2)
                status = (await frame(ctx, CMD_READ, 0x1C, 0x00, reads=1))[0]
                if status & 0b100: break
            wp = (await frame(ctx, CMD_READ, 0x1C, 0x04, reads=1))[0]
            win = await frame(ctx, CMD_READ, (wp - 3) >> 8, (wp - 3) & 0xFF, reads=8)
            res[d] = (status, wp, win)
        # AFE bytes over SPI -> the two 74HC595s
        await frame(ctx, CMD_WRITE, 0x1D, 0x00, data=[0x81])  # CH1 -> U7
        await frame(ctx, CMD_WRITE, 0x1D, 0x01, data=[0x68])  # CH2 -> U1
        for _ in range(2600): await ctx.tick()              # one shift = 68 steps x 32 clocks at the default divider

    async def watch_595(self, ctx):
        dut, hc = self.dut, self.hc
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_sclk[c], dut.afe_latch[c])]
        async for _clk, _rst, *v in ctx.tick().sample(*sigs):
            for c in range(2):
                hc[c].step(*v[3 * c:3 * c + 3])

    def run(self):
        s = Simulator(self.dut); s.add_clock(8e-9); s.add_testbench(self.tb); s.add_process(self.watch_595); s.run()


def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    sim = SpiSim()
    sim.run()
    res, hc, DECIMS, DEPTH = sim.res, sim.hc, sim.DECIMS, sim.DEPTH
    out("═"*70); out(" aw2_gateware — end-to-end over SPI-v2"); out("═"*70)
    ok_cap = True
    for d in DECIMS:
        st, wp, win = res.get(d, (0, None, []))
        # frozen; window[3] = wp_trig = first sample past the level
        ok = bool(st & 0b100) and len(win) == 8 and max(win[:3]) < 128 and min(win[3:]) > 128
        ok_cap &= ok
        out(f"  decim 2^{d}: STATUS 0b{st:03b}, wp_trig {wp}, window {win}  {'PASS' if ok else 'FAIL'}")
    out("    (frozen; window[3] = wp_trig = first sample past the level)")

    vpath = os.path.join(os.path.dirname(__file__), "aw2_gateware.v")
    d2 = Aw2Gateware(depth=DEPTH)
    v = verilog.convert(d2, name="aw2_gateware", ports=d2.ports())
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    ok_afe = hc[1].q == 0x81 and hc[0].q == 0x68
    out(f"  AFE via SPI -> 595s  : U7/CH1 0x{hc[1].q or 0:02X}, U1/CH2 0x{hc[0].q or 0:02X} (want 0x81, 0x68)  {'PASS' if ok_afe else 'FAIL'}")
    allok = ok_cap and ok_afe
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok




class ByteSim:
    def __init__(self):
        self.dut = Aw2Gateware(depth=256, frontend="byte")
        self.bus = ByteBus(self.dut, check_tx_en=True)
        self.res = {}
        self.flags = {"go": False, "edge": 0}
        self.hc = [Hc595Model(), Hc595Model()]

    async def feeder(self, ctx):
        dut, flags = self.dut, self.flags
        ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 60)
        while not flags.get("done"):
            if flags.get("sq"):          # digital mode: 7-sample plateaus 60 / 200, a 14-sample period
                i = flags["sq_i"] = flags.get("sq_i", 0) + 1
                ctx.set(dut.adc_a, 200 if (2 * i // 7) % 2 else 60); ctx.set(dut.adc_b, 200 if ((2 * i + 1) // 7) % 2 else 60)
                await ctx.tick(); continue
            if not flags["go"]:
                ctx.set(dut.adc_a, flags.get("idle", 60)); ctx.set(dut.adc_b, flags.get("idle", 60))
            if not flags["go"]:
                await ctx.tick(); continue
            edge_at = flags["edge"]
            for k in range(edge_at + 200):
                hi = 2 * k >= edge_at
                ctx.set(dut.adc_a, 200 if hi else 60); ctx.set(dut.adc_b, (200 if hi else 60))
                await ctx.tick()
            flags["go"] = False

    async def tb_capture(self, ctx):
        dut, res, flags, frame, bus_tick = self.dut, self.res, self.flags, self.bus.frame, self.bus.tick
        ctx.set(dut.pll_lock, 1)
        await bus_tick(ctx, 4)
        for case, (post, dec, edge) in enumerate(((30, 0, 300), (31, 0, 301), (30, 2, 300), (0, 0, 300))):
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post), (0x1C14, dec)):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])    # arm
            await bus_tick(ctx, 8)                           # arm toggle crosses into sync
            flags["edge"] = edge << dec; flags["go"] = True
            while flags["go"]: await bus_tick(ctx, 20)       # feeder runs the edge + 200 clocks
            status = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
            wp = (await frame(ctx, CMD_READ, 0x1C04, reads=1))[0]
            win = await frame(ctx, CMD_READ, wp - 3, reads=8)
            res.setdefault("cap", []).append((case, status, wp, win))
        await frame(ctx, CMD_WRITE, 0x1D10, data=[0x34, 0x12])
        await frame(ctx, CMD_WRITE, 0x1D12, data=[0xCD, 0xAB])
        await frame(ctx, CMD_WRITE, 0x1D20, data=[0x06])
        res["cfgrd"] = await frame(ctx, CMD_READ, 0x1D10, reads=2) + await frame(ctx, CMD_READ, 0x1E20, reads=1)   # write-only: 0xA5
        res["fast"] = (ctx.get(dut.fast_ch1), ctx.get(dut.fast_ch2), ctx.get(dut.pwm2_oe))

    async def tb_pwm_awg(self, ctx):
        dut, res, frame, bus_tick = self.dut, self.res, self.bus.frame, self.bus.tick
        # offset PWM duty over one period (16384 bus clocks): high fraction = 1 - word / 65536
        hi = [0, 0]
        for _ in range(16384):
            await ctx.tick("bus")
            hi[0] += ctx.get(dut.pwm_ch1); hi[1] += ctx.get(dut.pwm_ch2)
        res["duty"] = (hi[0] / 16384, hi[1] / 16384)
        # AWG: table of 512 codes written in 4 page frames; word 0x00800000 = one index per clock
        tab = [(i * 7 + 5) & 0xFFF for i in range(AWG_PTS)]
        for pg in range(4):
            data = []
            for i in range(128 * pg, 128 * pg + 128): data += [tab[i] & 0xFF, tab[i] >> 8]
            await frame(ctx, CMD_WRITE, R_AWG_TAB + 256 * pg, data=data)
        await frame(ctx, CMD_WRITE, 0x1E24, data=[0, 0, 0x80, 0])
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x01])
        smp = []
        for _ in range(1100):
            await ctx.tick(); smp.append(ctx.get(dut.dac_d))
        smp = smp[300:]
        o = tab.index(smp[0])
        res["awg_play"] = (all(v == tab[(o + k) % AWG_PTS] for k, v in enumerate(smp)), len(set(smp)), ctx.get(dut.dac_pd_oe), ctx.get(dut.awg_mute))
        # a half-written sample (low byte only) must not reach the table; rewrite sample 3, the odd byte commits it
        await frame(ctx, CMD_WRITE, R_AWG_TAB + 6, data=[0x11])
        await frame(ctx, CMD_WRITE, R_AWG_TAB + 6, data=[0x11, 0x0A])
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x00]); await bus_tick(ctx, 4)
        await frame(ctx, CMD_WRITE, 0x1E24, data=[0, 0, 0x80, 0x00])
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x01])
        smp = []
        for _ in range(700):
            await ctx.tick(); smp.append(ctx.get(dut.dac_d))
        res["awg_wr"] = 0xA11 in smp and tab[3] not in smp
        p61 = []
        for ctl in (0x19, 0x29, 0x39, 0x09):
            await frame(ctx, CMD_WRITE, 0x1E20, data=[ctl]); await bus_tick(ctx, 4); await ctx.tick(); await ctx.tick()
            p61.append(ctx.get(dut.p61))
        res["awg_p61"] = p61
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x00])
        await bus_tick(ctx, 4); await ctx.tick(); await ctx.tick(); await ctx.tick()
        res["awg_off"] = (ctx.get(dut.dac_d), ctx.get(dut.dac_pd_oe))
        res["awg_tab0"] = tab[0]
        pdb = []
        for lvl in (1, 0):                              # STATUS bit 6 follows the DAC_PD pad input
            ctx.set(dut.dac_pd_in, lvl); await bus_tick(ctx, 6)
            pdb.append(((await frame(ctx, CMD_READ, 0x1C00, reads=1))[0] >> 6) & 1)
        res["pd_rb"] = pdb

    async def tb_force_dig_afe(self, ctx):
        res, flags, hc, frame, bus_tick = self.res, self.flags, self.hc, self.bus.frame, self.bus.tick
        # forced trigger on a flat input at a new level: all 256 ring bytes must be rewritten
        flags["idle"] = 90
        for reg, v in ((0x1C08, 1), (0x1C18, 30), (0x1C14, 0)):
            await frame(ctx, CMD_WRITE, reg, data=[v])
        await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
        await bus_tick(ctx, 200)
        res["force"] = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
        # a word lost at the freeze keeps its old level (60/200)
        res["ring"] = await frame(ctx, CMD_READ, 0x0000, reads=256)
        # MINMAX (0x1C14 bit 4), n = 2: ring filled through the min/max path (A == B, so min == max)
        await frame(ctx, CMD_WRITE, 0x1C14, data=[0x12])
        await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
        await bus_tick(ctx, 700)
        res["mmst"] = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
        res["mmring"] = await frame(ctx, CMD_READ, 0x0000, reads=256)
        # digital mode (0x1C14 bit 5): the ring holds run-length words of the Schmitt bits of the 14-sample square
        flags["idle"] = 60
        for reg, v in ((0x1C08, 0), (0x1C18, 4), (0x1C14, 0x20)):
            await frame(ctx, CMD_WRITE, reg, data=[v])
        flags["sq"] = True; flags["sq_i"] = 0
        await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
        await bus_tick(ctx, 700)
        res["dgst"] = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
        res["dgwp"] = (await frame(ctx, CMD_READ, 0x1C04, reads=1))[0]
        res["dgring"] = await frame(ctx, CMD_READ, 0x0000, reads=256)
        flags["sq"] = False
        await frame(ctx, CMD_WRITE, 0x1C14, data=[0x00])
        res["ident"] = await frame(ctx, CMD_READ, 0x1F08, reads=2) + await frame(ctx, CMD_READ, 0x1F10, reads=4)
        await frame(ctx, CMD_WRITE, 0x1D00, data=[0x81])
        await bus_tick(ctx, 1400)                           # default divider: 68 steps x 32 clocks
        res["afe_def"] = hc[1].q
        await frame(ctx, CMD_WRITE, 0x1D02, data=[0x03])    # divider 3: 68 steps x 4 clocks
        await frame(ctx, CMD_WRITE, 0x1D01, data=[0x30])
        await bus_tick(ctx, 200)
        res["afe_div"] = hc[0].q
        flags["done"] = True

    async def tb(self, ctx):
        await self.tb_capture(ctx)
        await self.tb_pwm_awg(ctx)
        await self.tb_force_dig_afe(ctx)

    async def watch_595(self, ctx):
        dut, hc = self.dut, self.hc
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_sclk[c], dut.afe_latch[c])]
        async for _clk, _rst, *v in ctx.tick().sample(*sigs):
            for c in range(2):
                hc[c].step(*v[3 * c:3 * c + 3])

    def run(self):
        s = Simulator(self.dut)
        s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
        s.add_testbench(self.tb); s.add_testbench(self.feeder); s.add_process(self.watch_595); s.run()

    def judge_digital(self):
        res = self.res
        dgr = res.get("dgring", [])
        if dgr:
            o = (res["dgwp"] + 4 + 2) % 256            # oldest ring byte: wp_trig + post + 2
            dgr = dgr[o:] + dgr[:o]
        dg_bits = []
        for k in range(0, len(dgr) - 1, 2):
            w = dgr[k] | dgr[k + 1] << 8
            dg_bits += [w >> 14 & 1, w >> 15 & 1] * (((w & 0x7FF) + 1) << (3 * (w >> 11 & 7)))
        pat = [1 if (i // 7) % 2 else 0 for i in range(28 + len(dg_bits))]
        wp0 = res.get("dgwp", 1)
        ok_dig = (bool(res.get("dgst", 0) & 0b100) and len(dgr) == 256 and wp0 % 2 == 0 and len(dg_bits) > 100
                  and any(pat[o:o + len(dg_bits)] == dg_bits for o in range(0, 28, 2)))
        return ok_dig, dg_bits

    def verdict(self):
        res = self.res
        caps = res.get("cap", [])
        ok_cap = len(caps) == 4 and all(bool(st & 0b100) and len(win) == 8 and max(win[:3]) < 128 and min(win[3:(4 if c == 3 else 8)]) > 128
                                        for c, st, wp, win in caps)
        ok_pwm = (res.get("cfgrd") == [0xA5] * 3 and res.get("fast") == (0, 1, 1)
                  and abs(res["duty"][0] - (1 - 0x1234 / 65536)) < 0.01 and abs(res["duty"][1] - (1 - 0xABCD / 65536)) < 0.01)
        play = res.get("awg_play", (False, 0, 0, 0))
        ok_awg = (play == (True, AWG_PTS, 1, 0) and res.get("awg_wr") is True and res.get("awg_p61") == [1, 2, 3, 0]
                  and res.get("awg_off") == (res.get("awg_tab0"), 0) and res.get("pd_rb") == [1, 0])
        ok_force = bool(res.get("force", 0) & 0b100) and len(res.get("ring", [])) == 256 and 80 < min(res["ring"]) and max(res["ring"]) < 100
        mm = res.get("mmring", [])
        ok_mm = bool(res.get("mmst", 0) & 0b100) and len(mm) == 256 and set(mm) == {90}
        ok_dig, dg_bits = self.judge_digital()
        ok_id = res.get("ident") == [VERSION, 0x01, *b"AW2G"]
        ok_afe = (res.get("afe_def") == 0x81 and res.get("afe_div") == 0x30)
        for name, ok, info in (("capture", ok_cap, [c[1:] for c in caps]), ("pwm/fast", ok_pwm, (res.get("cfgrd"), res.get("fast"))),
                               ("ver/pll/ident", ok_id, res.get("ident")), ("afe", ok_afe, (res.get("afe_def"), res.get("afe_div")))):
            print(f"  byte frontend {name:<14}: {info}  {'PASS' if ok else 'FAIL'}")
        for name, ok, info in (("awg", ok_awg, (play, res.get("awg_wr"), res.get("awg_p61"), res.get("awg_off"))),
                               ("forced trig", ok_force, res.get("force")),
                               ("minmax", ok_mm, (res.get("mmst"), sorted(set(mm)))),
                               ("digital", ok_dig, (res.get("dgst"), res.get("dgwp"), len(dg_bits) // 2))):
            print(f"  byte frontend {name:<14}: {info}  {'PASS' if ok else 'FAIL'}")
        return ok_cap and ok_pwm and ok_id and ok_afe and ok_awg and ok_force and ok_mm and ok_dig


def simulate_byte():
    """Byte-frontend variant: drive the byte port like the EFB front-end does."""
    sim = ByteSim()
    sim.run()
    return sim.verdict()
