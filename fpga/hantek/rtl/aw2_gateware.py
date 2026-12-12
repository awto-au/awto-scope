#!/usr/bin/env python3
"""aw2_gateware — front-end + capture + SPI-v2, end-to-end.

Integrates the redesign spine into one synthesizable module and drives the whole
flow over SPI-v2:

    interleaved ADC → interleave-cal (auto) → capture core (trigger+freeze)
                                              ↕ SPI-v2 register bridge
    STM32:  config trigger → arm → poll status → read wp_trig → read window

The end-to-end sim bit-bangs real SPI transactions (mode-0) to arm the scope,
feeds an interleaved ADC stream with a rising edge, polls the status register,
then reads back wp_trig and the frozen window — proving the full stack.

Amaranth, self-checked, emits aw2_gateware.v. Reuses ScopeCapture + InterleaveCal.
"""
import os
import sys
from amaranth import Elaboratable, Module, Signal, Cat, Mux, ClockDomain, ClockSignal, ResetSignal
from amaranth.sim import Simulator
from amaranth.back import verilog

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from scope_capture import ScopeCapture
from interleave_cal import InterleaveCal

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "aw2_gateware.log")

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
# register map (SPI-v2, see fpga-spi-v2.md)
R_STATUS, R_CTRL   = 0x1C00, 0x1C01
R_WPTRIG           = 0x1C04
R_TEDGE, R_TLEVEL, R_THYST = 0x1C10, 0x1C11, 0x1C12
R_POSTDLY          = 0x1C18
R_MEASOFF          = 0x1F04


class Aw2Gateware(Elaboratable):
    def __init__(self, depth=256):
        self.depth = depth
        self.aw = (depth - 1).bit_length()
        # interleaved ADC front-end
        self.adc   = Signal(8)
        self.phase = Signal()          # 0=slice A, 1=slice B
        self.stb   = Signal(init=1)
        # SPI-v2
        self.sck = Signal(); self.cs_n = Signal(); self.mosi = Signal(); self.miso = Signal()

    def elaborate(self, platform):
        m = Module()
        m.submodules.ical = ical = InterleaveCal()
        m.submodules.cap  = cap  = ScopeCapture(depth=self.depth, rd_domain="spi")

        # front-end: interleave-corrected sample, clamped to 8 bits, feeds the capture core
        m.d.comb += [ical.adc.eq(self.adc), ical.phase.eq(self.phase), ical.stb.eq(self.stb)]
        cval = ical.corrected
        m.d.sync += [cap.adc.eq(Mux(cval < 0, 0, Mux(cval > 255, 255, cval))),
                     cap.sample_stb.eq(ical.corrected_stb)]      # clamp stage registered

        # ── SPI-v2 slave, clocked by SCK (mode 0) ───────────────────────
        # spi:    SCK rising, async reset while CS is high (frame state)
        # spicfg: SCK rising, no reset (config registers persist across frames)
        # spi_n:  SCK falling, shifts MISO out
        # No SCK oversampling, so SCK is not limited by the sync clock. CDC: config is
        # written before the arm toggle, which crosses into sync through 2 flops.
        m.domains.spi    = ClockDomain("spi", async_reset=True)
        m.domains.spicfg = ClockDomain("spicfg", reset_less=True)
        m.domains.spi_n  = ClockDomain("spi_n", clk_edge="neg", reset_less=True)
        m.d.comb += [ClockSignal("spi").eq(self.sck), ResetSignal("spi").eq(self.cs_n),
                     ClockSignal("spicfg").eq(self.sck), ClockSignal("spi_n").eq(self.sck)]

        r_edge  = Signal(2)
        r_level = Signal(8, init=128)
        r_hyst  = Signal(8, init=4)
        r_post  = Signal(16, init=30)
        arm_tgl = Signal()
        m.d.comb += [cap.trig_edge.eq(r_edge), cap.trig_level.eq(r_level),
                     cap.trig_hyst.eq(r_hyst), cap.post_delay.eq(r_post)]

        # arm: toggle in SCK domain -> 2-flop sync -> one-cycle pulse in sync
        a1, a2, a3 = Signal(), Signal(), Signal()
        m.d.sync += [a1.eq(arm_tgl), a2.eq(a1), a3.eq(a2)]
        m.d.comb += cap.arm.eq(a2 ^ a3)

        bitcnt = Signal(3); rx = Signal(7); phase = Signal(2)
        cmd = Signal(8); addr = Signal(16)
        recv = Cat(self.mosi, rx)
        # addr's next value feeds the SCK-clocked ring read port, so ring data is
        # ready by the following falling edge
        addr_next = Signal(16)
        m.d.comb += addr_next.eq(addr)
        m.d.spi += addr.eq(addr_next)
        m.d.comb += cap.rd_addr.eq(addr_next[:self.aw])

        m.d.spi += [rx.eq(recv[:7]), bitcnt.eq(bitcnt + 1)]
        with m.If(bitcnt == 7):
            with m.Switch(phase):
                with m.Case(P_CMD):
                    m.d.spi += [cmd.eq(recv), phase.eq(P_AHI)]
                with m.Case(P_AHI):
                    m.d.comb += addr_next[8:].eq(recv); m.d.spi += phase.eq(P_ALO)
                with m.Case(P_ALO):
                    m.d.comb += addr_next[:8].eq(recv); m.d.spi += phase.eq(P_DATA)
                with m.Case(P_DATA):
                    with m.If(cmd == CMD_WRITE):
                        with m.Switch(addr):
                            with m.Case(R_CTRL):    m.d.spicfg += arm_tgl.eq(~arm_tgl)
                            with m.Case(R_TEDGE):   m.d.spicfg += r_edge.eq(recv)
                            with m.Case(R_TLEVEL):  m.d.spicfg += r_level.eq(recv)
                            with m.Case(R_THYST):   m.d.spicfg += r_hyst.eq(recv)
                            with m.Case(R_POSTDLY): m.d.spicfg += r_post.eq(recv)
                    m.d.comb += addr_next.eq(addr + 1)

        # read select decoded from addr_next at the rising edge, so the falling-edge
        # load is one small mux. Registers are sampled asynchronously: read them while
        # stable (status bits are independent; wp_trig only changes while armed).
        sel = Signal(range(5))
        with m.If(addr_next < 0x1000):        m.d.spi += sel.eq(0)
        with m.Elif(addr_next == R_STATUS):   m.d.spi += sel.eq(1)
        with m.Elif(addr_next == R_WPTRIG):   m.d.spi += sel.eq(2)
        with m.Elif(addr_next == R_MEASOFF):  m.d.spi += sel.eq(3)
        with m.Else():                        m.d.spi += sel.eq(4)
        load = Signal()                       # next falling edge starts a data byte
        m.d.spi += load.eq((bitcnt == 7) & ((phase == P_ALO) | (phase == P_DATA)))

        rdata = Signal(8)
        with m.Switch(sel):
            with m.Case(0): m.d.comb += rdata.eq(cap.rd_data)
            with m.Case(1): m.d.comb += rdata.eq(Cat(cap.armed, cap.triggered, cap.frozen))
            with m.Case(2): m.d.comb += rdata.eq(cap.wp_trig)
            with m.Case(3): m.d.comb += rdata.eq(ical.meas_offset[:8])
            with m.Default(): m.d.comb += rdata.eq(0xA5)

        # MISO: load a byte on the falling edge after a byte completes, shift after
        tx = Signal(8)
        with m.If(load):
            m.d.spi_n += tx.eq(rdata)
        with m.Else():
            m.d.spi_n += tx.eq(tx << 1)
        m.d.comb += self.miso.eq(tx[7])
        return m


# ─────────────────────────────────────────────────────────────────────────
def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    DEPTH = 256
    dut = Aw2Gateware(depth=DEPTH)
    T = 3

    async def xfer(ctx, byte_out):
        rxv = 0
        for i in range(8):
            ctx.set(dut.mosi, (byte_out >> (7 - i)) & 1)
            for _ in range(T): await ctx.tick()
            rxv = (rxv << 1) | ctx.get(dut.miso)
            ctx.set(dut.sck, 1)
            for _ in range(T): await ctx.tick()
            ctx.set(dut.sck, 0)
        return rxv

    async def frame(ctx, cmd, ah, al, data=(), reads=0):
        ctx.set(dut.cs_n, 0)
        for _ in range(T): await ctx.tick()
        await xfer(ctx, cmd); await xfer(ctx, ah); await xfer(ctx, al)
        for d in data: await xfer(ctx, d)
        got = [await xfer(ctx, 0xFF) for _ in range(reads)]
        ctx.set(dut.cs_n, 1)
        for _ in range(T): await ctx.tick()
        return got

    EDGE_AT = 300   # past the pre-trigger fill hold-off (256 - post 30 - 2 = 224 samples)
    def slice_at(i):
        base = 60 if i < EDGE_AT else 200
        phase = i & 1
        return (base + (6 if phase else 0)), phase   # B slice +6 mismatch

    res = {}
    async def tb(ctx):
        ctx.set(dut.cs_n, 1); ctx.set(dut.adc, 60)
        for _ in range(4): await ctx.tick()
        # configure trigger over SPI: level=128, hyst=8, edge=rising, post=30
        await frame(ctx, CMD_WRITE, 0x1C, 0x11, data=[128])   # level
        await frame(ctx, CMD_WRITE, 0x1C, 0x12, data=[8])     # hyst
        await frame(ctx, CMD_WRITE, 0x1C, 0x10, data=[0])     # edge=rising
        await frame(ctx, CMD_WRITE, 0x1C, 0x18, data=[30])    # post_delay
        # arm over SPI
        await frame(ctx, CMD_WRITE, 0x1C, 0x01, data=[1])
        # feed the interleaved ADC stream through the edge
        for i in range(EDGE_AT + 100):
            v, p = slice_at(i)
            ctx.set(dut.adc, v); ctx.set(dut.phase, p)
            await ctx.tick()
        # poll STATUS over SPI until frozen (bit2)
        status = 0
        for _ in range(4):
            status = (await frame(ctx, CMD_READ, 0x1C, 0x00, reads=1))[0]
            if status & 0b100: break
        res["status"] = status
        # read wp_trig + a window around it over SPI
        res["wp"] = (await frame(ctx, CMD_READ, 0x1C, 0x04, reads=1))[0]
        wp = res["wp"]
        res["win"] = await frame(ctx, CMD_READ, (wp - 3) >> 8, (wp - 3) & 0xFF, reads=8)

    s = Simulator(dut); s.add_clock(1e-8); s.add_testbench(tb); s.run()

    out("═"*70); out(" aw2_gateware — end-to-end over SPI-v2"); out("═"*70)
    st = res.get("status", 0); wp = res.get("wp"); win = res.get("win", [])
    ok_frozen = bool(st & 0b100)
    lat = InterleaveCal.LATENCY + 1 + 3   # front-end + clamp register + Schmitt/edge detect
    ok_wp     = wp is not None and abs(wp - (EDGE_AT + lat) % DEPTH) <= 2
    ok_win    = len(win) == 8 and win[0] < 128 and win[-1] > 128
    out(f"  SPI-configured trigger, armed over SPI")
    out(f"  STATUS after capture : 0b{st:03b} (armed/trig/frozen)  {'PASS' if ok_frozen else 'FAIL'}")
    out(f"  wp_trig via SPI      : {wp} (≈ edge {EDGE_AT}+{lat} mod {DEPTH})  {'PASS' if ok_wp else 'FAIL'}")
    out(f"  window via SPI burst : {win}")
    out(f"    (pre-low → post-high, interleave-corrected)          {'PASS' if ok_win else 'FAIL'}")

    vpath = os.path.join(os.path.dirname(__file__), "aw2_gateware.v")
    v = verilog.convert(Aw2Gateware(depth=DEPTH), name="aw2_gateware", ports=[
        dut.adc, dut.phase, dut.stb, dut.sck, dut.cs_n, dut.mosi, dut.miso])
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    allok = ok_frozen and ok_wp and ok_win
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
