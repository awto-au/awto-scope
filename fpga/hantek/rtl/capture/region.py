#!/usr/bin/env python3
"""Pooled-EBR capture regions: ring, segments, roll, metadata header, write arbiter (awto-2000#325, #316).

Pool = one linear space of POOL_WORDS x 18 b (7 EBR); the CPU gives each channel `base`, `dlen`, `stride`, `nseg_m1`.
- Slot (one segment) = 12 header words at `sbase`, then a ring of `dlen` data words at `sbase + 12`.
  `stride` = dlen + 12; slot i starts at base + i * stride. base, dlen multiples of 4 (raw group = 4 words).
- States: IDLE -> (arm) FILL -> (trig) POST -> (post_done) close slot. Close writes the header (meta.py), then the next
  slot goes to FILL, or DONE after the last slot / `stop`. `trig_en` = FILL and the previous header written.
- Trigger in: `trig` (+ `real`, `phase`) opens POST; `hit` + `off` latch `wp` / offset where the trigger word is written.
  `rearm` pulses at close when another slot follows (engine arm, RawPack.restart, DigEnc.clr); a partial group is dropped.
- Roll (roll = 1, nseg_m1 = 0): no trigger; `fill` = unread words; CPU ring read offset = wp - fill (mod dlen);
  `rd_ack` / `rd_n` frees words. A write at fill == dlen overwrites the oldest word: overrun flag, `lost` counts it.
  `stop` closes the slot (header written) and ends the capture.
- Write arbiter: per-channel word FIFO (depth DEPTH, a full FIFO drops the word: adrop, lost); channel A / B alternate;
  header words only when no data word waits.
Self-check: python3 region.py  (log <repo>/tmp/logs/capture_region.log)
"""
import sys
from pathlib import Path

from amaranth import Array, Cat, Const, Elaboratable, Module, Mux, Signal
from amaranth.lib.memory import Memory

sys.path.insert(0, str(Path(__file__).resolve().parent))
import meta  # noqa: E402
import raw_pack  # noqa: E402

POOL_WORDS = 3584
HDR = meta.HDR_WORDS
IDLE, FILL, POST, DONE = range(4)


class Region(Elaboratable):
    def __init__(self, ch=0, crc=True, roll=True):
        self.ch = ch
        self.with_crc = crc
        self.with_roll = roll
        # config (CPU registers, static while armed)
        self.base = Signal(12)
        self.dlen = Signal(12)
        self.stride = Signal(12)
        self.nseg_m1 = Signal(8)
        self.roll = Signal()
        self.enc = Signal(2)
        self.dmode = Signal(2)
        self.il = Signal()
        self.rate_sel = Signal(4)
        self.n_m1 = Signal(24)
        self.shift = Signal(5)
        # control
        self.arm = Signal()
        self.stop = Signal()
        self.rd_ack = Signal()
        self.rd_n = Signal(12)
        # encoder side
        self.w = Signal(18)
        self.w_stb = Signal()
        self.hit = Signal()            # this clock's write pointer is where the trigger word is (raw: with trig)
        self.off = Signal(16)          # trigger offset inside that word / group
        self.partial = Signal(5)       # digital flush: samples in the last partial LIT
        self.real = Signal()
        self.phase = Signal(24)
        # trigger engine side
        self.trig = Signal()
        self.post_done = Signal()
        self.trig_en = Signal()
        self.rearm = Signal()          # pulse at close when another slot follows: engine arm, encoder restart
        self.ts = Signal(40)
        # arbiter side
        self.push = Signal()
        self.push_addr = Signal(12)
        self.push_data = Signal(18)
        self.drop = Signal()
        self.h_req = Signal()
        self.h_addr = Signal(12)
        self.h_data = Signal(18)
        self.h_gnt = Signal()
        # status
        self.state = Signal(2)
        self.seg = Signal(8)
        self.wp = Signal(12)
        self.fill = Signal(12)
        self.wrapped = Signal()
        self.overrun = Signal()
        self.adrop = Signal()
        self.lost = Signal(8)
        self.hdr_busy = Signal()

    def elaborate(self, platform):
        m = Module()
        sbase, dstart, rem = Signal(12), Signal(12), Signal(12)
        stop_p, pd_p = Signal(), Signal()
        # staged by events
        tv_s, real_s, ts_s, ph_s, part_s = Signal(), Signal(), Signal(40), Signal(24), Signal(5)
        twp_s, toff_s = Signal(12), Signal(16)
        end_s, wrap_s, ovr_s, adr_s, lost_s, seg_s = Signal(12), Signal(), Signal(), Signal(), Signal(8), Signal(8)
        hb, hk, crc = Signal(12), Signal(4), Signal(16, reset=meta.INIT)

        in_fill, in_post = self.state == FILL, self.state == POST
        m.d.comb += [self.trig_en.eq(in_fill & ~self.hdr_busy),
                     self.push.eq(self.w_stb & (in_fill | in_post)),
                     self.push_addr.eq(self.wp), self.push_data.eq(self.w)]

        # ---- write pointer / fill
        last = rem == 1
        wp_n, rem_n, wrap_ev = Signal(12), Signal(12), Signal()
        m.d.comb += [wp_n.eq(self.wp), rem_n.eq(rem), wrap_ev.eq(0)]
        with m.If(self.push):
            m.d.comb += [wp_n.eq(Mux(last, dstart, self.wp + 1)), rem_n.eq(Mux(last, self.dlen, rem - 1)),
                         wrap_ev.eq(last)]
        ovr_ev = (self.push & self.roll & (self.fill == self.dlen)) if self.with_roll else Const(0, 1)
        wrapped_n = self.wrapped | wrap_ev
        overrun_n = self.overrun | ovr_ev
        adrop_n = self.adrop | self.drop
        lost_n = Mux((ovr_ev | self.drop) & (self.lost != 255), self.lost + 1, self.lost)
        fill_n = (self.fill + (self.push & ~ovr_ev) - Mux(self.rd_ack, self.rd_n, 0)) if self.with_roll else self.fill

        m.d.sync += [self.wp.eq(wp_n), rem.eq(rem_n), self.wrapped.eq(wrapped_n), self.overrun.eq(overrun_n),
                     self.adrop.eq(adrop_n), self.lost.eq(lost_n), self.fill.eq(fill_n)]

        # ---- control
        close, stopping = Signal(), Signal()
        want = self.post_done | pd_p | self.stop | stop_p
        m.d.comb += [stopping.eq((self.stop | stop_p) & (in_fill | in_post) & ~self.hdr_busy),
                     close.eq(want & (in_fill | in_post) & ~self.hdr_busy)]
        with m.If(self.stop):
            m.d.sync += stop_p.eq(1)
        with m.If(self.post_done & (in_fill | in_post)):
            m.d.sync += pd_p.eq(1)
        with m.If(self.hit & (in_fill | in_post)):
            m.d.sync += [twp_s.eq(self.wp), toff_s.eq(self.off)]
        sbase_n, dstart_n = Signal(12), Signal(12)
        m.d.comb += [sbase_n.eq(sbase + self.stride), dstart_n.eq(sbase_n + HDR)]

        with m.If(self.arm & ((self.state == IDLE) | (self.state == DONE)) & ~self.hdr_busy):
            m.d.sync += [self.state.eq(FILL), self.seg.eq(0), sbase.eq(self.base), dstart.eq(self.base + HDR),
                         self.wp.eq(self.base + HDR), rem.eq(self.dlen), self.wrapped.eq(0), self.overrun.eq(0),
                         self.adrop.eq(0), self.lost.eq(0), self.fill.eq(0), stop_p.eq(0), pd_p.eq(0)]
        with m.Elif(in_fill & self.trig & ~self.hdr_busy):
            m.d.sync += [self.state.eq(POST), tv_s.eq(1), real_s.eq(self.real), ts_s.eq(self.ts), ph_s.eq(self.phase)]
        with m.Elif(close):
            m.d.sync += [end_s.eq(wp_n), wrap_s.eq(wrapped_n), ovr_s.eq(overrun_n), adr_s.eq(adrop_n),
                         lost_s.eq(lost_n), seg_s.eq(self.seg), hb.eq(sbase), hk.eq(0), crc.eq(meta.INIT),
                         self.hdr_busy.eq(1), stop_p.eq(0), pd_p.eq(0), part_s.eq(self.partial)]
            with m.If(in_fill):
                m.d.sync += [tv_s.eq(0), real_s.eq(0), ts_s.eq(self.ts), twp_s.eq(0), toff_s.eq(0), ph_s.eq(0)]
            m.d.comb += self.rearm.eq(~stopping & (self.seg != self.nseg_m1))
            with m.If(stopping | (self.seg == self.nseg_m1)):
                m.d.sync += self.state.eq(DONE)
            with m.Else():
                m.d.sync += [self.state.eq(FILL), self.seg.eq(self.seg + 1), sbase.eq(sbase_n),
                             dstart.eq(dstart_n), self.wp.eq(dstart_n), rem.eq(self.dlen), self.wrapped.eq(0)]
        self._header(m, tv_s, real_s, ts_s, ph_s, part_s, twp_s, toff_s, end_s, wrap_s, ovr_s, adr_s, lost_s,
                     seg_s, hb, hk, crc)
        return m

    def _header(self, m, tv_s, real_s, ts_s, ph_s, part_s, twp_s, toff_s, end_s, wrap_s, ovr_s, adr_s, lost_s,
                seg_s, hb, hk, crc):
        # ---- header writer
        hv = {"fmt": Const(meta.FMT, 4), "ch": Const(self.ch, 1), "enc": self.enc, "dmode": self.dmode, "il": self.il,
              "roll": self.roll, "tv": tv_s, "real": real_s, "partial": part_s, "wrapped": wrap_s, "overrun": ovr_s, "adrop": adr_s, "lost": lost_s,
              "rate_sel": self.rate_sel, "n_m1": self.n_m1, "shift": self.shift, "seg_idx": seg_s,
              "nseg_m1": self.nseg_m1, "trig_wp": twp_s, "trig_off": toff_s,
              "trig_phase": ph_s, "end_wp": end_s, "ts": ts_s}
        bits = Cat(*[hv[n] for n, _ in meta.FIELDS])
        words = Array([bits[18 * i:18 * i + 18] for i in range(meta.DATA_WORDS)])
        ms, mw = meta.crc_matrix()
        word_k = Signal(18)
        m.d.comb += word_k.eq(words[hk])
        crc_n = Signal(16)
        if self.with_crc:
            m.d.comb += crc_n.eq(Cat(*[(crc & ms[j]).xor() ^ (word_k & mw[j]).xor() for j in range(16)]))
        m.d.comb += [self.h_req.eq(self.hdr_busy), self.h_addr.eq(hb),
                     self.h_data.eq(Mux(hk == meta.DATA_WORDS, crc, word_k))]
        with m.If(self.hdr_busy & self.h_gnt):
            m.d.sync += [hb.eq(hb + 1), hk.eq(hk + 1)]
            with m.If(hk != meta.DATA_WORDS):
                m.d.sync += crc.eq(crc_n)
            with m.Else():
                m.d.sync += self.hdr_busy.eq(0)


class WriteArb(Elaboratable):
    """N channels: data FIFO each + header port each -> one pool write port."""

    def __init__(self, n=2, depth=1):
        self.n, self.depth = n, depth
        self.push = [Signal(name=f"push{i}") for i in range(n)]
        self.push_addr = [Signal(12, name=f"paddr{i}") for i in range(n)]
        self.push_data = [Signal(18, name=f"pdata{i}") for i in range(n)]
        self.drop = [Signal(name=f"drop{i}") for i in range(n)]
        self.h_req = [Signal(name=f"hreq{i}") for i in range(n)]
        self.h_addr = [Signal(12, name=f"haddr{i}") for i in range(n)]
        self.h_data = [Signal(18, name=f"hdata{i}") for i in range(n)]
        self.h_gnt = [Signal(name=f"hgnt{i}") for i in range(n)]
        self.we = Signal()
        self.addr = Signal(12)
        self.data = Signal(18)

    def elaborate(self, platform):
        m = Module()
        D = self.depth
        cnt = [Signal(range(D + 1), name=f"cnt{i}") for i in range(self.n)]
        qa = [[Signal(12, name=f"qa{i}_{j}") for j in range(D)] for i in range(self.n)]
        qd = [[Signal(18, name=f"qd{i}_{j}") for j in range(D)] for i in range(self.n)]
        pop = [Signal(name=f"pop{i}") for i in range(self.n)]
        rr = Signal()
        has = [cnt[i] != 0 for i in range(self.n)]
        # grant: data first (alternating), then headers
        sel = Signal(range(self.n))
        any_d = Signal()
        for i in range(self.n):
            m.d.comb += pop[i].eq(0)
        if self.n == 2:
            pick = Mux(has[0] & has[1], rr, has[1])
            m.d.comb += [any_d.eq(has[0] | has[1]), sel.eq(pick)]
        else:
            m.d.comb += [any_d.eq(has[0]), sel.eq(0)]
        m.d.comb += self.we.eq(0)
        with m.If(any_d):
            for i in range(self.n):
                with m.If(sel == i):
                    m.d.comb += [pop[i].eq(1), self.we.eq(1), self.addr.eq(qa[i][0]), self.data.eq(qd[i][0])]
            m.d.sync += rr.eq(~sel)
        with m.Else():
            for i in reversed(range(self.n)):
                with m.If(self.h_req[i]):
                    m.d.comb += [self.we.eq(1), self.addr.eq(self.h_addr[i]), self.data.eq(self.h_data[i])]
            granted = Signal(range(self.n + 1))
            got = Const(0, 1)
            for i in range(self.n):
                m.d.comb += self.h_gnt[i].eq(self.h_req[i] & ~Cat(*[self.h_req[j] for j in range(i)]).any()
                                             if i else self.h_req[0])
        for i in range(self.n):
            full = cnt[i] == D
            acc = self.push[i] & (~full | pop[i])
            m.d.comb += self.drop[i].eq(self.push[i] & full & ~pop[i])
            nxt = cnt[i] - pop[i]            # occupancy after the pop
            for j in range(D):
                with m.If(pop[i]):
                    if j + 1 < D:
                        m.d.sync += [qa[i][j].eq(qa[i][j + 1]), qd[i][j].eq(qd[i][j + 1])]
                with m.If(acc & (nxt == j)):
                    m.d.sync += [qa[i][j].eq(self.push_addr[i]), qd[i][j].eq(self.push_data[i])]
            m.d.sync += cnt[i].eq(nxt + acc)
        return m


class PoolMem(Elaboratable):
    """Pool memory alone (for the resource count): one write port, one read port."""

    def __init__(self, words=POOL_WORDS):
        self.words = words
        self.waddr, self.wdata, self.we = Signal(12), Signal(18), Signal()
        self.raddr, self.rdata = Signal(12), Signal(18)

    def elaborate(self, platform):
        m = Module()
        m.submodules.mem = mem = Memory(shape=18, depth=self.words, init=[])
        w, r = mem.write_port(), mem.read_port()
        m.d.comb += [w.addr.eq(self.waddr), w.data.eq(self.wdata), w.en.eq(self.we),
                     r.addr.eq(self.raddr), self.rdata.eq(r.data)]
        return m


class Top(Elaboratable):
    """Test top: per channel RawPack or DigEnc -> Region -> WriteArb -> pool memory."""

    def __init__(self, kinds=("raw", "raw"), depth=1, words=POOL_WORDS):
        import dig_enc
        import freqcnt
        self.kinds = kinds
        self.n = len(kinds)
        self.x = [Signal(8, name=f"x{i}") for i in range(self.n)]
        self.stb = [Signal(name=f"stb{i}") for i in range(self.n)]
        self.lo, self.hi = Signal(8), Signal(8)
        self.flush = [Signal(name=f"flush{i}") for i in range(self.n)]
        self.tb = freqcnt.Timebase()
        self.enc = [raw_pack.RawPack() if k == "raw" else dig_enc.DigEnc() for k in kinds]
        self.reg = [Region(i) for i in range(self.n)]
        self.arb = WriteArb(self.n, depth)
        self.mem = Memory(shape=18, depth=words, init=[])
        self.rd_addr = Signal(12)
        self.rd_data = Signal(18)

    def elaborate(self, platform):
        m = Module()
        m.submodules.tb = self.tb
        m.submodules.arb = self.arb
        wr = self.mem.write_port()
        rd = self.mem.read_port()
        m.submodules.mem = self.mem
        m.d.comb += [wr.addr.eq(self.arb.addr), wr.data.eq(self.arb.data), wr.en.eq(self.arb.we),
                     rd.addr.eq(self.rd_addr), self.rd_data.eq(rd.data)]
        for i, (k, e, r) in enumerate(zip(self.kinds, self.enc, self.reg)):
            m.submodules[f"enc{i}"] = e
            m.submodules[f"reg{i}"] = r
            m.d.comb += [e.x.eq(self.x[i]), e.stb.eq(self.stb[i]), r.ts.eq(self.tb.ts)]
            if k == "raw":
                m.d.comb += [e.restart.eq(r.rearm), r.w.eq(e.word), r.w_stb.eq(e.w_stb), r.hit.eq(r.trig),
                             r.off.eq(e.idx), r.real.eq(1)]
            else:
                m.d.comb += [e.lo.eq(self.lo), e.hi.eq(self.hi), r.w.eq(e.word), r.w_stb.eq(e.word_stb),
                             e.trig.eq(r.trig), e.flush.eq(self.flush[i]), e.clr.eq(r.arm | r.rearm),
                             r.hit.eq(e.hit), r.off.eq(Mux(e.trig_at_start, 0, e.trig_off)),
                             r.partial.eq(e.partial), r.real.eq(1)]
            m.d.comb += [self.arb.push[i].eq(r.push), self.arb.push_addr[i].eq(r.push_addr),
                         self.arb.push_data[i].eq(r.push_data), r.drop.eq(self.arb.drop[i]),
                         self.arb.h_req[i].eq(r.h_req), self.arb.h_addr[i].eq(r.h_addr),
                         self.arb.h_data[i].eq(r.h_data), r.h_gnt.eq(self.arb.h_gnt[i])]
        return m


if __name__ == "__main__":
    from region_sim import main
    raise SystemExit(main())
