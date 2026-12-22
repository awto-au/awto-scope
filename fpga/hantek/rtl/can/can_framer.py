"""CAN framer (Amaranth, bus domain 62.5 MHz): bit timing, de-stuffing and frame boundaries of classical CAN (ISO 11898-1).
Field parsing and the CRC-15 run in the MCU (code/lib/src/can_parse.c): the FPGA budget (1280 LUT4) and the MCU flash
slot hold the image, so the FPGA does only what needs the sample clock.

- Input: dominant level (Schmitt output). Bit timing in 8 ns units, advanced 2 per bus clock (1 Mbit/s = 125 units = 62.5 clocks).
  Rates 1M / 500k / 250k / 125k (rate register, set by the MCU).
- Sample point 87.5 % (CiA 301), 16 time quanta per bit, SJW = 2 quanta (= Phase_Seg2): sp = P - P/8, sjw = P/8.
  Tolerance (ISO 11898-1): df <= min(PS1, PS2) / (2 (13 tbit - PS2)) = 0.485 %.
- Hard sync at SOF; resync on recessive-to-dominant edges only: an edge before the sample point retards by at most SJW,
  an edge after it (at most SJW early by construction) restarts the bit.
- A frame starts at a dominant SOF after bus idle (11 recessive sample points) and ends at the first stuff violation:
  6 equal bits where a stuff bit is due. EOF / ACK delimiter give a recessive violation (normal end), an error flag a
  dominant one. After the end the framer waits for bus idle again; a recessive violation counts 6 of the 11 bits already.
- Stored per frame (16 words in the FIFO): w0 header, w1..w2 timestamp (us at SOF, 24 bit), w3..w10 destuffed bits, SOF first
  (LSB first, 16 per word, the last word holds the remaining bits in its top bits). 128 bits at most; more sets `overlong`.
Header w0: [7:0] bit count (<= 128), [8] violation was dominant, [9] overlong, [10] lost frames before this one,
[12:11] rate index, [15] valid.
"""
from types import SimpleNamespace
from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const

P_TAB = (125, 250, 500, 1000)
(S_IDLE, S_ERRWAIT, S_SOF, S_BODY) = range(4)
IDLE_BITS = 11    # recessive bit times = bus idle (ISO 11898-1 bus integration)
MAX_BITS = 128
REC_WORDS = 11    # header, 2 timestamp, 8 bit words


class CanFramer(Elaboratable):
    def __init__(self):
        self.dom = Signal()
        self.en = Signal(init=1)
        self.rate = Signal(2)              # rate index 0..3 = 1M, 500k, 250k, 125k
        self.ts_now = Signal(24)
        self.clr = Signal()
        self.slot_free = Signal()
        self.wen = Signal(); self.waddr = Signal(4); self.wdata = Signal(16)    # record words into the FIFO slot
        self.commit = Signal()             # one clock after the last word: advance the write pointer
        self.n_drop = Signal(16)
        self.active = Signal(); self.smp = Signal()
        self.lost_flag = Signal()

    def elaborate(self, platform):
        m = Module()
        g = SimpleNamespace()
        self._rate_consts(m, g)
        self._bit_timing(m, g)
        self._frame(m, g)
        return m

    def _rate_consts(self, m, g):
        dom = self.dom; state = Signal(2, init=S_ERRWAIT); smp = self.smp
        self.state = state
        cb = Signal(); m.d.comb += cb.eq(~dom)
        # per-rate constants; flags are computed from cnt and used one clock later, so thresholds are 2 units lower
        k_sp2 = Signal(10); k_p4 = Signal(10); k_sjw1 = Signal(10); k_sub_sjw = Signal(10); k_sub_p = Signal(10)
        with m.Switch(self.rate):
            for i, p in enumerate(P_TAB):
                with m.Case(i):
                    sp_, sjw_ = p - (p >> 3), p >> 3
                    m.d.comb += [k_sp2.eq(sp_ - 2), k_p4.eq(p - 4), k_sjw1.eq(sjw_ - 1), k_sub_sjw.eq(sjw_ - 2), k_sub_p.eq(p - 2)]
        prev = Signal(); m.d.bus += prev.eq(dom)
        fall = Signal(); m.d.comb += fall.eq(dom & ~prev)
        last_cb = Signal(init=1)
        vars(g).update(state=state, smp=smp, cb=cb, k_sp2=k_sp2, k_p4=k_p4, k_sjw1=k_sjw1,
                       k_sub_sjw=k_sub_sjw, k_sub_p=k_sub_p, fall=fall, last_cb=last_cb)

    def _bit_timing(self, m, g):
        state, smp, k_sp2, k_p4 = g.state, g.smp, g.k_sp2, g.k_p4
        k_sjw1, k_sub_sjw, k_sub_p, fall = g.k_sjw1, g.k_sub_sjw, g.k_sub_p, g.fall
        last_cb = g.last_cb
        # ---- bit timing ----
        cnt = Signal(10); sampled = Signal()
        ge_sp = Signal(); end_f = Signal(); gt_sjw = Signal(); jump = Signal(); new_bit = Signal()
        waiting = (state == S_IDLE) | (state == S_ERRWAIT)
        edge_ok = Signal(); m.d.comb += edge_ok.eq(~waiting & fall & last_cb & (state != S_SOF))
        wfall = Signal(); early = Signal(); late = Signal()
        m.d.comb += [wfall.eq(waiting & fall), early.eq(edge_ok & ge_sp), late.eq(edge_ok & ~ge_sp)]
        m.d.comb += [jump.eq(wfall | early | late), new_bit.eq(wfall | early | (end_f & ~jump))]
        hold = Signal(); m.d.comb += hold.eq(jump | end_f)    # cnt restarts next clock: the flags of the old count do not apply
        m.d.bus += [ge_sp.eq(~hold & (cnt >= k_sp2)), end_f.eq(~hold & (cnt >= k_p4)), gt_sjw.eq(~hold & (cnt >= k_sjw1))]
        m.d.bus += cnt.eq(Mux(wfall | early, 2, Mux(late, Mux(gt_sjw, cnt - k_sub_sjw, 2), Mux(end_f, cnt - k_sub_p, cnt + 2))))
        m.d.comb += smp.eq((state != S_IDLE) & ~sampled & ge_sp)
        with m.If(new_bit):
            m.d.bus += sampled.eq(0)
        with m.Elif(smp):
            m.d.bus += sampled.eq(1)
        m.d.comb += self.active.eq(~waiting)

    def _frame(self, m, g):
        state, smp, cb, fall, last_cb = g.state, g.smp, g.cb, g.fall, g.last_cb
        # ---- frame ----
        last = Signal(); run = Signal(3); nb = Signal(8); sr = Signal(16); ts_sof = Signal(24)
        rec_n = Signal(4); viol_dom = Signal(); overlong = Signal(); rec_ok = Signal()
        ending = Signal(); ek = Signal(2)
        m.d.comb += self.wen.eq(0)
        with m.If(self.clr | ~self.en):
            m.d.bus += [state.eq(S_ERRWAIT), self.n_drop.eq(0), self.lost_flag.eq(0), ending.eq(0)]
        with m.Else():
            with m.If(state == S_ERRWAIT):
                with m.If(smp):
                    m.d.bus += rec_n.eq(Mux(cb, rec_n + 1, 0))
                    with m.If(cb & (rec_n == IDLE_BITS - 1)):
                        m.d.bus += state.eq(S_IDLE)
            with m.If(state == S_IDLE):
                m.d.bus += rec_n.eq(0)
                with m.If(fall):
                    m.d.bus += [state.eq(S_SOF), ts_sof.eq(self.ts_now), last.eq(0), run.eq(1), last_cb.eq(1), nb.eq(0),
                                overlong.eq(0), rec_ok.eq(self.slot_free)]
            with m.If(smp & (state == S_SOF)):
                m.d.bus += last_cb.eq(cb)
                with m.If(cb == 0):
                    m.d.bus += [state.eq(S_BODY), sr.eq(Cat(sr[1:], Const(0, 1))), nb.eq(1)]
                with m.Else():
                    m.d.bus += state.eq(S_IDLE)
            with m.If(smp & (state == S_BODY)):
                m.d.bus += last_cb.eq(cb)
                with m.If(run == 5):                       # a stuff bit is due
                    m.d.bus += [last.eq(cb), run.eq(1)]
                    with m.If(cb == last):                 # 6 equal bits: end of frame / error flag
                        m.d.bus += [viol_dom.eq(cb == 0), ending.eq(1), ek.eq(0), state.eq(S_ERRWAIT), rec_n.eq(Mux(cb, 6, 0))]
                with m.Else():
                    m.d.bus += [last.eq(cb), run.eq(Mux(cb == last, run + 1, 1))]
                    with m.If(nb < MAX_BITS):
                        m.d.bus += [sr.eq(Cat(sr[1:], cb)), nb.eq(nb + 1)]
                    with m.Else():
                        m.d.bus += overlong.eq(1)
        # a full word is written as soon as its 16th bit is in sr (nb counts bits stored, nb[:4] == 0 after a multiple of 16)
        wr_full_d = Signal(); m.d.bus += wr_full_d.eq(smp & (state == S_BODY) & (run != 5) & (nb < MAX_BITS))
        m.d.comb += [self.commit.eq(0), self.waddr.eq(0), self.wdata.eq(0)]
        with m.If(wr_full_d & rec_ok & (nb[:4] == 0)):
            m.d.comb += [self.wen.eq(1), self.waddr.eq(2 + (nb >> 4)), self.wdata.eq(sr)]
        # end sequence: partial word, timestamp, header
        with m.If(ending):
            m.d.bus += ek.eq(ek + 1)
            with m.Switch(ek):
                with m.Case(0):
                    with m.If(rec_ok & (nb[:4] != 0)):
                        m.d.comb += [self.wen.eq(1), self.waddr.eq(3 + (nb >> 4)), self.wdata.eq(sr)]
                with m.Case(1):
                    with m.If(rec_ok):
                        m.d.comb += [self.wen.eq(1), self.waddr.eq(1), self.wdata.eq(ts_sof[:16])]
                with m.Case(2):
                    with m.If(rec_ok):
                        m.d.comb += [self.wen.eq(1), self.waddr.eq(2), self.wdata.eq(ts_sof[16:])]
                with m.Case(3):
                    with m.If(rec_ok):
                        m.d.comb += [self.wen.eq(1), self.waddr.eq(0),
                                     self.wdata.eq(Cat(nb, viol_dom, overlong, self.lost_flag, self.rate, Const(0, 2), Const(1, 1)))]
                        m.d.comb += self.commit.eq(1)
                    with m.Else():
                        m.d.bus += [self.n_drop.eq(self.n_drop + 1), self.lost_flag.eq(1)]
                    m.d.bus += ending.eq(0)
                    with m.If(rec_ok):
                        m.d.bus += self.lost_flag.eq(0)
