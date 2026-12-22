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
from types import SimpleNamespace
from amaranth import Elaboratable, Instance, Module, Signal, Cat, Const, Mux, signed, ClockDomain, ClockSignal, ResetSignal
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer
from amaranth.lib.memory import Memory

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from scope_capture import ScopeCapture
from decimate import Decimate
from afe_shift import AfeShift
from aw2_regs import *  # noqa: F401,F403  (re-exported: sims and scripts import these names from here)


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
        cfgd, frmd = self._config_domains(m)
        rg = SimpleNamespace(cap=cap, dec=dec, cfgd=cfgd, frmd=frmd)
        self._cfg_regs(m, rg)
        self._afe(m, rg)
        self._extra_regs(m, rg)
        if bm:
            self._awg_pwm(m, rg)
        self._read_regs(m, rg)
        if bm:
            self._byte_engine(m, rg)
            return m
        self._sck_engine(m, rg)
        return m

    def _config_domains(self, m):
        bm = self.byte_mode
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
        return cfgd, frmd

    def _cfg_regs(self, m, rg):
        bm = self.byte_mode
        cap, dec = rg.cap, rg.dec
        r_edge  = Signal(2)
        r_level = Signal(8, init=128)
        r_hyst  = Signal(8, init=4)
        r_post  = Signal(POST_BITS if bm else 8, init=30)
        r_decim = Signal(8)
        r_fill  = Signal(POST_BITS if bm else 8); r_fill_en = Signal()
        r_digcap = Signal(3, init=1)
        arm_tgl = Signal()
        m.d.comb += [cap.trig_edge.eq(r_edge), cap.trig_level.eq(r_level),
                     cap.trig_hyst.eq(r_hyst), cap.post_delay.eq(r_post),
                     dec.log2.eq(r_decim[:4]), dec.minmax.eq(r_decim[4]), cap.dig.eq(r_decim[5]),
                     dec.dual.eq(r_decim[6]), cap.dual.eq(r_decim[6]), cap.tsel.eq(r_decim[7]),
                     cap.fill_len.eq(r_fill), cap.fill_len_en.eq(r_fill_en), cap.dig_cap.eq(r_digcap)]
        m.d.comb += cap.arm.eq(self._toggle_pulse(m, arm_tgl))
        vars(rg).update(r_edge=r_edge, r_level=r_level, r_hyst=r_hyst, r_post=r_post, r_decim=r_decim, r_fill=r_fill,
                        r_fill_en=r_fill_en, r_digcap=r_digcap, arm_tgl=arm_tgl)

    @staticmethod
    def _toggle_pulse(m, tgl):
        """Config-domain toggle -> 2-flop sync -> one-cycle pulse in sync."""
        a1, a2, a3 = Signal(), Signal(), Signal()
        m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
        return a2 ^ a3

    def _afe(self, m, rg):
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
            with m.If(self._toggle_pulse(m, afe_tgl[c])):
                m.d.sync += pend.eq(1)
            with m.Elif(pend & ~sh.busy):
                m.d.sync += pend.eq(0)
            m.d.comb += [sh.value.eq(afe_val[c]), sh.go.eq(pend & ~sh.busy),
                         self.afe_ds[c].eq(sh.ds), self.afe_sclk[c].eq(sh.sclk),
                         self.afe_latch[c].eq(sh.latch)]
        vars(rg).update(afe_val=afe_val, afe_tgl=afe_tgl, r_afe_div=r_afe_div)

    def _extra_regs(self, m, rg):
        bm = self.byte_mode
        cap = rg.cap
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
        vars(rg).update(r_pwm=r_pwm, r_fast=r_fast, r_force=r_force, r_awg=r_awg, r_freq=r_freq, aw_lo=aw_lo,
                        aw_we=aw_we, aw_addr=aw_addr, aw_data=aw_data, pll_s=pll_s, pd_rb=pd_rb)

    def _awg_pwm(self, m, rg):
        r_pwm, r_fast, r_awg, r_freq = rg.r_pwm, rg.r_fast, rg.r_awg, rg.r_freq
        aw_we, aw_addr, aw_data = rg.aw_we, rg.aw_addr, rg.aw_data
        # 16-bit phase counter, step 4 per bus clock (bus clock -> 4x count rate)
        pcnt = Signal(16)
        m.d.bus += pcnt.eq(pcnt + 4)
        m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0]), self.pwm_ch2.eq(pcnt >= r_pwm[1])]
        m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1]), self.pwm2_oe.eq(r_fast[2])]
        # ── AWG: 32-bit DDS phase counter at the DAC clock indexes an MCU-written table of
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

    def _read_regs(self, m, rg):
        cap = rg.cap
        is_ring = Signal(); reg_byte = Signal(8)
        rdata = Signal(8)
        m.d.comb += rdata.eq(Mux(is_ring, cap.rd_data, reg_byte))
        vars(rg).update(is_ring=is_ring, reg_byte=reg_byte, rdata=rdata)

    @staticmethod
    def _paged(m, a, entries, act):
        """Two-level decode (page byte, then low byte): shares the page compare."""
        with m.Switch(a[8:]):
            for pg in sorted({ad >> 8 for ad, _ in entries}):
                with m.Case(pg):
                    with m.Switch(a[:8]):
                        for ad, v in entries:
                            if ad >> 8 == pg:
                                with m.Case(ad & 0xFF): act(v)

    def _decode_write(self, m, rg, a, data):
        bm = self.byte_mode
        cap = rg.cap
        arm_tgl, r_edge, r_level, r_hyst, r_post, r_decim = rg.arm_tgl, rg.r_edge, rg.r_level, rg.r_hyst, rg.r_post, rg.r_decim
        afe_val, afe_tgl, r_afe_div = rg.afe_val, rg.afe_tgl, rg.r_afe_div
        r_pwm, r_fast, r_force, r_awg, r_freq = rg.r_pwm, rg.r_fast, rg.r_force, rg.r_awg, rg.r_freq
        r_fill, r_fill_en, r_digcap, cfgd = rg.r_fill, rg.r_fill_en, rg.r_digcap, rg.cfgd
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
            w += [(R_DIGCAP, [r_digcap.eq(data[:3])])]
            w += [(R_AWG_FREQ + i, [r_freq[8 * i:8 * i + 8].eq(data)]) for i in range(4)]
        def do(v):
            m.d[cfgd] += v
        self._paged(m, a, w, do)

    def _read_mux(self, m, rg, a):
        bm = self.byte_mode
        cap, is_ring, reg_byte, frmd, pll_s = rg.cap, rg.is_ring, rg.reg_byte, rg.frmd, rg.pll_s
        pd_rb = rg.pd_rb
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
        self._paged(m, a, r, do)

    def _byte_engine(self, m, rg):
        cap, rdata, aw_lo, aw_we, aw_addr, aw_data = rg.cap, rg.rdata, rg.aw_lo, rg.aw_we, rg.aw_addr, rg.aw_data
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
                        self._decode_write(m, rg, addr, self.rx_data)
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
        self._read_mux(m, rg, addr)

    def _sck_engine(self, m, rg):
        cap, rdata = rg.cap, rg.rdata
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
                        self._decode_write(m, rg, addr, recv)
                    m.d.comb += addr_next.eq(addr + 1)

        self._read_mux(m, rg, addr_next)
        load = Signal()                       # next falling edge starts a data byte
        m.d.spi += load.eq((bitcnt == 7) & ((phase == P_ALO) | (phase == P_DATA)))

        # MISO: load a byte on the falling edge after a byte completes, shift after
        tx = Signal(8)
        with m.If(load):
            m.d.spi_n += tx.eq(rdata)
        with m.Else():
            m.d.spi_n += tx.eq(tx << 1)
        m.d.comb += self.miso.eq(tx[7])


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
        from aw2_sim_ring import simulate_dual
        raise SystemExit(0 if simulate_dual() else 1)
    if a.ring_sim:
        from aw2_sim_ring import simulate_ring
        raise SystemExit(0 if simulate_ring() else 1)
    if a.byte_sim:
        from aw2_sim import simulate_byte
        raise SystemExit(0 if simulate_byte() else 1)
    from aw2_sim import simulate
    raise SystemExit(0 if simulate() else 1)
