#!/usr/bin/env python3
"""can_gateware: CAN bus decoder personality for the Hantek 2D82 (awto-2000#391). Byte front-end, same port list as td_gateware.

Everything runs in the bus domain (62.5 MHz); the ADC bytes are registered in `sync` (125 MHz) and mirrored.
x = A - B (differential CAN-H / CAN-L) or A / B alone, Schmitt compared with MCU-set codes -> dominant -> CanDecoder -> EBR FIFO.
Reused from aw2 / T&D: byte-stream protocol engine, AFE 595 shifters, offset PWMs, FAST, PLL status, ident.
Register map: docs/hantek/fpga-can.md.

  can_gateware.py --emit can_gateware.v
"""
import argparse
from types import SimpleNamespace
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const, ClockDomain, ClockSignal, ResetSignal, signed
from amaranth.back import verilog
from amaranth.lib.cdc import FFSynchronizer
from amaranth.lib.memory import Memory

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE)); sys.path.insert(0, str(HERE.parent))
from afe_shift import AfeShift  # noqa: E402
from can_framer import CanFramer  # noqa: E402
from can_phy import CanPhy  # noqa: E402

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
R_AFE1, R_AFE2 = 0x1D00, 0x1D01
R_PWM1L, R_PWM1H, R_PWM2L, R_PWM2H, R_FAST = 0x1D10, 0x1D11, 0x1D12, 0x1D13, 0x1D20
R_CMD, R_CFG, R_RATE = 0x2000, 0x2001, 0x2002
R_THI, R_TLO, R_SNAPDIV = 0x2004, 0x2006, 0x2008
R_AWGLAST, R_AWGDIV = 0x2010, 0x2012    # AWG test source: length - 1 (9 bit), div (16 bit)
AWG_MEM = 0x6000             # + sample * 2: [7:0], then [11:8] on the odd byte
AWG_DEPTH = 512
SNAP_MEM = 0x4000            # + sample * 2 (B, A)
R_RD = 0x1F00                 # read window, 128 bytes
RD_STATUS, RD_COUNT, RD_RATE, RD_VER, RD_PLL, RD_IDENT = 0x00, 0x01, 0x02, 0x03, 0x04, 0x05
RD_NDROP, RD_SNAPWP, RD_TS = 0x0A, 0x0C, 0x0F
RD_HEAD = 0x20                # head record, 22 bytes (11 words, little endian)
REC_WORDS = 11
FIFO_REC = 128                # records (2048 words = 4 EBR)
IDENT = b"CAN1"
VERSION = 1
AFE_DIV_INIT = 31
# R_CMD bits (write 1 = pulse)
CMD_CLR, CMD_TS_SNAP, CMD_SNAP_ARM, CMD_SNAP_FORCE, CMD_AWG_START, CMD_AWG_STOP = range(6)
# R_CFG bits
CFG_DIFF, CFG_CHSEL, CFG_INV, CFG_EN = 0, 1, 2, 3
# status bits
ST_RES0, ST_ACTIVE, ST_NONEMPTY, ST_DROP, ST_FULL, ST_SNAP_DONE, ST_SNAP_BUSY = 0, 1, 2, 3, 4, 5, 6


class CanGateware(Elaboratable):
    def __init__(self, awg=False):
        self.awg = awg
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
        m.d.comb += [self.awg_mute.eq(0), self.p61.eq(0)]
        g = SimpleNamespace()
        self._regs(m, g)
        self._awg(m, g)
        self._compare(m, g)
        self._timestamp(m, g)
        self._decoder_fifo(m, g)
        self._afe_pwm(m, g)
        self._protocol(m, g)
        self._reads(m, g)
        return m

    def _regs(self, m, g):
        # ---- ADC capture registers (sync) and mirror (bus) ----
        a_s = Signal(8); b_s = Signal(8); a_b = Signal(8); b_b = Signal(8)
        m.d.sync += [a_s.eq(self.adc_a), b_s.eq(self.adc_b)]
        m.d.bus += [a_b.eq(a_s), b_b.eq(b_s)]

        # ---- config (bus) ----
        r_cfg = Signal(4); r_rate = Signal(2)
        r_thi = Signal(signed(9), init=0); r_tlo = Signal(signed(9), init=0)
        r_snapdiv = Signal(4)
        cmd = Signal(6)
        r_awglast = Signal(9); r_awgdiv = Signal(16)
        aw_lo = Signal(8); aw_we = Signal(); aw_wa = Signal(9); aw_wd = Signal(12)
        vars(g).update(a_b=a_b, b_b=b_b, r_cfg=r_cfg, r_rate=r_rate, r_thi=r_thi, r_tlo=r_tlo,
                       r_snapdiv=r_snapdiv, cmd=cmd, r_awglast=r_awglast, r_awgdiv=r_awgdiv,
                       aw_lo=aw_lo, aw_we=aw_we, aw_wa=aw_wa, aw_wd=aw_wd)

    def _awg(self, m, g):
        cmd, r_awglast, r_awgdiv, aw_wa, aw_wd, aw_we = g.cmd, g.r_awglast, g.r_awgdiv, g.aw_wa, g.aw_wd, g.aw_we
        arun = Signal()
        if not self.awg:
            m.d.comb += [self.dac_d.eq(0x800), self.dac_pd.eq(1)]
        else:
            # ---- AWG test source: loops the table, one sample per div + 1 bus clocks (div >= 1: EBR read takes 2 clocks) ----
            amem = Memory(shape=12, depth=AWG_DEPTH, init=[])
            m.submodules.awgmem = amem
            aw_wp = amem.write_port(domain="bus"); aw_rp = amem.read_port(domain="bus")
            ptr = Signal(9); acnt = Signal(16); aout = Signal(12, init=0x800)
            m.d.comb += [aw_wp.addr.eq(aw_wa), aw_wp.data.eq(aw_wd), aw_wp.en.eq(aw_we), aw_rp.addr.eq(ptr)]
            with m.If(cmd[CMD_AWG_STOP]):
                m.d.bus += arun.eq(0)
            with m.Elif(cmd[CMD_AWG_START]):
                m.d.bus += [arun.eq(1), ptr.eq(0), acnt.eq(2)]
            with m.Elif(arun):
                with m.If(acnt == 0):
                    m.d.bus += [acnt.eq(r_awgdiv), aout.eq(aw_rp.data), ptr.eq(Mux(ptr == r_awglast, 0, ptr + 1))]
                with m.Else():
                    m.d.bus += acnt.eq(acnt - 1)
            m.d.comb += [self.dac_d.eq(aout), self.dac_pd.eq(~arun)]
        vars(g).update(arun=arun)

    def _compare(self, m, g):
        r_cfg, a_b, b_b, r_thi, r_tlo = g.r_cfg, g.a_b, g.b_b, g.r_thi, g.r_tlo
        # ---- compare ----
        x = Signal(signed(9)); xr = Signal(signed(9)); dom = Signal(); dom_s = Signal()
        raw = Mux(r_cfg[CFG_DIFF], a_b - b_b, Mux(r_cfg[CFG_CHSEL], b_b, a_b))
        m.d.bus += xr.eq(raw)
        m.d.comb += x.eq(xr)
        inv = r_cfg[CFG_INV]
        with m.If(x > r_thi):
            m.d.bus += dom.eq(~inv)
        with m.Elif(x < r_tlo):
            m.d.bus += dom.eq(inv)
        m.d.bus += dom_s.eq(dom)
        vars(g).update(dom_s=dom_s)

    def _timestamp(self, m, g):
        cmd = g.cmd
        # ---- timestamp: tick = microsecond in bus clocks ----
        ts = Signal(24); acc = Signal(8); snap = Signal(24)
        m.d.bus += acc.eq(Mux(acc + 2 >= 125, acc + 2 - 125, acc + 2))
        with m.If(acc + 2 >= 125):
            m.d.bus += ts.eq(ts + 1)
        with m.If(cmd[CMD_TS_SNAP]):
            m.d.bus += snap.eq(ts)
        vars(g).update(ts=ts, snap=snap)

    def _decoder_fifo(self, m, g):
        dom_s, r_cfg, r_rate, ts = g.dom_s, g.r_cfg, g.r_rate, g.ts
        cmd, a_b, b_b, r_snapdiv = g.cmd, g.a_b, g.b_b, g.r_snapdiv
        # ---- decoder, stats, FIFO ----
        m.submodules.dec = dec = CanFramer()
        m.submodules.phy = phy = CanPhy()
        m.d.comb += [dec.dom.eq(dom_s), dec.en.eq(r_cfg[CFG_EN]), dec.rate.eq(r_rate), dec.ts_now.eq(ts),
                     dec.clr.eq(cmd[CMD_CLR])]
        m.d.comb += [phy.a.eq(a_b), phy.b.eq(b_b), phy.dom.eq(dom_s), 
                     phy.snap_force.eq(cmd[CMD_SNAP_FORCE]), phy.snap_arm.eq(cmd[CMD_SNAP_ARM]), phy.snap_div.eq(r_snapdiv)]

        mem = Memory(shape=16, depth=FIFO_REC * 16, init=[])
        m.submodules.fifo = mem
        # unbound call: a local load after the store would fuse it and the tracer would lose the port name
        wp_port = mem.write_port(domain="bus"); rd_port = Memory.read_port(mem, domain="bus")
        wp = Signal((FIFO_REC - 1).bit_length()); rp = Signal((FIFO_REC - 1).bit_length())
        count = Signal((FIFO_REC - 1).bit_length()); m.d.comb += count.eq(wp - rp)
        m.d.comb += dec.slot_free.eq((wp + 1)[:wp.shape().width] != rp)
        m.d.comb += [wp_port.addr.eq(Cat(dec.waddr, wp)), wp_port.data.eq(dec.wdata), wp_port.en.eq(dec.wen)]
        with m.If(cmd[CMD_CLR]):
            m.d.bus += [wp.eq(0), rp.eq(0)]
        with m.Elif(dec.commit):
            m.d.bus += wp.eq(wp + 1)
        drop_sticky = Signal()
        with m.If(cmd[CMD_CLR]):
            m.d.bus += drop_sticky.eq(0)
        with m.Elif(dec.lost_flag):
            m.d.bus += drop_sticky.eq(1)
        vars(g).update(dec=dec, phy=phy, rd_port=rd_port, rp=rp, count=count, drop_sticky=drop_sticky)

    def _afe_pwm(self, m, g):
        # ---- AFE (reused) ----
        def toggle_pulse(tgl):
            a1, a2, a3 = Signal(), Signal(), Signal()
            m.d.bus += [a1.eq(tgl), a2.eq(a1), a3.eq(a2)]
            return a2 ^ a3
        afe_val = [Signal(8, name=f"u{c}_val") for c in (1, 7)]
        afe_tgl = [Signal(name=f"u{c}_tgl") for c in (1, 7)]
        pre = Signal(5); afe_step = Signal()          # shift step every 32 bus clocks: AFE_DIV_INIT = 31
        m.d.comb += afe_step.eq(pre == 0)
        m.d.bus += pre.eq(pre - 1)
        for c in range(2):
            sh = AfeShift()
            m.submodules[f"u{(1, 7)[c]}"] = sh
            m.d.comb += [sh.step.eq(afe_step)]
            pend = Signal(name=f"u{(1, 7)[c]}_pend")
            with m.If(toggle_pulse(afe_tgl[c])):
                m.d.bus += pend.eq(1)
            with m.Elif(pend & ~sh.busy):
                m.d.bus += pend.eq(0)
            m.d.comb += [sh.value.eq(afe_val[c]), sh.go.eq(pend & ~sh.busy),
                         self.afe_ds[c].eq(sh.ds), self.afe_sclk[c].eq(sh.sclk), self.afe_latch[c].eq(sh.latch)]
        r_pwm = [Signal(16, init=0x8000, name=f"r_pwm{c}") for c in (1, 2)]
        r_fast = Signal(3)
        pll_s = Signal()
        m.submodules.pll_sync = FFSynchronizer(self.pll_lock, pll_s, o_domain="bus")
        pcnt = Signal(14)
        m.d.bus += pcnt.eq(pcnt + 1)
        m.d.bus += [self.pwm_ch1.eq(pcnt >= r_pwm[0][2:]), self.pwm_ch2.eq(pcnt >= r_pwm[1][2:])]
        m.d.comb += [self.fast_ch1.eq(r_fast[0]), self.fast_ch2.eq(r_fast[1]), self.pwm2_oe.eq(r_fast[2])]
        vars(g).update(afe_val=afe_val, afe_tgl=afe_tgl, r_pwm=r_pwm, r_fast=r_fast, pll_s=pll_s)

    def _protocol(self, m, g):
        cmd, r_cfg, r_rate, r_thi = g.cmd, g.r_cfg, g.r_rate, g.r_thi
        r_tlo, r_snapdiv, r_awglast, r_awgdiv = g.r_tlo, g.r_snapdiv, g.r_awglast, g.r_awgdiv
        afe_val, afe_tgl, r_pwm, r_fast = g.afe_val, g.afe_tgl, g.r_pwm, g.r_fast
        aw_lo, aw_we, aw_wa, aw_wd = g.aw_lo, g.aw_we, g.aw_wa, g.aw_wd
        rp, count = g.rp, g.count
        # ---- protocol engine (bus) ----
        phase = Signal(2); is_wr = Signal(); addr = Signal(16)
        in_data_rd = (phase == P_DATA) & ~is_wr

        def paged(a, entries):
            with m.Switch(a[8:]):
                for pg in sorted({ad >> 8 for ad, _ in entries}):
                    with m.Case(pg):
                        with m.Switch(a[:8]):
                            for ad, v in entries:
                                if ad >> 8 == pg:
                                    with m.Case(ad & 0xFF):
                                        m.d.bus += v

        m.d.comb += cmd.eq(0)

        def decode_write(a, d):
            w = [(R_CFG, [r_cfg.eq(d[:4])]), (R_RATE, [r_rate.eq(d[:2])]),
                 (R_THI, [r_thi[:8].eq(d)]), (R_THI + 1, [r_thi[8:].eq(d[:1])]),
                 (R_TLO, [r_tlo[:8].eq(d)]), (R_TLO + 1, [r_tlo[8:].eq(d[:1])]),
                 (R_SNAPDIV, [r_snapdiv.eq(d[:4])]),
                 (R_AWGLAST, [r_awglast[:8].eq(d)]), (R_AWGLAST + 1, [r_awglast[8:].eq(d[:1])]),
                 (R_AWGDIV, [r_awgdiv[:8].eq(d)]), (R_AWGDIV + 1, [r_awgdiv[8:].eq(d)]),
                 (R_AFE1, [afe_val[1].eq(d), afe_tgl[1].eq(~afe_tgl[1])]),
                 (R_AFE2, [afe_val[0].eq(d), afe_tgl[0].eq(~afe_tgl[0])]),
                                  (R_PWM1L, [r_pwm[0][:8].eq(d)]), (R_PWM1H, [r_pwm[0][8:].eq(d)]),
                 (R_PWM2L, [r_pwm[1][:8].eq(d)]), (R_PWM2H, [r_pwm[1][8:].eq(d)]), (R_FAST, [r_fast.eq(d)])]
            paged(a, w)
            with m.If(a == R_CMD):
                m.d.comb += cmd.eq(d[:6])

        pop_pend = Signal()
        with m.If(self.frame_end):
            m.d.bus += phase.eq(P_CMD)
            with m.If(pop_pend):
                m.d.bus += [rp.eq(rp + 1), pop_pend.eq(0)]
        with m.Elif(self.rx_valid):
            with m.Switch(phase):
                with m.Case(P_CMD):
                    m.d.bus += [is_wr.eq(self.rx_data == CMD_WRITE), phase.eq(P_AHI), pop_pend.eq(0)]
                with m.Case(P_AHI):
                    m.d.bus += [addr[8:].eq(self.rx_data), phase.eq(P_ALO)]
                with m.Case(P_ALO):
                    m.d.bus += [addr[:8].eq(self.rx_data), phase.eq(P_DATA)]
                with m.Case(P_DATA):
                    with m.If(is_wr):
                        decode_write(addr, self.rx_data)
                        with m.If(addr[13:] == (AWG_MEM >> 13)):
                            with m.If(~addr[0]):
                                m.d.bus += aw_lo.eq(self.rx_data)
                            with m.Else():
                                m.d.comb += [aw_we.eq(1), aw_wa.eq(addr[1:10]), aw_wd.eq(Cat(aw_lo, self.rx_data[:4]))]
                        m.d.bus += addr[:8].eq(addr[:8] + 1)
        with m.If(self.tx_pop & in_data_rd):
            m.d.bus += addr[:8].eq(addr[:8] + 1)
            with m.If((addr == R_RD + RD_HEAD + 2 * REC_WORDS - 1) & (count != 0)):
                m.d.bus += pop_pend.eq(1)
        vars(g).update(phase=phase, is_wr=is_wr, addr=addr)

    def _reads(self, m, g):
        rd_port, rp, addr, phy = g.rd_port, g.rp, g.addr, g.phy
        dec, arun, count, drop_sticky = g.dec, g.arun, g.count, g.drop_sticky
        r_rate, pll_s, snap, phase = g.r_rate, g.pll_s, g.snap, g.phase
        is_wr = g.is_wr
        # ---- reads ----
        m.d.comb += rd_port.addr.eq(Cat(addr[1:5], rp))
        bsel0 = Signal(); is_head = Signal()
        m.d.bus += [bsel0.eq(addr[0]), is_head.eq((addr[7:] == (R_RD >> 7)) & (addr[:7] >= RD_HEAD) & (addr[:7] < RD_HEAD + 2 * REC_WORDS))]
        is_snap = Signal(); m.d.bus += is_snap.eq(addr[13:] == (SNAP_MEM >> 13))
        m.d.comb += phy.snap_addr.eq(addr[1:10])
        head_byte = Mux(bsel0, rd_port.data[8:], rd_port.data[:8])
        snap_byte = Mux(bsel0, phy.snap_data[8:], phy.snap_data[:8])
        rd = [Const(0, 8)] * 128
        def put(off, sig, n):
            for i in range(n):
                rd[off + i] = sig[8 * i:8 * i + 8]
        put(RD_STATUS, Cat(arun, dec.active, count != 0, drop_sticky, ~dec.slot_free, phy.snap_done, phy.snap_busy, Const(0, 1)), 1)
        put(RD_COUNT, Cat(count, Const(0, 1)), 1)
        put(RD_RATE, Cat(r_rate, Const(0, 6)), 1)
        rd[RD_VER] = Const(VERSION, 8); rd[RD_PLL] = pll_s
        for i, ch in enumerate(IDENT):
            rd[RD_IDENT + i] = Const(ch, 8)
        put(RD_NDROP, dec.n_drop, 2); put(RD_SNAPWP, phy.snap_wp, 2)
        put(RD_TS, snap, 3)
        reg_byte = Signal(8)
        with m.Switch(addr[:7]):
            for off, v in enumerate(rd):
                if not (isinstance(v, Const) and v.value == 0):
                    with m.Case(off):
                        m.d.comb += reg_byte.eq(v)
        m.d.comb += self.tx_data.eq(Mux(is_snap, snap_byte, Mux(is_head, head_byte, reg_byte)))
        m.d.comb += self.tx_en.eq((phase == P_DATA) & ~is_wr)


def emit(path, awg=False):
    d = CanGateware(awg)
    v = verilog.convert(d, name="can_gateware", ports=d.ports())
    Path(path).write_text(v)
    print(f"emitted {path} ({v.count(chr(10))} lines)")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--emit")
    ap.add_argument("--awg", action="store_true", help="bench test source: AWG plays an MCU-written 512 x 12 table (not in the product image)")
    a = ap.parse_args()
    if a.emit:
        emit(a.emit, a.awg)
