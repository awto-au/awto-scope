#!/usr/bin/env python3
"""aw2_gateware — front-end + capture + SPI-v2, end-to-end.

Integrates the redesign spine into one synthesizable module and drives the whole
flow over SPI-v2:

    ADC pair (A, B) → interleave-cal → clamp → decimate → capture core (trigger+freeze)
                                                          ↕ SPI-v2 register bridge
    STM32:  config trigger → arm → poll status → read wp_trig → read window

- Fabric clock = ADC encode clock (125 MHz); one A/B sample pair per clock = 250 MSa/s (#227).

The end-to-end sim bit-bangs real SPI transactions (mode-0) to arm the scope,
feeds A/B sample pairs with a rising edge, polls the status register,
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
from decimate import Decimate
from afe_shift import AfeShift, Hc595Model

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "aw2_gateware.log")

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
# register map (SPI-v2, see fpga-spi-v2.md)
R_STATUS, R_CTRL   = 0x1C00, 0x1C01
R_WPTRIG           = 0x1C04
R_TEDGE, R_TLEVEL, R_THYST = 0x1C10, 0x1C11, 0x1C12
R_DECIM            = 0x1C14           # [3:0] log2 decimation
R_POSTDLY          = 0x1C18
R_MEASOFF          = 0x1F04
R_AFE1, R_AFE2     = 0x1D00, 0x1D01   # CH1/CH2 front-end byte -> U1/U7 74HC595


class Aw2Gateware(Elaboratable):
    def __init__(self, depth=256):
        self.depth = depth
        self.aw = (depth - 1).bit_length()
        # AD9288 slices: one pair per fabric clock, A = the earlier sample
        self.adc_a = Signal(8)
        self.adc_b = Signal(8)
        self.stb   = Signal(init=1)
        # SPI-v2
        self.sck = Signal(); self.cs_n = Signal(); self.mosi = Signal(); self.miso = Signal()
        # AFE shift registers: U1 (CH1, FPGA pins 62/63/64), U7 (CH2, pins 8/9/10)
        self.afe_ds = [Signal(name=f"afe{c}_ds") for c in (1, 2)]
        self.afe_shcp = [Signal(name=f"afe{c}_shcp") for c in (1, 2)]
        self.afe_stcp = [Signal(name=f"afe{c}_stcp") for c in (1, 2)]

    def ports(self):
        return [self.adc_a, self.adc_b, self.stb, self.sck, self.cs_n, self.mosi, self.miso,
                *self.afe_ds, *self.afe_shcp, *self.afe_stcp]

    def elaborate(self, platform):
        m = Module()
        m.submodules.ical = ical = InterleaveCal()
        m.submodules.dec  = dec  = Decimate()
        m.submodules.cap  = cap  = ScopeCapture(depth=self.depth, rd_domain="spi")

        # front-end: corrected B clamped to 8 bits from its sign and bit 8 (no carry chain)
        m.d.comb += [ical.a.eq(self.adc_a), ical.b.eq(self.adc_b), ical.stb.eq(self.stb)]
        cb = ical.out_b
        ca = Signal(8); cbc = Signal(8); cv = Signal()
        m.d.sync += [ca.eq(ical.out_a), cv.eq(ical.out_stb),
                     cbc.eq(Mux(cb[-1], 0, Mux(cb[8], 255, cb[:8])))]
        m.d.comb += [dec.a.eq(ca), dec.b.eq(cbc), dec.stb.eq(cv),
                     cap.a.eq(dec.out_a), cap.b.eq(dec.out_b), cap.stb.eq(dec.out_stb)]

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
        r_decim = Signal(4)
        arm_tgl = Signal()
        m.d.comb += [cap.trig_edge.eq(r_edge), cap.trig_level.eq(r_level),
                     cap.trig_hyst.eq(r_hyst), cap.post_delay.eq(r_post),
                     dec.log2.eq(r_decim)]

        # SCK-domain toggle -> 2-flop sync -> one-cycle pulse in sync
        def toggle_pulse(tgl):
            a1, a2, a3 = Signal(), Signal(), Signal()
            m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
            return a2 ^ a3
        m.d.comb += cap.arm.eq(toggle_pulse(arm_tgl))

        # AFE bytes: written in the SCK domain, shifted out by the fabric clock
        afe_val = [Signal(8, name=f"afe{c}_val") for c in (1, 2)]
        afe_tgl = [Signal(name=f"afe{c}_tgl") for c in (1, 2)]
        for c in range(2):
            sh = AfeShift(div=4)
            m.submodules[f"afe{c + 1}"] = sh
            pend = Signal(name=f"afe{c + 1}_pend")
            with m.If(toggle_pulse(afe_tgl[c])):
                m.d.sync += pend.eq(1)
            with m.Elif(pend & ~sh.busy):
                m.d.sync += pend.eq(0)
            m.d.comb += [sh.value.eq(afe_val[c]), sh.go.eq(pend & ~sh.busy),
                         self.afe_ds[c].eq(sh.ds), self.afe_shcp[c].eq(sh.shcp),
                         self.afe_stcp[c].eq(sh.stcp)]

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
                            with m.Case(R_DECIM):   m.d.spicfg += r_decim.eq(recv)
                            with m.Case(R_AFE1):
                                m.d.spicfg += [afe_val[0].eq(recv), afe_tgl[0].eq(~afe_tgl[0])]
                            with m.Case(R_AFE2):
                                m.d.spicfg += [afe_val[1].eq(recv), afe_tgl[1].eq(~afe_tgl[1])]
                    m.d.comb += addr_next.eq(addr + 1)

        # Register reads are muxed and registered at the rising edge, so the falling-edge
        # load is a 2:1 mux after the EBR's clock-to-out. Registers are sampled
        # asynchronously: read them while stable (status bits are independent; wp_trig
        # only changes while armed).
        is_ring = Signal(); reg_byte = Signal(8)
        m.d.spi += is_ring.eq(addr_next < 0x1000)
        with m.If(addr_next == R_STATUS):
            m.d.spi += reg_byte.eq(Cat(cap.armed, cap.triggered, cap.frozen))
        with m.Elif(addr_next == R_WPTRIG):
            m.d.spi += reg_byte.eq(cap.wp_trig)
        with m.Elif(addr_next == R_MEASOFF):
            m.d.spi += reg_byte.eq(ical.meas_offset[:8])
        with m.Else():
            m.d.spi += reg_byte.eq(0xA5)
        load = Signal()                       # next falling edge starts a data byte
        m.d.spi += load.eq((bitcnt == 7) & ((phase == P_ALO) | (phase == P_DATA)))
        rdata = Signal(8)
        m.d.comb += rdata.eq(Mux(is_ring, cap.rd_data, reg_byte))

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

    DECIMS = (0, 2)                     # log2 decimation per capture
    res = {}
    async def tb(ctx):
        ctx.set(dut.cs_n, 1); ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 66)
        for _ in range(4): await ctx.tick()
        # configure trigger over SPI: level=128, hyst=8, edge=rising, post=30
        await frame(ctx, CMD_WRITE, 0x1C, 0x11, data=[128])   # level
        await frame(ctx, CMD_WRITE, 0x1C, 0x12, data=[8])     # hyst
        await frame(ctx, CMD_WRITE, 0x1C, 0x10, data=[0])     # edge=rising
        await frame(ctx, CMD_WRITE, 0x1C, 0x18, data=[30])    # post_delay
        for d in DECIMS:
            await frame(ctx, CMD_WRITE, 0x1C, 0x14, data=[d])
            ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 66)
            await frame(ctx, CMD_WRITE, 0x1C, 0x01, data=[1])  # arm
            # step past the fill hold-off (256 - post 30 - 2 = 224 kept samples); B slice +6
            edge_at = 300 << d
            for k in range(edge_at):
                base = [60 if 2 * k + j < edge_at else 200 for j in (0, 1)]
                ctx.set(dut.adc_a, base[0]); ctx.set(dut.adc_b, base[1] + 6)
                await ctx.tick()
            status = 0
            for _ in range(4):                          # poll STATUS until frozen (bit2)
                status = (await frame(ctx, CMD_READ, 0x1C, 0x00, reads=1))[0]
                if status & 0b100: break
            wp = (await frame(ctx, CMD_READ, 0x1C, 0x04, reads=1))[0]
            win = await frame(ctx, CMD_READ, (wp - 3) >> 8, (wp - 3) & 0xFF, reads=8)
            res[d] = (status, wp, win)
        # AFE bytes over SPI -> the two 74HC595s
        await frame(ctx, CMD_WRITE, 0x1D, 0x00, data=[0x81])  # CH1 10 mV/div, low-range coil
        await frame(ctx, CMD_WRITE, 0x1D, 0x01, data=[0x68])  # CH2 10 V/div, high-range coil
        for _ in range(100): await ctx.tick()               # one shift = 72 clocks at div=4

    hc = [Hc595Model(), Hc595Model()]
    async def watch_595(ctx):
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_shcp[c], dut.afe_stcp[c])]
        async for _clk, _rst, *v in ctx.tick().sample(*sigs):
            for c in range(2):
                hc[c].step(*v[3 * c:3 * c + 3])

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.add_process(watch_595); s.run()

    out("═"*70); out(" aw2_gateware — end-to-end over SPI-v2"); out("═"*70)
    ok_cap = True
    for d in DECIMS:
        st, wp, win = res.get(d, (0, None, []))
        # frozen; window[3] = wp_trig = first sample past the level
        ok = bool(st & 0b100) and len(win) == 8 and max(win[:3]) < 128 and min(win[3:]) > 128
        ok_cap &= ok
        out(f"  decim 2^{d}: STATUS 0b{st:03b}, wp_trig {wp}, window {win}  {'PASS' if ok else 'FAIL'}")
    out("    (frozen; window[3] = wp_trig = first sample past the level, B offset corrected)")

    vpath = os.path.join(os.path.dirname(__file__), "aw2_gateware.v")
    d2 = Aw2Gateware(depth=DEPTH)
    v = verilog.convert(d2, name="aw2_gateware", ports=d2.ports())
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    ok_afe = hc[0].q == 0x81 and hc[1].q == 0x68
    out(f"  AFE via SPI -> 595s  : U1 0x{hc[0].q or 0:02X}, U7 0x{hc[1].q or 0:02X} (want 0x81, 0x68)  {'PASS' if ok_afe else 'FAIL'}")
    allok = ok_cap and ok_afe
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
