#!/usr/bin/env python3
"""aw2_gateware — front-end + capture + SPI-v2, end-to-end.

Integrates the redesign spine into one synthesizable module and drives the whole
flow over SPI-v2:

    ADC pair (A, B) → decimate (SAMPLE / MINMAX) → capture core (trigger+freeze)
                                                          ↕ SPI-v2 register bridge
    STM32:  config trigger → arm → poll status → read wp_trig → read window

- Fabric clock = ADC encode clock (125 MHz); one A/B sample pair per clock = 250 MSa/s (#227).

The end-to-end sim bit-bangs real SPI transactions (mode-0) to arm the scope,
feeds A/B sample pairs with a rising edge, polls the status register,
then reads back wp_trig and the frozen window — proving the full stack.

Amaranth, self-checked, emits aw2_gateware.v. Reuses ScopeCapture. The A/B offset balance is done by the MCU (awto-2000#316).
"""
import os
import re
import sys
from amaranth import Elaboratable, Instance, Module, Signal, Cat, Const, Mux, signed, ClockDomain, ClockSignal, ResetSignal
from amaranth.sim import Simulator
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer
from amaranth.lib.memory import Memory

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from scope_capture import ScopeCapture
from decimate import Decimate
from afe_shift import AfeShift, Hc595Model

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "aw2_gateware.log")

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
# register map (SPI-v2, see fpga-spi-v2.md)
R_STATUS, R_CTRL   = 0x1C00, 0x1C01
R_WPTRIG           = 0x1C04           # wp_trig [7:0]; [12:8] at +1 (version >= 5)
R_TEDGE, R_TLEVEL, R_THYST = 0x1C10, 0x1C11, 0x1C12
R_DECIM            = 0x1C14           # [3:0] log2 decimation, [4] MINMAX (min/max pair per window), see decimate.py,
                                      # [6] dual: a = CH1, b = CH2 (awto-2000#338), [7] dual trigger channel (0 = a, 1 = b),
                                      # [5] digital mode (run-length words in the ring, decimation 0), see scope_capture.py
R_POSTDLY          = 0x1C18           # post [7:0]; [12:8] at 0x1C19 (version >= 5)
R_FILL             = 0x1C1A           # pre-trigger fill + post, ring bytes [7:0]; +1: [4:0] high, bit 7 enable (version >= 6); off = whole ring
R_AFE1, R_AFE2     = 0x1D00, 0x1D01   # CH1/CH2 front-end byte -> U7/U1 74HC595
R_AFE_DIV          = 0x1D02           # shift step = value + 1 fabric clocks (default 31)
AFE_DIV_INIT       = 31
# byte-frontend (Diamond) variant only
R_PWM1L, R_PWM1H   = 0x1D10, 0x1D11   # CH1 offset PWM word (pin 3)
R_PWM2L, R_PWM2H   = 0x1D12, 0x1D13   # CH2 offset PWM word (pin 2, drive enabled by R_FAST bit 2)
R_FAST             = 0x1D20           # bit0 FAST CH1 (pin 4), bit1 FAST CH2 (pin 99), bit2 drive CH2 offset PWM (pin 2)
R_FORCE            = 0x1C08           # bit0: forced trigger (fires once the ring is full)
R_AWG_CTRL         = 0x1E20           # [0] run + DAC_PD low, [3] pin 60 level (role unconfirmed),
                                      # [5:4] pin 61: 0 low, 3 high, 1/2 125 MHz clock
R_AWG_FREQ         = 0x1E24           # 4 bytes LE; f = word * 125 MHz / 2^32
R_AWG_TAB          = 0x2000           # AWG table, write-only: sample i at +2i (low byte) and +2i+1 (bits [11:8]), committed on the odd byte
AWG_PTS            = 512              # one period of final DAC codes (12 bit), played by the phase counter
R_VER, R_PLL       = 0x1F08, 0x1F09   # version byte, bit0 = PLL lock
RING_END           = 0x1800           # ring reads below this address (6144 B); registers from 0x1C00
R_IDENT            = 0x1F10           # 4 bytes "AW2G"
IDENT = b"AW2G"
VERSION = 9        # 9 STATUS bit 6 = DAC_PD pad readback (AWG board present, as stock); 8 dual-channel capture (R_DECIM [7:6]);  2 MINMAX decimation; 3 no on-chip interleave cal (MCU balances A/B); 4 digital mode; 5 ring 6144 B; 6 pre-fill reg; 7 AWG plays an MCU-written 512 x 12 table
RING_DEPTH = 6144  # byte-frontend ring: 4 x 1024 B + 2 x 512 x 16 bit = 6 EBR (the AWG table is the 7th)
POST_BITS = 13
AWG_MEM = "awg_init.mem"    # pmi_ram_dp init file (mid-scale), written next to the emitted Verilog


class Aw2Gateware(Elaboratable):
    def __init__(self, depth=256, frontend="sck", ram_pmi=False):
        # frontend "sck": fabric SPI slave on SCK (co-sim). "byte": byte-stream port in the
        # "bus" domain for an external SPI front-end (EFB on the 2D82), plus offset/FAST regs.
        assert frontend in ("sck", "byte")
        self.byte_mode = frontend == "byte"
        self.ram_pmi = ram_pmi      # Diamond build: AWG table as pmi_ram_dp with its output register (EBR clock-to-out misses 8 ns otherwise)
        self.depth = depth
        self.aw = (depth - 1).bit_length()
        # AD9288 slices: one pair per fabric clock, A = the earlier sample
        self.adc_a = Signal(8)
        self.adc_b = Signal(8)
        self.stb   = Signal(init=1)
        # SPI-v2
        self.sck = Signal(); self.cs_n = Signal(); self.mosi = Signal(); self.miso = Signal()
        # AFE 595s: index 0 = U1 (CH2, pins 62/63/64), 1 = U7 (CH1, pins 8/9/10); DS/SRCLK/RCLK
        self.afe_ds = [Signal(name=f"u{c}_ds") for c in (1, 7)]
        self.afe_sclk = [Signal(name=f"u{c}_srclk") for c in (1, 7)]
        self.afe_latch = [Signal(name=f"u{c}_rclk", init=1) for c in (1, 7)]
        # byte frontend contract (all in the "bus" domain)
        self.frame_end   = Signal()        # in: pulse, frame done and front-end flushed (CS high)
        self.rx_valid    = Signal()        # in: pulse, rx_data holds a received byte
        self.rx_data     = Signal(8)
        self.tx_en       = Signal()        # out: frame is in a read data phase
        self.tx_data     = Signal(8)       # out: next byte to send, settled 2 bus clocks after rx_valid/tx_pop
        self.tx_pop      = Signal()        # in: pulse, tx_data was loaded into the transmitter
        self.pll_lock    = Signal()
        self.pwm_ch1     = Signal(); self.pwm_ch2 = Signal(); self.pwm2_oe = Signal()
        self.fast_ch1    = Signal(); self.fast_ch2 = Signal()
        self.dac_d       = Signal(12, init=0x800); self.awg_mute = Signal()
        self.dac_pd_oe = Signal(); self.dac_pd_in = Signal()   # DAC_PD pad (pin 35): drives 0 while the AWG runs, else Z and read back
        self.p61         = Signal(2)

    def ports(self):
        if self.byte_mode:
            return [self.adc_a, self.adc_b, self.stb, self.frame_end, self.rx_valid, self.rx_data,
                    self.tx_en, self.tx_data, self.tx_pop, self.pll_lock,
                    self.pwm_ch1, self.pwm_ch2, self.pwm2_oe, self.fast_ch1, self.fast_ch2,
                    self.dac_d, self.dac_pd_oe, self.dac_pd_in, self.awg_mute, self.p61,
                    *self.afe_ds, *self.afe_sclk, *self.afe_latch,
                    ClockSignal("bus"), ResetSignal("bus")]
        return [self.adc_a, self.adc_b, self.stb, self.sck, self.cs_n, self.mosi, self.miso,
                *self.afe_ds, *self.afe_sclk, *self.afe_latch]

    def elaborate(self, platform):
        m = Module()
        bm = self.byte_mode
        rdd = "bus" if bm else "spi"
        if bm:
            m.domains.bus = ClockDomain("bus")      # clock/reset come in as ports
        m.submodules.dec  = dec  = Decimate()
        m.submodules.cap  = cap  = ScopeCapture(depth=self.depth, rd_domain=rdd, split_mem=bm, pbits=POST_BITS if bm else 8)

        m.d.comb += [dec.a.eq(self.adc_a), dec.b.eq(self.adc_b), dec.stb.eq(self.stb),
                     cap.a.eq(dec.out_a), cap.b.eq(dec.out_b), cap.stb.eq(dec.out_stb), cap.sec.eq(dec.out_sec)]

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
        r_post  = Signal(POST_BITS if bm else 8, init=30)
        r_decim = Signal(8)
        r_fill  = Signal(POST_BITS if bm else 8); r_fill_en = Signal()
        arm_tgl = Signal()
        m.d.comb += [cap.trig_edge.eq(r_edge), cap.trig_level.eq(r_level),
                     cap.trig_hyst.eq(r_hyst), cap.post_delay.eq(r_post),
                     dec.log2.eq(r_decim[:4]), dec.minmax.eq(r_decim[4]), cap.dig.eq(r_decim[5]),
                     dec.dual.eq(r_decim[6]), cap.dual.eq(r_decim[6]), cap.tsel.eq(r_decim[7]),
                     cap.fill_len.eq(r_fill), cap.fill_len_en.eq(r_fill_en)]

        # config-domain toggle -> 2-flop sync -> one-cycle pulse in sync
        def toggle_pulse(tgl):
            a1, a2, a3 = Signal(), Signal(), Signal()
            m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
            return a2 ^ a3
        m.d.comb += cap.arm.eq(toggle_pulse(arm_tgl))

        # AFE bytes: written in the config domain, shifted out by the fabric clock
        afe_val = [Signal(8, name=f"u{c}_val") for c in (1, 7)]
        afe_tgl = [Signal(name=f"u{c}_tgl") for c in (1, 7)]
        r_afe_div = Signal(8, init=AFE_DIV_INIT)
        pre = Signal(8); afe_step = Signal(init=1)
        m.d.sync += [pre.eq(Mux(afe_step, r_afe_div, pre - 1)),
                     afe_step.eq(Mux(afe_step, r_afe_div == 0, pre == 1))]   # registered: (pre == 0) of the next cycle
        for c in range(2):
            sh = AfeShift()
            m.submodules[f"u{(1, 7)[c]}"] = sh
            m.d.comb += [sh.step.eq(afe_step)]
            pend = Signal(name=f"u{(1, 7)[c]}_pend")
            with m.If(toggle_pulse(afe_tgl[c])):
                m.d.sync += pend.eq(1)
            with m.Elif(pend & ~sh.busy):
                m.d.sync += pend.eq(0)
            m.d.comb += [sh.value.eq(afe_val[c]), sh.go.eq(pend & ~sh.busy),
                         self.afe_ds[c].eq(sh.ds), self.afe_sclk[c].eq(sh.sclk),
                         self.afe_latch[c].eq(sh.latch)]

        # byte-variant extras: offset PWMs, FAST selects, PLL lock, ident (all in "bus")
        r_pwm = [Signal(16, init=0x8000, name=f"r_pwm{c}") for c in (1, 2)]
        r_fast = Signal(3)
        r_force = Signal()
        r_awg = Signal(8); r_freq = Signal(32)
        aw_lo = Signal(8, reset_less=True); aw_we = Signal(); aw_addr = Signal(9); aw_data = Signal(12)
        m.d.comb += cap.force.eq(r_force)
        pll_s = Signal(); pd_rb = Signal()
        if bm:
            m.submodules.pll_sync = FFSynchronizer(self.pll_lock, pll_s, o_domain="bus")
            m.submodules.pd_sync = FFSynchronizer(self.dac_pd_in, pd_rb, o_domain="bus")
            # 16-bit phase counter, step 4 per bus clock (62.5 MHz -> 250 MHz count rate)
            pcnt = Signal(16)
            m.d.bus += pcnt.eq(pcnt + 4)
            m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0]), self.pwm_ch2.eq(pcnt >= r_pwm[1])]
            m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1]), self.pwm2_oe.eq(r_fast[2])]
            # ── AWG: 32-bit DDS phase counter at the 125 MHz DAC clock indexes an MCU-written table of
            # final DAC codes (amplitude and offset are baked in); config is quasi-static (bus -> sync).
            acc = Signal(32)
            run = r_awg[0]
            # 2 x 16 bit with a registered carry: the high half trails by one clock (bus -> sync path of the adder is short)
            acc_c = Signal()
            m.d.sync += [Cat(acc[:16], acc_c).eq(Mux(run, acc[:16] + r_freq[:16], 0)),
                         acc[16:].eq(Mux(run, acc[16:] + r_freq[16:] + acc_c, 0))]
            q = Signal(12)
            if self.ram_pmi:   # address register + output register in the EBR: Q is 2 clocks after the address
                m.submodules.awg_ram = Instance(
                    "pmi_ram_dp", p_pmi_wr_addr_depth=AWG_PTS, p_pmi_wr_addr_width=9, p_pmi_wr_data_width=12,
                    p_pmi_rd_addr_depth=AWG_PTS, p_pmi_rd_addr_width=9, p_pmi_rd_data_width=12, p_pmi_regmode="reg",
                    p_pmi_gsr="disable", p_pmi_resetmode="sync", p_pmi_optimization="speed", p_pmi_init_file=AWG_MEM,
                    p_pmi_init_file_format="hex", p_pmi_family="XO2", p_module_type="pmi_ram_dp",
                    i_Data=aw_data, i_WrAddress=aw_addr, i_RdAddress=acc[23:], i_WrClock=ClockSignal("bus"),
                    i_RdClock=ClockSignal("sync"), i_WrClockEn=Const(1), i_RdClockEn=Const(1), i_WE=aw_we,
                    i_Reset=Const(0), o_Q=q)
            else:
                tab = Memory(shape=12, depth=AWG_PTS, init=[0x800] * AWG_PTS)
                m.submodules.awg_ram = tab
                wp = tab.write_port(domain="bus"); rp = tab.read_port(domain="sync")
                q1 = Signal(12)
                m.d.comb += [wp.addr.eq(aw_addr), wp.data.eq(aw_data), wp.en.eq(aw_we), rp.addr.eq(acc[23:])]
                m.d.sync += [q1.eq(rp.data), q.eq(q1)]
            m.d.sync += [self.dac_d.eq(q), self.dac_pd_oe.eq(run), self.awg_mute.eq(r_awg[3]), self.p61.eq(r_awg[4:6])]

        def paged(a, entries, act):
            """Two-level decode (page byte, then low byte): shares the page compare."""
            with m.Switch(a[8:]):
                for pg in sorted({ad >> 8 for ad, _ in entries}):
                    with m.Case(pg):
                        with m.Switch(a[:8]):
                            for ad, v in entries:
                                if ad >> 8 == pg:
                                    with m.Case(ad & 0xFF): act(v)

        def decode_write(a, data):
            """Register writes; a = address signal, data = byte, in the config domain."""
            w = [(R_CTRL, [arm_tgl.eq(~arm_tgl)]), (R_TEDGE, [r_edge.eq(data)]),
                 (R_TLEVEL, [r_level.eq(data)]), (R_THYST, [r_hyst.eq(data)]),
                 (R_POSTDLY, [r_post[:8].eq(data)]), (R_DECIM, [r_decim.eq(data)]),
                 (R_AFE1, [afe_val[1].eq(data), afe_tgl[1].eq(~afe_tgl[1])]),
                 (R_AFE2, [afe_val[0].eq(data), afe_tgl[0].eq(~afe_tgl[0])]),
                 (R_AFE_DIV, [r_afe_div.eq(data)])]
            if bm:
                w += [(R_PWM1L, [r_pwm[0][:8].eq(data)]), (R_PWM1H, [r_pwm[0][8:].eq(data)]),
                      (R_PWM2L, [r_pwm[1][:8].eq(data)]), (R_PWM2H, [r_pwm[1][8:].eq(data)]),
                      (R_FAST, [r_fast.eq(data)]), (R_FORCE, [r_force.eq(data)]),
                      (R_AWG_CTRL, [r_awg.eq(data)])]
                w += [(R_POSTDLY + 1, [r_post[8:].eq(data)]),
                      (R_FILL, [r_fill[:8].eq(data)]), (R_FILL + 1, [r_fill[8:].eq(data[:POST_BITS - 8]), r_fill_en.eq(data[7])])]
                w += [(R_AWG_FREQ + i, [r_freq[8 * i:8 * i + 8].eq(data)]) for i in range(4)]
            def do(v):
                m.d[cfgd] += v
            paged(a, w, do)

        # Only status, version, ident and the ring are readable; config registers are write-only
        # (the MCU keeps its own copy). Reads are muxed and registered. Fabric-clock signals are
        # sampled asynchronously: read them while stable (wp_trig only changes while armed).
        is_ring = Signal(); reg_byte = Signal(8)
        def read_mux(a):
            m.d[frmd] += is_ring.eq(a < RING_END if bm else a[12:] == 0)
            m.d[frmd] += reg_byte.eq(0xA5)
            r = [(R_STATUS, Cat(cap.armed, cap.triggered, cap.frozen)), (R_WPTRIG, cap.wp_trig),
                 (0x1FFF, 0xA5)]
            if bm:
                r[0] = (R_STATUS, Cat(cap.armed, cap.triggered, cap.frozen, Const(0, 3), pd_rb))   # bit 6 = DAC_PD pad readback
                r += [(R_WPTRIG + 1, cap.wp_trig[8:]), (R_VER, VERSION), (R_PLL, pll_s)]
                r += [(R_IDENT + i, ch) for i, ch in enumerate(IDENT)]
            def do(v):
                m.d[frmd] += reg_byte.eq(v)
            paged(a, r, do)
        rdata = Signal(8)
        m.d.comb += rdata.eq(Mux(is_ring, cap.rd_data, reg_byte))

        if bm:
            # ── byte-stream protocol engine (bus domain) ──────────────────
            # Same [CMD][ADDR_HI][ADDR_LO][payload] grammar as the SCK slave. Read: the address
            # advances per byte the front-end loads (tx_pop); write: per byte received.
            phase = Signal(2); is_wr = Signal(); addr = Signal(16)
            with m.If(self.frame_end):
                m.d.bus += phase.eq(P_CMD)
            with m.Elif(self.rx_valid):
                with m.Switch(phase):
                    with m.Case(P_CMD):
                        m.d.bus += [is_wr.eq(self.rx_data == CMD_WRITE), phase.eq(P_AHI)]
                    with m.Case(P_AHI):
                        m.d.bus += [addr[8:].eq(self.rx_data), phase.eq(P_ALO)]
                    with m.Case(P_ALO):
                        m.d.bus += [addr[:8].eq(self.rx_data), phase.eq(P_DATA)]
                    with m.Case(P_DATA):
                        with m.If(is_wr):
                            decode_write(addr, self.rx_data)
                            with m.If(addr[10:] == R_AWG_TAB >> 10):     # AWG table: low byte held, commit on the odd byte
                                with m.If(~addr[0]):
                                    m.d.bus += aw_lo.eq(self.rx_data)
                                with m.Else():
                                    m.d.comb += aw_we.eq(1)
                            m.d.bus += addr[:8].eq(addr[:8] + 1)
            with m.If(self.tx_pop & (phase == P_DATA) & ~is_wr):
                m.d.bus += addr[:8].eq(addr[:8] + 1)      # bursts never cross a 256-byte page
            m.d.comb += [cap.rd_addr.eq(addr[:self.aw]), self.tx_data.eq(rdata),
                         self.tx_en.eq((phase == P_DATA) & ~is_wr)]
            m.d.comb += [aw_addr.eq(addr[1:10]), aw_data.eq(Cat(aw_lo, self.rx_data[:4]))]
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

    hc = [Hc595Model(), Hc595Model()]
    async def watch_595(ctx):
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_sclk[c], dut.afe_latch[c])]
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
        await frame(ctx, CMD_WRITE, 0x1D12, data=[0xCD, 0xAB])
        await frame(ctx, CMD_WRITE, 0x1D20, data=[0x06])
        res["cfgrd"] = await frame(ctx, CMD_READ, 0x1D10, reads=2) + await frame(ctx, CMD_READ, 0x1E20, reads=1)   # write-only: 0xA5
        res["fast"] = (ctx.get(dut.fast_ch1), ctx.get(dut.fast_ch2), ctx.get(dut.pwm2_oe))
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

    hc = [Hc595Model(), Hc595Model()]
    async def watch_595(ctx):
        sigs = [x for c in range(2) for x in (dut.afe_ds[c], dut.afe_sclk[c], dut.afe_latch[c])]
        async for _clk, _rst, *v in ctx.tick().sample(*sigs):
            for c in range(2):
                hc[c].step(*v[3 * c:3 * c + 3])

    s = Simulator(dut)
    s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
    s.add_testbench(tb); s.add_testbench(feeder); s.add_process(watch_595); s.run()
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
    dgr = res.get("dgring", [])
    if dgr:
        o = (res["dgwp"] + 4 + 2) % 256            # oldest ring byte: wp_trig + post + 2
        dgr = dgr[o:] + dgr[:o]
    dg_bits = []
    for k in range(0, len(dgr) - 1, 2):
        w = dgr[k] | dgr[k + 1] << 8
        dg_bits += [w >> 14 & 1, w >> 15 & 1] * ((w & 0x3FFF) + 1)
    pat = [1 if (i // 7) % 2 else 0 for i in range(28 + len(dg_bits))]
    wp0 = res.get("dgwp", 1)
    ok_dig = (bool(res.get("dgst", 0) & 0b100) and len(dgr) == 256 and wp0 % 2 == 0 and len(dg_bits) > 100
              and any(pat[o:o + len(dg_bits)] == dg_bits for o in range(0, 28, 2)))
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


def simulate_ring(depth=RING_DEPTH):
    """Full-depth byte-frontend ring: step capture at several post values, every ring byte checked.

    Sample i = 10 + i % 100 before the step at E, 200 + i % 50 from E on; oldest ring byte = sample E - (depth - post - 2),
    wp_trig = E mod depth, ring read in 256-byte pages through the byte port (page addressing as the MCU does)."""
    dut = Aw2Gateware(depth=depth, frontend="byte")
    res = {}
    flags = {"go": False, "E": depth + 1000}

    def x(i):
        hi = i >= flags["E"] or flags.get("G", -9) <= i < flags.get("G", -9) + 6
        return 200 + i % 50 if hi else 10 + i % 100

    async def bus_tick(ctx, n=1):
        for _ in range(n): await ctx.tick("bus")

    async def send(ctx, b):
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await bus_tick(ctx); ctx.set(dut.rx_valid, 0); await bus_tick(ctx, 2)

    async def frame(ctx, cmd, addr, data=(), reads=0):
        for b in (cmd, addr >> 8, addr & 0xFF, *data): await send(ctx, b)
        got = []
        for _ in range(reads):
            await bus_tick(ctx, 3)
            got.append(ctx.get(dut.tx_data))
            ctx.set(dut.tx_pop, 1); await bus_tick(ctx); ctx.set(dut.tx_pop, 0)
        ctx.set(dut.frame_end, 1); await bus_tick(ctx); ctx.set(dut.frame_end, 0)
        await bus_tick(ctx, 2)
        return got

    async def feeder(ctx):
        i = 0
        while not flags.get("done"):
            if flags.get("sq"):          # digital: 7-sample plateaus 60 / 200
                i += 2
                ctx.set(dut.adc_a, 200 if ((i - 2) // 7) % 2 else 60); ctx.set(dut.adc_b, 200 if ((i - 1) // 7) % 2 else 60)
                await ctx.tick(); continue
            if flags["go"]:
                ctx.set(dut.adc_a, x(i)); ctx.set(dut.adc_b, x(i + 1)); i += 2
            else:
                i = 0
                ctx.set(dut.adc_a, 10); ctx.set(dut.adc_b, 11)
            await ctx.tick()
            if i > flags["E"] + 2 * depth:
                flags["go"] = False

    async def tb(ctx):
        ctx.set(dut.pll_lock, 1)
        await bus_tick(ctx, 4)
        full = [(depth // 2 - 2, 0, None, None, 0), (depth // 2 - 3, 0, None, None, 0), (depth // 2 - 2, 1, None, None, 0),
                (depth // 2 - 3, 1, None, None, 0), (100, 1, None, None, 0), (0, 0, None, None, 0), (0, 1, None, None, 0)]
        # (post, edge lane, pre, glitch start, edge): the glitch edge comes before `pre` bytes are in the ring and must not trigger
        short = [(100, 0, 3000, 1000, 3500), (101, 1, 3001, 1000, 3501), (30, 1, 100, 10, 2000), (30, 0, 0, None, 200), (3070, 1, 100, 5, 300)]
        for post, odd_e, pre, G, E in full + short:
            flags["E"] = depth + 1000 + odd_e if pre is None else E + odd_e
            flags["G"] = G if G is not None else -9
            fw = None if pre is None else pre + post
            pre_w = [0, 0x00] if pre is None else [fw & 0xFF, 0x80 | fw >> 8]
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post & 0xFF), (0x1C19, post >> 8), (0x1C14, 0),
                           (0x1C1A, pre_w[0]), (0x1C1B, pre_w[1])):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["go"] = True
            while True:
                await bus_tick(ctx, 200)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["go"] = False
            wp = (await frame(ctx, CMD_READ, 0x1C04, reads=2))
            wp = wp[0] | wp[1] << 8
            oldest = (wp + post + 2) % depth
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[(post, odd_e, pre, G)] = (wp, oldest, ring, flags["E"])
            await bus_tick(ctx, 20)
        # digital mode: the ring holds run-length words of the Schmitt bits of a 14-sample square; pre None = whole ring
        post = 8
        for pre in (None, 64):
            pre_w = [0, 0] if pre is None else [pre + post, 0x80]
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post), (0x1C19, 0), (0x1C14, 0x20),
                           (0x1C1A, pre_w[0]), (0x1C1B, pre_w[1])):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["sq"] = True
            while True:
                await bus_tick(ctx, 400)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["sq"] = False
            wp = await frame(ctx, CMD_READ, 0x1C04, reads=2)
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[("dig", pre)] = (wp[0] | wp[1] << 8, ring, post)
        flags["done"] = True

    s = Simulator(dut)
    s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
    s.add_testbench(tb); s.add_testbench(feeder); s.run()
    allok = True
    for (post, odd_e, pre, G), (wp, oldest, ring, E) in [(k, v) for k, v in res.items() if k[0] != "dig"]:
        lin = [ring[(oldest + j) % depth] for j in range(depth)]
        t0 = E - (depth - post - 2)                    # sample index of the oldest ring byte
        want = [200 + i % 50 if i >= E or (G is not None and G <= i < G + 6) else 10 + i % 100 for i in range(t0, t0 + depth)]
        j0 = 0 if pre is None else depth - post - 2 - pre   # pre fill: older bytes are the previous capture's
        bad = [j for j in range(max(j0, 0), depth) if lin[j] != want[j]]
        ok = not bad                                   # wp_trig = E + idle pairs before the feed, mod depth
        allok &= ok
        print(f"  ring {depth}: post {post:5} edge lane {odd_e} pre {pre}: wp_trig {wp}, oldest {oldest}, mismatches {len(bad)}"
              f"{' first ' + str([(j, lin[j], want[j]) for j in bad[:3]]) if bad else ''}  {'PASS' if ok else 'FAIL'}")
    for pre in (None, 64):
        wp, ring, post = res[("dig", pre)]
        o = (wp + post + 2) % depth
        lin = ring[o:] + ring[:o]
        j0 = 0 if pre is None else depth - post - 2 - pre
        bits = []
        for k in range(j0, depth - 1, 2):
            w = lin[k] | lin[k + 1] << 8
            bits += [w >> 14 & 1, w >> 15 & 1] * ((w & 0x3FFF) + 1)
        pat = [1 if (i // 7) % 2 else 0 for i in range(28 + len(bits))]
        ok = len(bits) > (depth - j0 - 6) and wp % 2 == 0 and any(pat[q:q + len(bits)] == bits for q in range(0, 28, 2))
        allok &= ok
        print(f"  ring {depth}: digital, post {post // 2} words, pre {pre}: wp_trig {wp}, {len(bits) // 2} clocks in {(depth - j0) // 2} words match the square  {'PASS' if ok else 'FAIL'}")
    return allok


def simulate_dual(depth=RING_DEPTH, only=None):
    """Dual capture through the byte port (awto-2000#338): CH1 / CH2 steps at different clocks, trigger on either channel.

    decim 0: ring byte 2k = CH1 sample k, 2k + 1 = CH2 sample k, wp_trig = 2 x the selected channel's step clock.
    SAMPLE / MINMAX windows: the ring pairs follow decimate.model; the selected channel steps at the trigger pair."""
    from decimate import model
    dut = Aw2Gateware(depth=depth, frontend="byte")
    res = {}
    flags = {"go": False}

    def ch1(k):
        return 200 + k % 50 if k >= flags["E1"] else 10 + k % 100

    def ch2(k):
        return 230 + k % 20 if k >= flags["E2"] else 30 + (3 * k) % 90

    async def bus_tick(ctx, n=1):
        for _ in range(n): await ctx.tick("bus")

    async def send(ctx, b):
        ctx.set(dut.rx_data, b); ctx.set(dut.rx_valid, 1)
        await bus_tick(ctx); ctx.set(dut.rx_valid, 0); await bus_tick(ctx, 2)

    async def frame(ctx, cmd, addr, data=(), reads=0):
        for b in (cmd, addr >> 8, addr & 0xFF, *data): await send(ctx, b)
        got = []
        for _ in range(reads):
            await bus_tick(ctx, 3)
            got.append(ctx.get(dut.tx_data))
            ctx.set(dut.tx_pop, 1); await bus_tick(ctx); ctx.set(dut.tx_pop, 0)
        ctx.set(dut.frame_end, 1); await bus_tick(ctx); ctx.set(dut.frame_end, 0)
        await bus_tick(ctx, 2)
        return got

    async def feeder(ctx):
        k = 0
        while not flags.get("done"):
            if flags["go"]:
                ctx.set(dut.adc_a, ch1(k)); ctx.set(dut.adc_b, ch2(k)); k += 1
                flags["k"] = k
            else:
                k = 0
                ctx.set(dut.adc_a, 10); ctx.set(dut.adc_b, 30)
            await ctx.tick()

    cases = [(0, 0, 0, 300), (1, 0, 0, 300), (0, 0, 0, 360), (0, 2, 0, 700), (1, 2, 0, 700), (1, 3, 1, 700), (0, 1, 1, 700), (0, 2, 1, 701), (1, 2, 1, 703), (0, 1, 1, 705)]   # tsel, n, minmax, step clock (CH1; CH2 = + 50 << n)

    if only:
        cases = [c for c in cases if c in only]

    async def tb(ctx):
        ctx.set(dut.pll_lock, 1)
        await bus_tick(ctx, 4)
        post = depth // 2 - 2
        for tsel, n, mm, E in cases:
            flags["E1"] = depth * (1 << n) + E
            flags["E2"] = flags["E1"] + (50 << n) if tsel == 0 else flags["E1"] - (50 << n)
            dec = n | mm << 4 | 1 << 6 | tsel << 7
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post & 0xFF), (0x1C19, post >> 8), (0x1C14, dec),
                           (0x1C1A, 0), (0x1C1B, 0)):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["go"] = True
            while True:
                await bus_tick(ctx, 200)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["go"] = False
            wp = await frame(ctx, CMD_READ, 0x1C04, reads=2)
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[(tsel, n, mm, E)] = (wp[0] | wp[1] << 8, ring, dict(flags))
            await bus_tick(ctx, 20)
        flags["done"] = True

    s = Simulator(dut)
    s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
    s.add_testbench(tb); s.add_testbench(feeder); s.run()
    allok = True
    for (tsel, n, mm, E), (wp, ring, fl) in res.items():
        post = depth // 2 - 2
        o = (wp + post + 2) % depth
        lin = ring[o:] + ring[:o]
        pairs = [(lin[i], lin[i + 1]) for i in range(0, depth, 2)]
        sel = [p[tsel] for p in pairs]
        trig_pair = (depth - post - 2) // 2
        if n == 0:
            E1, E2 = fl["E1"], fl["E2"]
            t0 = (E1 if tsel == 0 else E2) - trig_pair
            exp = [((200 + k % 50 if k >= E1 else 10 + k % 100), (230 + k % 20 if k >= E2 else 30 + (3 * k) % 90)) for k in range(t0, t0 + len(pairs))]
            bad = [i for i in range(len(pairs)) if pairs[i] != exp[i]]
            step = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
            ok = not bad and step == [trig_pair] and wp % 2 == 0
            what = f"decim 0: wp_trig {wp}, ring = CH1 / CH2 samples with {len(bad)} mismatches, selected-channel step at pair {step}"
        else:
            # clocks before / after the window: rebuild the stream the feeder produced and find the ring in the model
            ncl = max(fl["E1"], fl["E2"]) + 4 * depth * (1 << n)
            clocks = [((200 + k % 50 if k >= fl["E1"] else 10 + k % 100), (230 + k % 20 if k >= fl["E2"] else 30 + (3 * k) % 90)) for k in range(ncl)]
            found = None
            for ph in range(1 << n):
                full = model(clocks, n, bool(mm), ph, True)
                # locate the ring run in the model (pair sequence)
                seq = pairs[8:]
                head = seq[:6]
                for q in range(len(full) - len(seq)):
                    if full[q:q + 6] == head and full[q:q + len(seq)] == seq:
                        found = (ph, q)
                        break
                if found:
                    break
            step = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
            ok = found is not None and (not mm or found[1] % 2 == (o // 2) % 2) and bool(step) and (not mm or abs(step[0] - trig_pair) <= 1) and (mm or step == [trig_pair])
            what = f"n {n} {'MINMAX' if mm else 'SAMPLE'}: ring matches decimate.model at {found}{' (entry A on even ring pair addresses)' if mm else ''}, selected-channel step at pair {step[:2]} (trigger pair {trig_pair})"
        allok &= ok
        print(f"  dual ring {depth}: trigger CH{tsel + 1}, {what}  {'PASS' if ok else 'FAIL'}")
    return allok


def emit_byte(path):
    d = Aw2Gateware(depth=RING_DEPTH, frontend="byte", ram_pmi=True)
    with open(os.path.join(os.path.dirname(os.path.abspath(path)), AWG_MEM), "w") as fh:
        fh.write("800\n" * AWG_PTS)
    v = verilog.convert(d, name="aw2_gateware", ports=d.ports())
    # zero-init blocks of the ring memories stop LSE inferring EBR; EBR powers up zero anyway
    v = re.sub(r"  initial begin\n(?:    \w+\[\d+\] = \d+'h0+;\n)+  end\n", "", v)
    with open(path, "w") as fh: fh.write(v)
    print(f"emitted byte-frontend aw2_gateware -> {path} ({v.count(chr(10))} lines)")


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--byte-sim", action="store_true", help="self-test the byte-frontend variant only")
    ap.add_argument("--ring-sim", action="store_true", help="self-test the full-depth ring (byte frontend) only")
    ap.add_argument("--dual-sim", action="store_true", help="self-test dual-channel capture (byte frontend) only")
    ap.add_argument("--emit-byte", metavar="PATH", help="emit the byte-frontend Verilog (Diamond build) and exit")
    a = ap.parse_args()
    if a.emit_byte:
        emit_byte(a.emit_byte); raise SystemExit(0)
    if a.dual_sim:
        raise SystemExit(0 if simulate_dual() else 1)
    if a.ring_sim:
        raise SystemExit(0 if simulate_ring() else 1)
    if a.byte_sim:
        raise SystemExit(0 if simulate_byte() else 1)
    raise SystemExit(0 if simulate() else 1)
