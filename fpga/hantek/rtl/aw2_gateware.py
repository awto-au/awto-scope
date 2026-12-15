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
import math
import os
import re
import sys
from amaranth import Elaboratable, Module, Signal, Cat, Mux, signed, ClockDomain, ClockSignal, ResetSignal
from amaranth.sim import Simulator
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer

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
# byte-frontend (Diamond) variant only
R_PWM1L, R_PWM1H   = 0x1D10, 0x1D11   # CH1 offset PWM word (pin 3)
R_PWM2L, R_PWM2H   = 0x1D12, 0x1D13   # CH2 offset PWM word (stored, pin 2 not driven)
R_FAST             = 0x1D20           # bit0 FAST CH1 (pin 4), bit1 FAST CH2 (pin 99)
R_FORCE            = 0x1C08           # bit0: forced trigger (fires once the ring is full)
R_AWG_CTRL         = 0x1E20           # [0] run + DAC_PD low, [2:1] wave 0 sine 1 square 2 ramp 3 triangle,
                                      # [3] pin 60 level (role unconfirmed), [6:4] amplitude right-shift
R_AWG_FREQ         = 0x1E24           # 4 bytes LE; f = word * 125 MHz / 2^32
R_DBG_CNT          = 0x1F20           # 4 bytes LE: free-running sync-domain counter
R_DBG_ADC          = 0x1F24           # live raw adc_a, adc_b
R_DBG_SEEN         = 0x1F26           # a_ones, a_zeros, b_ones, b_zeros (bits ever seen 1 / 0)
R_DBG_WR           = 0x1F2A           # ring pair write addr (2 B LE), committed word count (2 B LE)
R_DBG_CTRL         = 0x1F2E           # bit0 clear seen-bits (level), bit1 counter test pattern replaces ADC
R_VER, R_PLL       = 0x1F08, 0x1F09   # version byte, bit0 = PLL lock
R_IDENT            = 0x1F10           # 4 bytes "AW2G"
IDENT = b"AW2G"


class Aw2Gateware(Elaboratable):
    def __init__(self, depth=256, frontend="sck"):
        # frontend "sck": fabric SPI slave on SCK (co-sim). "byte": byte-stream port in the
        # "bus" domain for an external SPI front-end (EFB on the 2D82), plus offset/FAST regs.
        assert frontend in ("sck", "byte")
        self.byte_mode = frontend == "byte"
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
        # byte frontend contract (all in the "bus" domain)
        self.frame_end   = Signal()        # in: pulse, frame done and front-end flushed (CS high)
        self.rx_valid    = Signal()        # in: pulse, rx_data holds a received byte
        self.rx_data     = Signal(8)
        self.tx_en       = Signal()        # out: frame is in a read data phase
        self.tx_data     = Signal(8)       # out: next byte to send, settled 2 bus clocks after rx_valid/tx_pop
        self.tx_pop      = Signal()        # in: pulse, tx_data was loaded into the transmitter
        self.pll_lock    = Signal()
        self.pwm_ch1     = Signal(); self.pwm_ch2 = Signal()
        self.fast_ch1    = Signal(); self.fast_ch2 = Signal()
        self.dac_d       = Signal(12, init=0x800); self.dac_pd = Signal(init=1); self.awg_mute = Signal()

    def ports(self):
        if self.byte_mode:
            return [self.adc_a, self.adc_b, self.stb, self.frame_end, self.rx_valid, self.rx_data,
                    self.tx_en, self.tx_data, self.tx_pop, self.pll_lock,
                    self.pwm_ch1, self.pwm_ch2, self.fast_ch1, self.fast_ch2,
                    self.dac_d, self.dac_pd, self.awg_mute,
                    *self.afe_ds, *self.afe_shcp, *self.afe_stcp,
                    ClockSignal("bus"), ResetSignal("bus")]
        return [self.adc_a, self.adc_b, self.stb, self.sck, self.cs_n, self.mosi, self.miso,
                *self.afe_ds, *self.afe_shcp, *self.afe_stcp]

    def elaborate(self, platform):
        m = Module()
        bm = self.byte_mode
        rdd = "bus" if bm else "spi"
        if bm:
            m.domains.bus = ClockDomain("bus")      # clock/reset come in as ports
        m.submodules.ical = ical = InterleaveCal()
        m.submodules.dec  = dec  = Decimate()
        m.submodules.cap  = cap  = ScopeCapture(depth=self.depth, rd_domain=rdd, split_mem=bm)

        # front-end: corrected B clamped to 8 bits from its sign and bit 8 (no carry chain)
        dbg_cnt = Signal(32); r_dbgc = Signal(2)
        seen = [Signal(8, name=n) for n in ("a_ones", "a_zeros", "b_ones", "b_zeros")]
        dbg_clr = Signal(); dbg_pat = Signal()
        m.d.sync += dbg_cnt.eq(dbg_cnt + 1)
        if bm:
            m.submodules.dbgc_sync = FFSynchronizer(r_dbgc, Cat(dbg_clr, dbg_pat), o_domain="sync")
            with m.If(dbg_clr):
                m.d.sync += [seen[0].eq(0), seen[1].eq(0), seen[2].eq(0), seen[3].eq(0)]
            with m.Else():
                m.d.sync += [seen[0].eq(seen[0] | self.adc_a), seen[1].eq(seen[1] | ~self.adc_a),
                             seen[2].eq(seen[2] | self.adc_b), seen[3].eq(seen[3] | ~self.adc_b)]
        m.d.comb += [ical.a.eq(Mux(dbg_pat, dbg_cnt[:8], self.adc_a)),
                     ical.b.eq(Mux(dbg_pat, ~dbg_cnt[:8], self.adc_b)), ical.stb.eq(self.stb)]
        cb = ical.out_b
        ca = Signal(8); cbc = Signal(8); cv = Signal()
        m.d.sync += [ca.eq(ical.out_a), cv.eq(ical.out_stb),
                     cbc.eq(Mux(cb[-1], 0, Mux(cb[8], 255, cb[:8])))]
        m.d.comb += [dec.a.eq(ca), dec.b.eq(cbc), dec.stb.eq(cv),
                     cap.a.eq(dec.out_a), cap.b.eq(dec.out_b), cap.stb.eq(dec.out_stb)]

        # config domain: registers written by the host, frame domain: per-frame state
        if bm:
            cfgd = frmd = "bus"
        else:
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
            cfgd, frmd = "spicfg", "spi"

        r_edge  = Signal(2)
        r_level = Signal(8, init=128)
        r_hyst  = Signal(8, init=4)
        r_post  = Signal(16, init=30)
        r_decim = Signal(4)
        arm_tgl = Signal()
        m.d.comb += [cap.trig_edge.eq(r_edge), cap.trig_level.eq(r_level),
                     cap.trig_hyst.eq(r_hyst), cap.post_delay.eq(r_post),
                     dec.log2.eq(r_decim)]

        # config-domain toggle -> 2-flop sync -> one-cycle pulse in sync
        def toggle_pulse(tgl):
            a1, a2, a3 = Signal(), Signal(), Signal()
            m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
            return a2 ^ a3
        m.d.comb += cap.arm.eq(toggle_pulse(arm_tgl))

        # AFE bytes: written in the config domain, shifted out by the fabric clock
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

        # byte-variant extras: offset PWMs, FAST selects, PLL lock, ident (all in "bus")
        r_pwm = [Signal(16, init=0x8000, name=f"r_pwm{c}") for c in (1, 2)]
        r_fast = Signal(2)
        r_force = Signal()
        r_awg = Signal(8); r_freq = Signal(32)
        m.d.comb += cap.force.eq(r_force)
        pll_s = Signal()
        if bm:
            m.submodules.pll_sync = FFSynchronizer(self.pll_lock, pll_s, o_domain="bus")
            # 16-bit phase counter, step 4 per bus clock (62.5 MHz -> 250 MHz count rate)
            pcnt = Signal(16)
            m.d.bus += pcnt.eq(pcnt + 4)
            m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0]), self.pwm_ch2.eq(pcnt >= r_pwm[1])]
            m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1])]
            # ── AWG: 32-bit DDS at the 125 MHz DAC clock; config is quasi-static (bus -> sync).
            # Pipelined (phase -> ROM index -> magnitude -> signed value -> scaled code) for timing.
            acc = Signal(32)
            run = r_awg[0]; wave = r_awg[1:3]; shift = r_awg[4:7]
            ph1 = Signal(8); idx1 = Signal(6)
            ph2 = Signal(8); ph3 = Signal(8); mag2 = Signal(11); mag3 = Signal(11)
            sv3 = Signal(signed(12))
            m.d.sync += acc.eq(Mux(run, acc + r_freq, 0))
            m.d.sync += [ph1.eq(acc[24:]), idx1.eq(Mux(acc[30], 63 - acc[24:30], acc[24:30]))]
            m.d.sync += [ph2.eq(ph1), ph3.eq(ph2), mag3.eq(mag2)]
            with m.Switch(idx1):
                for i in range(64):
                    with m.Case(i):
                        m.d.sync += mag2.eq(round(2047 * math.sin((i + 0.5) * math.pi / 128)))
            with m.Switch(wave):
                with m.Case(0): m.d.sync += sv3.eq(Mux(ph3[7], -mag3, mag3))
                with m.Case(1): m.d.sync += sv3.eq(Mux(ph3[7], -2047, 2047))
                with m.Case(2): m.d.sync += sv3.eq((ph3 - 128) << 4)
                with m.Case(3): m.d.sync += sv3.eq((Mux(ph3[7], ~ph3[:7], ph3[:7]) << 5) - 2048)
            m.d.sync += [self.dac_d.eq(Mux(run, 0x800 + (sv3 >> shift), 0x800)),
                         self.dac_pd.eq(~run), self.awg_mute.eq(r_awg[3])]

        def decode_write(a, data):
            """Register writes; a = address signal, data = byte, in the config domain."""
            with m.Switch(a):
                with m.Case(R_CTRL):    m.d[cfgd] += arm_tgl.eq(~arm_tgl)
                with m.Case(R_TEDGE):   m.d[cfgd] += r_edge.eq(data)
                with m.Case(R_TLEVEL):  m.d[cfgd] += r_level.eq(data)
                with m.Case(R_THYST):   m.d[cfgd] += r_hyst.eq(data)
                with m.Case(R_POSTDLY): m.d[cfgd] += r_post.eq(data)
                with m.Case(R_DECIM):   m.d[cfgd] += r_decim.eq(data)
                with m.Case(R_AFE1):
                    m.d[cfgd] += [afe_val[0].eq(data), afe_tgl[0].eq(~afe_tgl[0])]
                with m.Case(R_AFE2):
                    m.d[cfgd] += [afe_val[1].eq(data), afe_tgl[1].eq(~afe_tgl[1])]
                if bm:
                    with m.Case(R_PWM1L): m.d[cfgd] += r_pwm[0][:8].eq(data)
                    with m.Case(R_PWM1H): m.d[cfgd] += r_pwm[0][8:].eq(data)
                    with m.Case(R_PWM2L): m.d[cfgd] += r_pwm[1][:8].eq(data)
                    with m.Case(R_PWM2H): m.d[cfgd] += r_pwm[1][8:].eq(data)
                    with m.Case(R_FAST):  m.d[cfgd] += r_fast.eq(data)
                    with m.Case(R_FORCE): m.d[cfgd] += r_force.eq(data)
                    with m.Case(R_DBG_CTRL): m.d[cfgd] += r_dbgc.eq(data)
                    with m.Case(R_AWG_CTRL): m.d[cfgd] += r_awg.eq(data)
                    for i in range(4):
                        with m.Case(R_AWG_FREQ + i): m.d[cfgd] += r_freq[8 * i:8 * i + 8].eq(data)

        # Register reads are muxed and registered, so the load into the transmitter is a
        # 2:1 mux after the EBR's clock-to-out. Fabric-clock signals are sampled
        # asynchronously: read them while stable (status bits are independent; wp_trig
        # only changes while armed).
        is_ring = Signal(); reg_byte = Signal(8)
        def read_mux(a):
            m.d[frmd] += is_ring.eq(a < 0x1000)
            with m.If(a == R_STATUS):
                m.d[frmd] += reg_byte.eq(Cat(cap.armed, cap.triggered, cap.frozen))
            with m.Elif(a == R_WPTRIG):
                m.d[frmd] += reg_byte.eq(cap.wp_trig)
            with m.Elif(a == R_MEASOFF):
                m.d[frmd] += reg_byte.eq(ical.meas_offset[:8])
            if bm:
                with m.Elif(a == R_PWM1L): m.d[frmd] += reg_byte.eq(r_pwm[0][:8])
                with m.Elif(a == R_PWM1H): m.d[frmd] += reg_byte.eq(r_pwm[0][8:])
                with m.Elif(a == R_PWM2L): m.d[frmd] += reg_byte.eq(r_pwm[1][:8])
                with m.Elif(a == R_PWM2H): m.d[frmd] += reg_byte.eq(r_pwm[1][8:])
                with m.Elif(a == R_FAST):  m.d[frmd] += reg_byte.eq(r_fast)
                with m.Elif(a == R_FORCE): m.d[frmd] += reg_byte.eq(r_force)
                with m.Elif(a == R_DBG_CTRL): m.d[frmd] += reg_byte.eq(r_dbgc)
                for i in range(4):
                    with m.Elif(a == R_DBG_CNT + i): m.d[frmd] += reg_byte.eq(dbg_cnt[8 * i:8 * i + 8])
                with m.Elif(a == R_DBG_ADC):     m.d[frmd] += reg_byte.eq(self.adc_a)
                with m.Elif(a == R_DBG_ADC + 1): m.d[frmd] += reg_byte.eq(self.adc_b)
                for i in range(4):
                    with m.Elif(a == R_DBG_SEEN + i): m.d[frmd] += reg_byte.eq(seen[i])
                with m.Elif(a == R_DBG_WR):     m.d[frmd] += reg_byte.eq(cap.wr_dbg[:8])
                with m.Elif(a == R_DBG_WR + 1): m.d[frmd] += reg_byte.eq(cap.wr_dbg[8:])
                with m.Elif(a == R_DBG_WR + 2): m.d[frmd] += reg_byte.eq(cap.wcnt[:8])
                with m.Elif(a == R_DBG_WR + 3): m.d[frmd] += reg_byte.eq(cap.wcnt[8:])
                with m.Elif(a == R_AWG_CTRL): m.d[frmd] += reg_byte.eq(r_awg)
                for i in range(4):
                    with m.Elif(a == R_AWG_FREQ + i): m.d[frmd] += reg_byte.eq(r_freq[8 * i:8 * i + 8])
                with m.Elif(a == R_VER):   m.d[frmd] += reg_byte.eq(0x01)
                with m.Elif(a == R_PLL):   m.d[frmd] += reg_byte.eq(pll_s)
                for i, ch in enumerate(IDENT):
                    with m.Elif(a == R_IDENT + i): m.d[frmd] += reg_byte.eq(ch)
            with m.Else():
                m.d[frmd] += reg_byte.eq(0xA5)
        rdata = Signal(8)
        m.d.comb += rdata.eq(Mux(is_ring, cap.rd_data, reg_byte))

        if bm:
            # ── byte-stream protocol engine (bus domain) ──────────────────
            # Same [CMD][ADDR_HI][ADDR_LO][payload] grammar as the SCK slave. Read: the address
            # advances per byte the front-end loads (tx_pop); write: per byte received.
            phase = Signal(2); cmd = Signal(8); addr = Signal(16)
            with m.If(self.frame_end):
                m.d.bus += phase.eq(P_CMD)
            with m.Elif(self.rx_valid):
                with m.Switch(phase):
                    with m.Case(P_CMD):
                        m.d.bus += [cmd.eq(self.rx_data), phase.eq(P_AHI)]
                    with m.Case(P_AHI):
                        m.d.bus += [addr[8:].eq(self.rx_data), phase.eq(P_ALO)]
                    with m.Case(P_ALO):
                        m.d.bus += [addr[:8].eq(self.rx_data), phase.eq(P_DATA)]
                    with m.Case(P_DATA):
                        with m.If(cmd == CMD_WRITE):
                            decode_write(addr, self.rx_data)
                            m.d.bus += addr.eq(addr + 1)
            with m.If(self.tx_pop & (phase == P_DATA) & (cmd != CMD_WRITE)):
                m.d.bus += addr.eq(addr + 1)
            m.d.comb += [cap.rd_addr.eq(addr[:self.aw]), self.tx_data.eq(rdata),
                         self.tx_en.eq((phase == P_DATA) & (cmd != CMD_WRITE))]
            read_mux(addr)
            return m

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
                        decode_write(addr, recv)
                    m.d.comb += addr_next.eq(addr + 1)

        read_mux(addr_next)
        load = Signal()                       # next falling edge starts a data byte
        m.d.spi += load.eq((bitcnt == 7) & ((phase == P_ALO) | (phase == P_DATA)))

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


def simulate_byte():
    """Byte-frontend variant: drive the byte port like the EFB front-end does."""
    dut = Aw2Gateware(depth=256, frontend="byte")
    res = {}
    flags = {"go": False, "edge": 0}

    async def bus_tick(ctx, n=1):
        for _ in range(n): await ctx.tick("bus")

    async def send(ctx, b):
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await bus_tick(ctx); ctx.set(dut.rx_valid, 0); await bus_tick(ctx, 2)

    async def frame(ctx, cmd, addr, data=(), reads=0):
        for b in (cmd, addr >> 8, addr & 0xFF, *data): await send(ctx, b)
        got = []
        for _ in range(reads):
            await bus_tick(ctx, 3)                       # tx_data settles in 2
            assert ctx.get(dut.tx_en), "tx_en low in read phase"
            got.append(ctx.get(dut.tx_data))
            ctx.set(dut.tx_pop, 1); await bus_tick(ctx); ctx.set(dut.tx_pop, 0)
        ctx.set(dut.frame_end, 1); await bus_tick(ctx); ctx.set(dut.frame_end, 0)
        await bus_tick(ctx, 2)
        return got

    async def feeder(ctx):
        ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 66)
        while not flags.get("done"):
            if not flags["go"]:
                await ctx.tick(); continue
            edge_at = flags["edge"]
            for k in range(edge_at + 200):
                hi = 2 * k >= edge_at
                ctx.set(dut.adc_a, 200 if hi else 60); ctx.set(dut.adc_b, (200 if hi else 60) + 6)
                await ctx.tick()
            ctx.set(dut.adc_a, 60); ctx.set(dut.adc_b, 66)
            flags["go"] = False

    async def tb(ctx):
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
        await frame(ctx, CMD_WRITE, 0x1D20, data=[0x02])
        res["pwm"] = await frame(ctx, CMD_READ, 0x1D10, reads=4)
        res["fast"] = (ctx.get(dut.fast_ch1), ctx.get(dut.fast_ch2))
        # AWG: sine at word 0x01000000 (256 clocks/period), full scale; shift 2 afterwards
        await frame(ctx, CMD_WRITE, 0x1E24, data=[0, 0, 0, 1])
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x09])
        for wavectl in (0x09, 0x0B, 0x29):
            await frame(ctx, CMD_WRITE, 0x1E20, data=[wavectl])
            smp = []
            for _ in range(600):
                await ctx.tick(); smp.append(ctx.get(dut.dac_d))
            smp = smp[300:]
            res.setdefault("awg", []).append((wavectl, min(smp), max(smp), ctx.get(dut.dac_pd), ctx.get(dut.awg_mute)))
        res["awg_rb"] = await frame(ctx, CMD_READ, 0x1E20, reads=1) + await frame(ctx, CMD_READ, 0x1E24, reads=4)
        await frame(ctx, CMD_WRITE, 0x1E20, data=[0x00])
        await bus_tick(ctx, 4); await ctx.tick(); await ctx.tick()
        res["awg_off"] = (ctx.get(dut.dac_d), ctx.get(dut.dac_pd))
        # forced trigger on a flat input
        for reg, v in ((0x1C08, 1), (0x1C18, 30), (0x1C14, 0)):
            await frame(ctx, CMD_WRITE, reg, data=[v])
        await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
        await bus_tick(ctx, 200)
        res["force"] = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
        # debug regs: counter runs, raw ADC, seen-bits (after clear), ring write counters
        c1 = await frame(ctx, CMD_READ, 0x1F20, reads=2)
        await bus_tick(ctx, 30)
        c2 = await frame(ctx, CMD_READ, 0x1F20, reads=2)
        await frame(ctx, CMD_WRITE, 0x1F2E, data=[1])
        await bus_tick(ctx, 8)
        await frame(ctx, CMD_WRITE, 0x1F2E, data=[0])
        await bus_tick(ctx, 8)
        res["dbg"] = (c1 != c2, await frame(ctx, CMD_READ, 0x1F24, reads=2),
                      await frame(ctx, CMD_READ, 0x1F26, reads=4), await frame(ctx, CMD_READ, 0x1F2A, reads=4))
        res["ident"] = await frame(ctx, CMD_READ, 0x1F08, reads=2) + await frame(ctx, CMD_READ, 0x1F10, reads=4)
        await frame(ctx, CMD_WRITE, 0x1D00, data=[0x81])
        await bus_tick(ctx, 200)
        flags["done"] = True

    hc = [Hc595Model(), Hc595Model()]
    async def watch_595(ctx):
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_shcp[c], dut.afe_stcp[c])]
        async for _clk, _rst, *v in ctx.tick().sample(*sigs):
            for c in range(2):
                hc[c].step(*v[3 * c:3 * c + 3])

    s = Simulator(dut)
    s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
    s.add_testbench(tb); s.add_testbench(feeder); s.add_process(watch_595); s.run()
    caps = res.get("cap", [])
    ok_cap = len(caps) == 4 and all(bool(st & 0b100) and len(win) == 8 and max(win[:3]) < 128 and min(win[3:(4 if c == 3 else 8)]) > 128
                                    for c, st, wp, win in caps)
    ok_pwm = res.get("pwm") == [0x34, 0x12, 0x00, 0x80] and res.get("fast") == (0, 1)
    awg = res.get("awg", [])
    ok_awg = (len(awg) == 3 and awg[0][1:] == (1, 4095, 0, 1) and awg[1][1:] == (1, 4095, 0, 1)
              and awg[2][1] > 0x800 - 520 and awg[2][2] < 0x800 + 520
              and res.get("awg_rb") == [0x29, 0, 0, 0, 1] and res.get("awg_off") == (0x800, 1))
    ok_force = bool(res.get("force", 0) & 0b100)
    dbg = res.get("dbg", (False, [], [], []))
    ok_dbg = (dbg[0] and dbg[1] == [60, 66] and dbg[2] == [60, 195, 66, 189] and dbg[3][2] | dbg[3][3] != 0)
    ok_id = res.get("ident") == [0x01, 0x01, *b"AW2G"]
    ok_afe = hc[0].q == 0x81
    for name, ok, info in (("capture", ok_cap, [c[1:] for c in caps]), ("pwm/fast", ok_pwm, (res.get("pwm"), res.get("fast"))),
                           ("ver/pll/ident", ok_id, res.get("ident")), ("afe", ok_afe, hc[0].q)):
        print(f"  byte frontend {name:<14}: {info}  {'PASS' if ok else 'FAIL'}")
    for name, ok, info in (("awg", ok_awg, (awg, res.get("awg_rb"), res.get("awg_off"))),
                           ("forced trig", ok_force, res.get("force")), ("debug regs", ok_dbg, dbg)):
        print(f"  byte frontend {name:<14}: {info}  {'PASS' if ok else 'FAIL'}")
    return ok_cap and ok_pwm and ok_id and ok_afe and ok_awg and ok_force and ok_dbg


def emit_byte(path):
    d = Aw2Gateware(depth=256, frontend="byte")
    v = verilog.convert(d, name="aw2_gateware", ports=d.ports())
    # zero-init blocks of the ring memories stop LSE inferring EBR; EBR powers up zero anyway
    v = re.sub(r"  initial begin\n(?:    \w+\[\d+\] = \d+'h0+;\n)+  end\n", "", v)
    with open(path, "w") as fh: fh.write(v)
    print(f"emitted byte-frontend aw2_gateware -> {path} ({v.count(chr(10))} lines)")


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--byte-sim", action="store_true", help="self-test the byte-frontend variant only")
    ap.add_argument("--emit-byte", metavar="PATH", help="emit the byte-frontend Verilog (Diamond build) and exit")
    a = ap.parse_args()
    if a.emit_byte:
        emit_byte(a.emit_byte); raise SystemExit(0)
    if a.byte_sim:
        raise SystemExit(0 if simulate_byte() else 1)
    raise SystemExit(0 if simulate() else 1)
