#!/usr/bin/env python3
"""td_gateware: Test & Diag personality for the Hantek 2D82 (awto-2000#328). Byte front-end, same port list as aw2.

Blocks (td_blocks.py): RawCapture (4 x EBR 512 x 18 = 72-bit words), SamplePlayer (2048 x 12 bit in the 3 spare EBR).
Everything the MCU can do is in the MCU (meter, SPI link check, waveform maths): docs/hantek/testdiag.md.
Reused from aw2: byte-stream protocol engine, AFE 595 shifters, offset PWMs, FAST, PLL status, ident/version.

  td_gateware.py --emit td_gateware.v      emit Verilog
  td_gateware.py --sim                     whole-top sim over the byte port
Register map: docs/hantek/testdiag.md
"""
import argparse
import os
import sys
from pathlib import Path
from types import SimpleNamespace

from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const, Array, ClockDomain, ClockSignal, ResetSignal
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE)); sys.path.insert(0, str(HERE.parent))
from afe_shift import AfeShift  # noqa: E402
from td_blocks import RawCapture, SamplePlayer  # noqa: E402

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
R_CTRL, R_CAPCFG = 0x1C80, 0x1C81        # write-only, page 0x1C offsets 0x80..
R_RD = 0x1F00                           # read window: 64 bytes (page 0x1F: the MCU does not shadow it), see RD_*
R_AFE1, R_AFE2, R_AFE_DIV = 0x1D00, 0x1D01, 0x1D02
R_PWM1L, R_PWM1H, R_PWM2L, R_PWM2H, R_FAST = 0x1D10, 0x1D11, 0x1D12, 0x1D13, 0x1D20
R_AWG_CTRL, R_AWG_DC, R_AWG_LAST, R_AWG_DIV = 0x1E20, 0x1E22, 0x1E24, 0x1E26   # DC 2 B, LAST 2 B (length - 1), DIV 2 B (>= 1)
# read window offsets (R_RD + n)
RD_STATUS, RD_WP, RD_VER, RD_PLL, RD_IDENT = 0x00, 0x01, 0x03, 0x04, 0x05
CAP_MEM = 0x4000            # word * 16 + byte (bytes 0..8 of the 72-bit word)
AWG_MEM = 0x6000            # + sample * 2 + byte: [7:0], then [11:8] in the low nibble (committed on the odd byte)
ALL_FEATURES = frozenset({"awg"})
IDENT = b"TDG1"
VERSION = 2
AFE_DIV_INIT = 31


class TdGateware(Elaboratable):
    def __init__(self, features=ALL_FEATURES):
        # features: subset of {awg}; the capture is always present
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

    @staticmethod
    def _toggle_pulse(m, tgl):
        a1, a2, a3 = Signal(), Signal(), Signal()
        m.d.sync += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
        return a2 ^ a3

    def elaborate(self, platform):
        m = Module()
        m.domains.bus = ClockDomain("bus")
        g = SimpleNamespace()
        self._blocks(m, g)
        self._commands(m, g)
        self._config(m, g)
        self._afe(m, g)
        self._pwm_pll(m, g)
        self._protocol(m, g)
        self._reads(m, g)
        return m

    def _blocks(self, m, g):
        m.submodules.cap = cap = RawCapture()
        awg = SamplePlayer()
        if "awg" in self.features:
            m.submodules.awg = awg
        vars(g).update(cap=cap, awg=awg)

    def _commands(self, m, g):
        cap, awg = g.cap, g.awg
        # command bits (bus). capture start/stop and the AWG loop-start event cross to sync as toggles; AWG start/stop are bus pulses
        cmd = Signal(4)
        tg_cap = [Signal(name=f"tg{i}") for i in range(2)]      # cap start, cap stop
        ev_tg = Signal()
        m.d.comb += [cap.start.eq(self._toggle_pulse(m, tg_cap[0])), cap.stop.eq(self._toggle_pulse(m, tg_cap[1])),
                     cap.ev.eq(self._toggle_pulse(m, ev_tg))]
        m.d.comb += [awg.start.eq(cmd[2]), awg.stop.eq(cmd[3])]
        m.d.comb += [cap.a.eq(self.adc_a), cap.b.eq(self.adc_b)]
        evp = Signal()
        m.d.bus += evp.eq(awg.ev)
        with m.If(awg.ev & ~evp):
            m.d.bus += ev_tg.eq(~ev_tg)
        vars(g).update(cmd=cmd, tg_cap=tg_cap)

    def _config(self, m, g):
        cap, awg = g.cap, g.awg
        # config (bus domain, quasi-static for sync)
        r_once = Signal()
        r_dc_en = Signal(); r_mute = Signal(); r_p61 = Signal(2)
        r_last = Signal(11); r_div = Signal(16)
        m.d.comb += [cap.once.eq(r_once), awg.dc_en.eq(r_dc_en), awg.last.eq(r_last), awg.div.eq(r_div)]
        m.d.comb += [self.dac_d.eq(awg.dac), self.dac_pd.eq(~(awg.running | r_dc_en)), self.awg_mute.eq(r_mute),
                     self.p61.eq(r_p61)]
        vars(g).update(r_once=r_once, r_dc_en=r_dc_en, r_mute=r_mute, r_p61=r_p61, r_last=r_last, r_div=r_div)

    def _afe(self, m, g):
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
            with m.If(self._toggle_pulse(m, afe_tgl[c])):
                m.d.sync += pend.eq(1)
            with m.Elif(pend & ~sh.busy):
                m.d.sync += pend.eq(0)
            m.d.comb += [sh.value.eq(afe_val[c]), sh.go.eq(pend & ~sh.busy),
                         self.afe_ds[c].eq(sh.ds), self.afe_sclk[c].eq(sh.sclk), self.afe_latch[c].eq(sh.latch)]
        vars(g).update(afe_val=afe_val, afe_tgl=afe_tgl, r_afe_div=r_afe_div)

    def _pwm_pll(self, m, g):
        # offset PWM, FAST, PLL status
        r_pwm = [Signal(16, init=0x8000, name=f"r_pwm{c}") for c in (1, 2)]
        r_fast = Signal(3)
        pll_s = Signal()
        m.submodules.pll_sync = FFSynchronizer(self.pll_lock, pll_s, o_domain="bus")
        pcnt = Signal(14)    # aw2's 16-bit counter steps by 4: the low 2 bits of the PWM words are ignored
        m.d.bus += pcnt.eq(pcnt + 1)
        m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0][2:]), self.pwm_ch2.eq(pcnt >= r_pwm[1][2:])]
        m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1]), self.pwm2_oe.eq(r_fast[2])]
        vars(g).update(r_pwm=r_pwm, r_fast=r_fast, pll_s=pll_s)

    def _protocol(self, m, g):
        awg, cmd, tg_cap, r_once = g.awg, g.cmd, g.tg_cap, g.r_once
        r_dc_en, r_mute, r_p61, r_last = g.r_dc_en, g.r_mute, g.r_p61, g.r_last
        r_div, afe_val, afe_tgl, r_afe_div = g.r_div, g.afe_val, g.afe_tgl, g.r_afe_div
        r_pwm, r_fast = g.r_pwm, g.r_fast
        # ---- protocol engine (bus) ----
        phase = Signal(2); is_wr = Signal(); addr = Signal(16)
        in_data_rd = (phase == P_DATA) & ~is_wr
        aw_lo = Signal(8)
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
            w = [(R_CAPCFG, [r_once.eq(d[0])]),
                 (R_AWG_CTRL, [r_dc_en.eq(d[0]), r_mute.eq(d[3]), r_p61.eq(d[4:6])]),
                 (R_AWG_DC, [awg.dc[:8].eq(d)]), (R_AWG_DC + 1, [awg.dc[8:].eq(d[:4])]),
                 (R_AWG_LAST, [r_last[:8].eq(d)]), (R_AWG_LAST + 1, [r_last[8:].eq(d[:3])]),
                 (R_AWG_DIV, [r_div[:8].eq(d)]), (R_AWG_DIV + 1, [r_div[8:].eq(d)]),
                 (R_AFE1, [afe_val[1].eq(d), afe_tgl[1].eq(~afe_tgl[1])]),
                 (R_AFE2, [afe_val[0].eq(d), afe_tgl[0].eq(~afe_tgl[0])]),
                 (R_AFE_DIV, [r_afe_div.eq(d)]),
                 (R_PWM1L, [r_pwm[0][:8].eq(d)]), (R_PWM1H, [r_pwm[0][8:].eq(d)]),
                 (R_PWM2L, [r_pwm[1][:8].eq(d)]), (R_PWM2H, [r_pwm[1][8:].eq(d)]), (R_FAST, [r_fast.eq(d)])]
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
                        # AWG sample memory: 2 bytes per sample, committed on the odd byte
                        with m.If(addr[12:] == (AWG_MEM >> 12)):
                            with m.If(~addr[0]):
                                m.d.bus += aw_lo.eq(self.rx_data)
                            with m.Else():
                                m.d.comb += [awg.wr_en.eq(1), awg.wr_addr.eq(addr[1:12]),
                                             awg.wr_data.eq(Cat(aw_lo, self.rx_data[:4]))]
                        m.d.bus += addr[:8].eq(addr[:8] + 1)
        with m.If(self.tx_pop & in_data_rd):
            m.d.bus += addr[:8].eq(addr[:8] + 1)
        vars(g).update(phase=phase, is_wr=is_wr, addr=addr)

    def _reads(self, m, g):
        cap, awg, addr, pll_s, phase, is_wr = g.cap, g.awg, g.addr, g.pll_s, g.phase, g.is_wr
        # ---- reads: capture words (0x4000..0x5FFF), registers ----
        bsel = Signal(4); is_cap = Signal(); reg_byte = Signal(8)
        m.d.bus += [bsel.eq(addr[:4]), is_cap.eq(addr[13:] == (CAP_MEM >> 13))]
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
        put(RD_STATUS, Cat(cap_mir[:2], awg.running, Const(0, 5)), 1)
        put(RD_WP, cap_mir[2:], 2)
        rd[RD_VER] = Const(VERSION, 8); rd[RD_PLL] = pll_s
        for i, ch in enumerate(IDENT):
            rd[RD_IDENT + i] = Const(ch, 8)
        rd_arr = Array(rd)
        m.d.comb += reg_byte.eq(rd_arr[addr[:6]])
        m.d.comb += self.tx_data.eq(Mux(is_cap, Mux(bsel < 9, cap_byte, 0), reg_byte))
        m.d.comb += self.tx_en.eq((phase == P_DATA) & ~is_wr)


def emit(path, features=ALL_FEATURES):
    d = TdGateware(features)
    v = verilog.convert(d, name="td_gateware", ports=d.ports())
    Path(path).write_text(v)
    print(f"emitted {path} ({v.count(chr(10))} lines)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--emit")
    ap.add_argument("--features", default="awg", help="capture is always on")
    a = ap.parse_args()
    if a.emit:
        emit(a.emit, frozenset(x for x in a.features.split(",") if x))
