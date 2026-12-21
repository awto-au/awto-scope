#!/usr/bin/env python3
"""td_gateware: Test & Diag personality for the Hantek 2D82 (awto-2000#328). Byte front-end, same port list as aw2.

Blocks (td_blocks.py): RawCapture (4 x EBR 512 x 18 = 72-bit words), AwgPlayer (1 EBR), Meter (1 input, 1 EBR ROM), SpiTest.
Reused from aw2: byte-stream protocol engine, AFE 595 shifters, offset PWMs, FAST, PLL status, ident/version.

  td_gateware.py --emit td_gateware.v      emit Verilog
  td_gateware.py --sim                     whole-top sim over the byte port
Register map: docs/hantek/testdiag.md
"""
import argparse
import os
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const, Array, ClockDomain, ClockSignal, ResetSignal, signed
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE)); sys.path.insert(0, str(HERE.parent))
from afe_shift import AfeShift  # noqa: E402
from td_blocks import RawCapture, AwgPlayer, Meter, SpiTest, CAP_DEPTH  # noqa: E402

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
R_SPI_CTRL, R_SPI_CLR, R_SPI_TXLEN = 0x1A00, 0x1A01, 0x1A02
PAGE_STREAM = 0x1B
R_CTRL, R_CAPCFG = 0x1C80, 0x1C81        # write-only, page 0x1C offsets 0x80..
R_RD = 0x1F00                           # read window: 64 bytes (page 0x1F: the MCU does not shadow it), see RD_*
R_MGATE, R_MTHR, R_MSEL = 0x1C84, 0x1C88, 0x1C8A   # gate 2 B (< 2**16); thr_lo, thr_hi; sel bit0: 0 = A, 1 = B
R_AFE1, R_AFE2, R_AFE_DIV = 0x1D00, 0x1D01, 0x1D02
R_PWM1L, R_PWM1H, R_PWM2L, R_PWM2H, R_FAST = 0x1D10, 0x1D11, 0x1D12, 0x1D13, 0x1D20
R_AWG_CTRL, R_AWG_DC, R_AWG_START = 0x1E20, 0x1E22, 0x1E24
# read window offsets (R_RD + n)
RD_STATUS, RD_WP, RD_VER, RD_PLL, RD_IDENT, RD_SPI = 0x00, 0x01, 0x03, 0x04, 0x05, 0x09
RD_MGATE, RD_MSUM, RD_MSUMSQ, RD_MMIN, RD_MMAX, RD_MCROSS = 0x10, 0x14, 0x18, 0x1D, 0x1E, 0x1F
CAP_MEM = 0x4000            # word * 16 + byte (bytes 0..8 of the 72-bit word)
AWG_MEM = 0x6000            # + entry * 4 + byte (3 bytes used, committed on byte 2)
ALL_FEATURES = frozenset({"awg", "meter", "spitest"})
IDENT = b"TDG1"
VERSION = 1
AFE_DIV_INIT = 31


class TdGateware(Elaboratable):
    def __init__(self, features=ALL_FEATURES):
        # features: subset of {awg, meter, spitest}; the capture is always present. All = the decided design;
        # subsets exist because the full design does not fit the LCMXO2-1200 (docs/hantek/testdiag.md)
        self.features = set(features)
        self.adc_a = Signal(8); self.adc_b = Signal(8); self.stb = Signal(init=1)
        self.afe_ds = [Signal(name=f"u{c}_ds") for c in (1, 7)]
        self.afe_sclk = [Signal(name=f"u{c}_srclk") for c in (1, 7)]
        self.afe_latch = [Signal(name=f"u{c}_rclk", init=1) for c in (1, 7)]
        self.frame_end = Signal(); self.rx_valid = Signal(); self.rx_data = Signal(8)
        self.tx_en = Signal(); self.tx_data = Signal(8); self.tx_pop = Signal()
        self.pll_lock = Signal()
        self.pwm_ch1 = Signal(); self.pwm_ch2 = Signal(); self.pwm2_oe = Signal()
        self.fast_ch1 = Signal(); self.fast_ch2 = Signal()
        self.dac_d = Signal(12, init=0x800); self.dac_pd = Signal(init=1); self.awg_mute = Signal()
        self.p61 = Signal(2)

    def ports(self):
        return [self.adc_a, self.adc_b, self.stb, self.frame_end, self.rx_valid, self.rx_data,
                self.tx_en, self.tx_data, self.tx_pop, self.pll_lock,
                self.pwm_ch1, self.pwm_ch2, self.pwm2_oe, self.fast_ch1, self.fast_ch2,
                self.dac_d, self.dac_pd, self.awg_mute, self.p61,
                *self.afe_ds, *self.afe_sclk, *self.afe_latch,
                ClockSignal("bus"), ResetSignal("bus")]

    def elaborate(self, platform):
        m = Module()
        m.domains.bus = ClockDomain("bus")
        f = self.features
        m.submodules.cap = cap = RawCapture()
        awg, met, spt = AwgPlayer(), Meter(), SpiTest()
        for name, mod in (("awg", awg), ("meter", met), ("spitest", spt)):
            if name in f:
                m.submodules[name] = mod

        def toggle_pulse(tgl):
            a1, a2, a3 = Signal(), Signal(), Signal()
            m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
            return a2 ^ a3

        # command bits (bus). capture start/stop and the event marker cross to sync as toggles; the rest are bus pulses
        cmd = Signal(7)
        tg_cap = [Signal(name=f"tg{i}") for i in range(3)]      # cap start, cap stop, mark
        ev_tg = Signal()
        m.d.comb += [cap.start.eq(toggle_pulse(tg_cap[0])), cap.stop.eq(toggle_pulse(tg_cap[1])),
                     cap.ev.eq(toggle_pulse(tg_cap[2]) | toggle_pulse(ev_tg))]
        m.d.comb += [awg.start.eq(cmd[2]), awg.stop.eq(cmd[3]), met.start.eq(cmd[4]), met.abort.eq(cmd[5])]
        m.d.comb += [cap.a.eq(self.adc_a), cap.b.eq(self.adc_b), met.a.eq(self.adc_a), met.b.eq(self.adc_b)]
        evp = Signal()
        m.d.bus += evp.eq(awg.ev)
        with m.If(awg.ev & ~evp):
            m.d.bus += ev_tg.eq(~ev_tg)

        # config (bus domain, quasi-static for sync)
        r_once = Signal(); r_mgate = Signal(16); r_msel = Signal()
        r_dc_en = Signal(); r_mute = Signal(); r_p61 = Signal(2)
        r_startent = Signal(9)
        m.d.comb += [cap.once.eq(r_once), met.gate.eq(r_mgate), met.sel.eq(r_msel),
                     awg.dc_en.eq(r_dc_en), awg.start_entry.eq(r_startent)]
        m.d.comb += [self.dac_d.eq(awg.dac), self.dac_pd.eq(~(awg.running | r_dc_en)), self.awg_mute.eq(r_mute),
                     self.p61.eq(r_p61)]

        # AFE (reused)
        afe_val = [Signal(8, name=f"u{c}_val") for c in (1, 7)]
        afe_tgl = [Signal(name=f"u{c}_tgl") for c in (1, 7)]
        r_afe_div = Signal(8, init=AFE_DIV_INIT)
        pre = Signal(8); afe_step = Signal()
        m.d.comb += afe_step.eq(pre == 0)
        m.d.sync += pre.eq(Mux(afe_step, r_afe_div, pre - 1))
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
                         self.afe_ds[c].eq(sh.ds), self.afe_sclk[c].eq(sh.sclk), self.afe_latch[c].eq(sh.latch)]
        # offset PWM, FAST, PLL status
        r_pwm = [Signal(16, init=0x8000, name=f"r_pwm{c}") for c in (1, 2)]
        r_fast = Signal(3)
        pll_s = Signal()
        m.submodules.pll_sync = FFSynchronizer(self.pll_lock, pll_s, o_domain="bus")
        pcnt = Signal(14)    # aw2's 16-bit counter steps by 4: the low 2 bits of the PWM words are ignored
        m.d.bus += pcnt.eq(pcnt + 1)
        m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0][2:]), self.pwm_ch2.eq(pcnt >= r_pwm[1][2:])]
        m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1]), self.pwm2_oe.eq(r_fast[2])]

        # ---- protocol engine (bus) ----
        phase = Signal(2); is_wr = Signal(); addr = Signal(16)
        in_data_wr = (phase == P_DATA) & is_wr & self.rx_valid
        in_data_rd = (phase == P_DATA) & ~is_wr
        aw_lo = Signal(8); aw_mid = Signal(8)
        m.d.comb += [spt.wr_byte.eq(in_data_wr & (addr[8:] == PAGE_STREAM)), spt.rx_data.eq(self.rx_data),
                     spt.rd_pop.eq(self.tx_pop & in_data_rd & (addr[8:] == PAGE_STREAM)),
                     spt.frame_end.eq(self.frame_end)]
        m.d.comb += awg.wr_en.eq(0)

        def paged(a, entries, act):
            with m.Switch(a[8:]):
                for pg in sorted({ad >> 8 for ad, _ in entries}):
                    with m.Case(pg):
                        with m.Switch(a[:8]):
                            for ad, v in entries:
                                if ad >> 8 == pg:
                                    with m.Case(ad & 0xFF):
                                        act(v)

        def decode_write(a, d):
            w = [(R_CTRL, [tg[i].eq(~tg[i]) for i in range(7) if False]),   # replaced below (per-bit pulses)
                 (R_CAPCFG, [r_once.eq(d[0])]),
                 (R_SPI_CTRL, [spt.pattern.eq(d[:2])]), (R_SPI_CLR, [spt.clr.eq(1)]),
                 (R_SPI_TXLEN, [spt.tx_len[:8].eq(d)]), (R_SPI_TXLEN + 1, [spt.tx_len[8:].eq(d[:2])]),
                
                 (R_MTHR, [met.thr_lo.eq(d)]), (R_MTHR + 1, [met.thr_hi.eq(d)]), (R_MSEL, [r_msel.eq(d[0])]),
                 (R_AWG_CTRL, [r_dc_en.eq(d[0]), r_mute.eq(d[3]), r_p61.eq(d[4:6])]),
                 (R_AWG_DC, [awg.dc[:8].eq(d)]), (R_AWG_DC + 1, [awg.dc[8:].eq(d[:4])]),
                 (R_AWG_START, [r_startent[:8].eq(d)]), (R_AWG_START + 1, [r_startent[8:].eq(d[0])]),
                
                 (R_AFE1, [afe_val[1].eq(d), afe_tgl[1].eq(~afe_tgl[1])]),
                 (R_AFE2, [afe_val[0].eq(d), afe_tgl[0].eq(~afe_tgl[0])]),
                 (R_AFE_DIV, [r_afe_div.eq(d)]),
                 (R_PWM1L, [r_pwm[0][:8].eq(d)]), (R_PWM1H, [r_pwm[0][8:].eq(d)]),
                 (R_PWM2L, [r_pwm[1][:8].eq(d)]), (R_PWM2H, [r_pwm[1][8:].eq(d)]), (R_FAST, [r_fast.eq(d)])]
            w += [(R_MGATE + i, [r_mgate[8 * i:8 * i + 8].eq(d)]) for i in range(2)]
            w = [x for x in w if x[1]]
            def do(v):
                m.d.bus += v
            paged(a, w, do)
            # command bits: write 1 = toggle
            with m.If(a == R_CTRL):
                m.d.comb += cmd.eq(d)
                for i in range(2):
                    with m.If(d[i]):
                        m.d.bus += tg_cap[i].eq(~tg_cap[i])
                with m.If(d[6]):
                    m.d.bus += tg_cap[2].eq(~tg_cap[2])

        m.d.bus += spt.clr.eq(0)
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
                        # AWG entry memory: bytes 0 1 2 of each 4-byte entry, committed on byte 2
                        with m.If(addr[11:] == (AWG_MEM >> 11)):
                            with m.Switch(addr[:2]):
                                with m.Case(0):
                                    m.d.bus += aw_lo.eq(self.rx_data)
                                with m.Case(1):
                                    m.d.bus += aw_mid.eq(self.rx_data)
                                with m.Case(2):
                                    m.d.comb += [awg.wr_en.eq(1), awg.wr_addr.eq(addr[2:11]),
                                                 awg.wr_data.eq(Cat(aw_lo, aw_mid, self.rx_data[:2]))]
                        m.d.bus += addr[:8].eq(addr[:8] + 1)
        with m.If(self.tx_pop & in_data_rd):
            m.d.bus += addr[:8].eq(addr[:8] + 1)

        # ---- reads: capture words (0x4000..0x5FFF), stream page, registers ----
        bsel = Signal(4); is_cap = Signal(); is_stream = Signal(); reg_byte = Signal(8)
        m.d.bus += [bsel.eq(addr[:4]), is_cap.eq(addr[13:] == (CAP_MEM >> 13)), is_stream.eq(addr[8:] == PAGE_STREAM)]
        m.d.comb += cap.rd_addr.eq(addr[4:13])
        cap_byte = Signal(8)
        with m.Switch(bsel):
            for i in range(9):
                with m.Case(i):
                    m.d.comb += cap_byte.eq(cap.rd_data[8 * i:8 * i + 8])
        def cat_bytes(sig, n):
            return [sig[8 * i:8 * i + 8] for i in range(n)]
        rd = [Const(0, 8)] * 64
        def put(off, sig, n):
            for i, byte in enumerate(cat_bytes(sig, n)):
                rd[off + i] = byte
        cap_mir = Signal(2 + cap.wp.shape().width)    # sync -> bus mirror: no logic between the domains
        m.d.bus += cap_mir.eq(Cat(cap.running, cap.full, cap.wp))
        put(RD_STATUS, Cat(cap_mir[:2], awg.running, awg.ended, met.busy, met.done, Const(0, 2)), 1)
        put(RD_WP, cap_mir[2:], 2)
        rd[RD_VER] = Const(VERSION, 8); rd[RD_PLL] = pll_s
        for i, ch in enumerate(IDENT):
            rd[RD_IDENT + i] = Const(ch, 8)
        for i, sig in enumerate((spt.frames_rx, spt.err_data, spt.err_sync, spt.err_seq, spt.tx_seq)):
            put(RD_SPI + i, sig, 1)
        put(RD_MGATE, met.gate, 2); put(RD_MSUM, met.sum, 3); put(RD_MSUMSQ, met.sumsq, 4)
        put(RD_MMIN, met.vmin, 1); put(RD_MMAX, met.vmax, 1); put(RD_MCROSS, met.cross, 2)
        rd_arr = Array(rd)
        m.d.comb += reg_byte.eq(rd_arr[addr[:6]])
        m.d.comb += self.tx_data.eq(Mux(is_cap, Mux(bsel < 9, cap_byte, 0), Mux(is_stream, spt.tx_data, reg_byte)))
        m.d.comb += self.tx_en.eq((phase == P_DATA) & ~is_wr)
        return m


def emit(path, features=ALL_FEATURES):
    d = TdGateware(features)
    v = verilog.convert(d, name="td_gateware", ports=d.ports())
    Path(path).write_text(v)
    print(f"emitted {path} ({v.count(chr(10))} lines)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--emit")
    ap.add_argument("--features", default="awg,meter,spitest", help="capture is always on")
    a = ap.parse_args()
    if a.emit:
        emit(a.emit, frozenset(x for x in a.features.split(",") if x))
