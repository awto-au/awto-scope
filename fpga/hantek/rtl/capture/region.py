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
import random
import sys
from pathlib import Path

from amaranth import Array, Cat, Const, Elaboratable, Module, Mux, Signal
from amaranth.lib.memory import Memory
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import meta  # noqa: E402
import raw_pack  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_region.log"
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
        return m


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


# ------------------------------------------------------------------ CPU-side decode (reference for the MCU)
def ring_words(mem, hdr, dstart, dlen, raw=True):
    """Slot data words oldest first. Raw: whole 4-word groups only (the partial group at the write pointer
    and the group it overwrote are dropped); digital words are self-contained."""
    ring = [mem[dstart + i] for i in range(dlen)]
    e = hdr["end_wp"] - dstart
    if not hdr["wrapped"]:
        return ring[:e & ~3 if raw else e]
    if not raw:
        return ring[e:] + ring[:e]
    start = (e + 3) & ~3
    stop = e & ~3
    return ring[start:] + ring[:stop]


def raw_trigger_pos(hdr, dstart, dlen, nwords):
    """Raw: index of the trigger sample in the decoded (oldest-first) stream, or None if overwritten."""
    off = (hdr["trig_wp"] - dstart) & ~3
    e = hdr["end_wp"] - dstart
    start = ((e + 3) & ~3) % dlen if hdr["wrapped"] else 0
    pos = (off - start) % dlen
    if pos >= nwords:
        return None
    return pos // 4 * 9 + hdr["trig_off"]


def dig_trigger_pos(hdr, words, dstart, partial=0):
    """Digital: trigger bit index in the decoded stream (unwrapped slot)."""
    import dig_enc
    j = hdr["trig_wp"] - dstart
    if j >= len(words):
        return None
    return sum(dig_enc.word_len(w) for w in words[:j]) + hdr["trig_off"]


# ------------------------------------------------------------------ self-check
def read_mem(ctx, top, lo, hi):
    return {a: ctx.get(top.mem.data[a]) for a in range(lo, hi)}


def cfg_region(ctx, r, base, dlen, nseg, roll=0, enc=0, rate_sel=3, n_m1=0, dmode=0, shift=0, il=0):
    ctx.set(r.base, base)
    ctx.set(r.dlen, dlen)
    ctx.set(r.stride, dlen + HDR)
    ctx.set(r.nseg_m1, nseg - 1)
    ctx.set(r.roll, roll)
    ctx.set(r.enc, enc)
    ctx.set(r.rate_sel, rate_sel)
    ctx.set(r.n_m1, n_m1)
    ctx.set(r.dmode, dmode)
    ctx.set(r.shift, shift)
    ctx.set(r.il, il)


def run_sim(top, tb):
    sim = Simulator(top)
    sim.add_clock(1e-8)
    sim.add_testbench(tb)
    sim.run()


def words_in(nb):
    return 4 * (nb // 9) + (0 if nb % 9 < 3 else 1 if nb % 9 < 5 else 2 if nb % 9 < 7 else 3)


def test_raw_segments(rng, nseg, dlen, nsamp_slot, pre, post, gap, two_ch):
    """Raw capture, nseg segments; model of memory image + decoded samples vs HDL; optional second channel."""
    kinds = ("raw", "raw") if two_ch else ("raw",)
    top = Top(kinds)
    n = len(kinds)
    nsamp_slot = pre + post + 1          # a slot ends at post_done; the next one starts with the next sample
    bases = [8, 8 + nseg * (dlen + HDR) + 20][:n]
    streams = [[rng.randrange(256) for _ in range(nseg * nsamp_slot)] for _ in range(n)]
    out = {}

    async def tb(ctx):
        for c in range(n):
            cfg_region(ctx, top.reg[c], bases[c], dlen, nseg, enc=0, rate_sel=c + 2, n_m1=7 + c, dmode=1, shift=3)
        for c in range(n):
            ctx.set(top.reg[c].arm, 1)
        await ctx.tick()
        for c in range(n):
            ctx.set(top.reg[c].arm, 0)
        trig_ts = [[] for _ in range(n)]
        g = random.Random(2)
        for i in range(nseg * nsamp_slot):
            slot_i = i % nsamp_slot
            for c in range(n):
                ctx.set(top.x[c], streams[c][i])
                ctx.set(top.stb[c], 1)
                ctx.set(top.reg[c].trig, int(slot_i == pre))
                ctx.set(top.reg[c].post_done, int(slot_i == pre + post))
                if slot_i == pre:
                    assert ctx.get(top.reg[c].trig_en), f"trig_en low ch{c} slot {i // nsamp_slot}"
                    trig_ts[c].append(ctx.get(top.tb.ts))
            await ctx.tick()
            for c in range(n):
                ctx.set(top.stb[c], 0)
                ctx.set(top.reg[c].trig, 0)
                ctx.set(top.reg[c].post_done, 0)
            for _ in range(g.randint(0, 2) if gap else 0):
                await ctx.tick()
        for _ in range(60):
            await ctx.tick()
        out["mem"] = read_mem(ctx, top, 0, POOL_WORDS)
        out["ts"] = trig_ts
        out["status"] = [(ctx.get(top.reg[c].state), ctx.get(top.reg[c].adrop), ctx.get(top.reg[c].lost),
                          ctx.get(top.reg[c].hdr_busy)) for c in range(n)]

    run_sim(top, tb)
    mem, errs = out["mem"], []
    for c in range(n):
        if out["status"][c] != (DONE, 0, 0, 0):
            errs.append(f"ch{c} status {out['status'][c]}")
        for s in range(nseg):
            sb = bases[c] + s * (dlen + HDR)
            ds = sb + HDR
            hw = [mem[sb + k] for k in range(HDR)]
            if not meta.check_header(hw):
                errs.append(f"ch{c} seg{s} header CRC")
                continue
            h = meta.parse_header(hw)
            xs = streams[c][s * nsamp_slot:s * nsamp_slot + pre + post + 1]
            tw = words_in(len(xs))
            nb = pre
            want_twp = ds + words_in(nb) % dlen
            exp = dict(fmt=1, ch=c, enc=0, dmode=1, il=0, roll=0, tv=1, real=1, partial=0, trig_phase=0, wrapped=int(tw >= dlen), overrun=0, adrop=0,
                       lost=0, rate_sel=c + 2, n_m1=7 + c, shift=3, seg_idx=s, nseg_m1=nseg - 1, trig_wp=want_twp,
                       trig_off=nb % 9, end_wp=ds + tw % dlen, ts=out["ts"][c][s])
            for k, v in exp.items():
                if h[k] != v:
                    errs.append(f"ch{c} seg{s} {k}: got {h[k]} want {v}")
            ws = ring_words(mem, h, ds, dlen)
            dec = raw_pack.unpack(ws)
            want = raw_pack.unpack(raw_pack.pack(xs)[-len(ws):]) if ws else []
            if dec != want:
                errs.append(f"ch{c} seg{s} decoded samples differ")
            tp = raw_trigger_pos(h, ds, dlen, len(ws))
            if tp is not None:
                full = len(ws) // 4 * 9
                tsamp = pre - (len(xs) // 9 * 9 - full)       # trigger index within the decoded stream
                if tp != tsamp or dec[tp] != xs[pre]:
                    errs.append(f"ch{c} seg{s} trigger pos {tp} want {tsamp}")
            elif pre >= len(xs) // 9 * 9 - (dlen // 4 * 9):
                errs.append(f"ch{c} seg{s} trigger pos missing")
    return errs


def test_roll(rng, slow):
    top = Top(("raw",))
    dlen, base = 64, 16
    total = 9 * 100
    xs = [rng.randrange(256) for _ in range(total)]
    allw = raw_pack.pack(xs)
    out = {"got": [], "log": []}

    async def tb(ctx):
        r = top.reg[0]
        cfg_region(ctx, r, base, dlen, 1, roll=1)
        ctx.set(r.arm, 1)
        await ctx.tick()
        ctx.set(r.arm, 0)
        acked = 0
        every = 150 if slow else 25
        for i, v in enumerate(xs):
            ctx.set(top.x[0], v)
            ctx.set(top.stb[0], 1)
            await ctx.tick()
            ctx.set(top.stb[0], 0)
            ctx.set(r.rd_ack, 0)
            if i % every == every - 1:
                wp, fill, lost = ctx.get(r.wp), ctx.get(r.fill), ctx.get(r.lost)
                n = max(0, fill - 3)       # newest words may still be in the arbiter FIFO
                ds = base + HDR
                rp = (wp - ds - fill) % dlen
                g0 = acked + lost
                for k in range(n):
                    ctx.set(top.rd_addr, ds + (rp + k) % dlen)
                    await ctx.tick()
                    await ctx.tick()
                    out["got"].append((g0 + k, ctx.get(top.rd_data)))
                if n:
                    ctx.set(r.rd_ack, 1)
                    ctx.set(r.rd_n, n)
                    await ctx.tick()
                    ctx.set(r.rd_ack, 0)
                    acked += n
        for _ in range(10):
            await ctx.tick()
        out["ovr"], out["lost"] = ctx.get(r.overrun), ctx.get(r.lost)
        out["fill"] = ctx.get(r.fill)
        ctx.set(r.stop, 1)
        await ctx.tick()
        ctx.set(r.stop, 0)
        for _ in range(40):
            await ctx.tick()
        out["state"] = ctx.get(r.state)
        out["hdr"] = [ctx.get(top.mem.data[base + k]) for k in range(HDR)]

    run_sim(top, tb)
    errs = []
    bad = [(g, w) for g, w in out["got"] if g >= len(allw) or allw[g] != w]
    if bad:
        errs.append(f"roll: {len(bad)} words differ from the written stream, first {bad[0]}")
    if not slow and (out["ovr"] or out["lost"]):
        errs.append(f"roll fast CPU: overrun={out['ovr']} lost={out['lost']}")
    if slow and not (out["ovr"] and out["lost"]):
        errs.append("roll slow CPU: overrun not flagged")
    if out["state"] != DONE or not meta.check_header(out["hdr"]):
        errs.append("roll stop: no DONE / bad header")
    else:
        h = meta.parse_header(out["hdr"])
        if h["tv"] or not h["roll"] or h["overrun"] != out["ovr"] or h["lost"] != out["lost"]:
            errs.append(f"roll header flags {h}")
    return errs, len(out["got"]), out["lost"]


def test_digital(rng, kind):
    import dig_enc
    top = Top(("dig",))
    base, dlen = 8, 256
    bit = 25 if kind == "can25" else 7

    def nrz(n):
        lv = []
        while len(lv) < n:
            lv += [rng.choice((80, 176))] * bit
        return [min(255, max(0, round(v + rng.gauss(0, 0.7)))) for v in lv[:n]]
    pre, post = 700 + rng.randrange(20), 400
    xs = nrz(pre + post + 1)
    model = dig_enc.encode(xs, 120, 136, trig_at=pre, flush=True)
    ref = [w for w, *_ in model.words]
    out = {}

    async def tb(ctx):
        r = top.reg[0]
        cfg_region(ctx, r, base, dlen, 1, enc=1)
        ctx.set(top.lo, 120)
        ctx.set(top.hi, 136)
        ctx.set(r.arm, 1)
        await ctx.tick()
        ctx.set(r.arm, 0)
        for i, v in enumerate(xs):
            ctx.set(top.x[0], v)
            ctx.set(top.stb[0], 1)
            ctx.set(r.trig, int(i == pre))
            await ctx.tick()
            ctx.set(top.stb[0], 0)
            ctx.set(r.trig, 0)
            for _ in range(rng.randint(0, 2)):
                await ctx.tick()
        ctx.set(top.flush[0], 1)       # engine FLUSH, then DONE two clocks later
        await ctx.tick()
        ctx.set(top.flush[0], 0)
        await ctx.tick()
        ctx.set(r.post_done, 1)
        await ctx.tick()
        ctx.set(r.post_done, 0)
        for _ in range(60):
            await ctx.tick()
        out["mem"] = read_mem(ctx, top, 0, base + HDR + dlen)

    run_sim(top, tb)
    errs = []
    mem = out["mem"]
    hw = [mem[base + k] for k in range(HDR)]
    if not meta.check_header(hw):
        return ["digital header CRC"], 0
    h = meta.parse_header(hw)
    ds = base + HDR
    stored = [mem[ds + i] for i in range(h["end_wp"] - ds)]
    if model.partial and stored and ref:        # bits outside the valid samples of a partial LIT are undefined
        mk = dig_enc.lit_mask(model.partial)
        stored[-1] &= mk
        ref[-1] &= mk
    if stored != ref:
        errs.append(f"digital stored words differ from the model ({len(stored)} vs {len(ref)})")
    if h["partial"] != model.partial:
        errs.append(f"partial {h['partial']} want {model.partial}")
    tp = dig_trigger_pos(h, stored, ds)
    if tp != pre:
        errs.append(f"digital trigger bit index {tp} want {pre} (off {h['trig_off']} wp {h['trig_wp'] - ds})")
    if not h["tv"]:
        errs.append("tv not set")
    return errs, len(stored)


def arb_depth_check():
    """Both channels raw at full rate, segmented, channel B delayed 0..8 samples: dropped words per FIFO depth,
    and clocks the header of channel A stays busy."""
    res = {}
    for depth in (1, 2):
        out = {"adrop": 0, "lost": 0, "hdr": 0}
        for off in range(9):
            top = Top(("raw", "raw"), depth=depth)

            async def tb(ctx):
                for c in range(2):
                    cfg_region(ctx, top.reg[c], 8 + c * 1200, 400, 2)
                    ctx.set(top.reg[c].arm, 1)
                await ctx.tick()
                for c in range(2):
                    ctx.set(top.reg[c].arm, 0)
                busy = 0
                for i in range(9 * 120):
                    for c in range(2):
                        j = i - (off if c else 0)
                        ctx.set(top.x[c], j & 255)
                        ctx.set(top.stb[c], int(j >= 0))
                        ctx.set(top.reg[c].trig, int(j >= 0 and j % (9 * 60) == 300))
                        ctx.set(top.reg[c].post_done, int(j >= 0 and j % (9 * 60) == 500))
                    await ctx.tick()
                    busy += ctx.get(top.reg[0].hdr_busy)
                out["adrop"] += sum(ctx.get(top.reg[c].adrop) for c in range(2))
                out["lost"] += sum(ctx.get(top.reg[c].lost) for c in range(2))
                out["hdr"] = max(out["hdr"], busy // 2)

            run_sim(top, tb)
        res[depth] = out
    return res


def dig2_check(rng):
    """Two digital channels, worst-case word patterns, offsets 0..16 between them: stored words match the model."""
    import dig_enc
    errs = []
    for off in range(0, 17, 4):
        for name, f in (("toggle", lambda i: 80 if i % 2 else 176), ("random", lambda i: rng.choice((80, 176)))):
            top = Top(("dig", "dig"), depth=1)
            n = 600
            xs = [[f(i) for i in range(n)] for _ in range(2)]
            out = {}

            async def tb(ctx):
                ctx.set(top.lo, 120)
                ctx.set(top.hi, 136)
                for c in range(2):
                    cfg_region(ctx, top.reg[c], 8 + c * 700, 600, 1, enc=1)
                    ctx.set(top.reg[c].arm, 1)
                await ctx.tick()
                for c in range(2):
                    ctx.set(top.reg[c].arm, 0)
                for i in range(n + off):
                    for c in range(2):
                        j = i - (off if c else 0)
                        ctx.set(top.x[c], xs[c][j] if 0 <= j < n else 128)
                        ctx.set(top.stb[c], int(0 <= j < n))
                    await ctx.tick()
                for _ in range(10):
                    await ctx.tick()
                out["adrop"] = [ctx.get(top.reg[c].adrop) for c in range(2)]
                out["wp"] = [ctx.get(top.reg[c].wp) for c in range(2)]
                out["mem"] = read_mem(ctx, top, 0, 1400)

            run_sim(top, tb)
            for c in range(2):
                ref = [w for w, *_ in dig_enc.encode(xs[c], 120, 136, flush=False).words]
                ds = 8 + c * 700 + HDR
                got = [out["mem"][ds + i] for i in range(out["wp"][c] - ds)]
                if out["adrop"][c] or got != ref:
                    errs.append(f"dig2 {name} off={off} ch{c}: adrop={out['adrop'][c]} words {len(got)}/{len(ref)}")
    return errs


def main():
    rng = random.Random(325)
    lines, ok = [], True

    def rec(name, errs, extra=""):
        nonlocal ok
        ok &= not errs
        lines.append(f"{name}: {'PASS' if not errs else 'FAIL'} {extra}")
        lines.extend("    " + e for e in errs[:8])

    for nseg, dlen, ns, pre, post, gap, two in (
            (1, 40, 300, 100, 60, False, False),      # single capture, ring wraps (40 words = 90 samples < pre + post)
            (1, 400, 300, 100, 60, True, False),      # no wrap
            (4, 64, 400, 120, 90, False, False),      # segmented, wrap
            (3, 128, 400, 150, 80, True, False),
            (3, 100, 500, 330, 120, False, True),     # two channels, full rate, segmented: re-arm needs the header written
            (2, 180, 600, 330, 100, True, True)):
        e = test_raw_segments(rng, nseg, dlen, ns, pre, post, gap, two)
        rec(f"raw nseg={nseg} dlen={dlen} ch={'2' if two else '1'} gaps={int(gap)}", e)
    for slow in (False, True):
        e, nread, lost = test_roll(rng, slow)
        rec(f"roll {'slow' if slow else 'fast'} CPU", e, f"words read {nread}, lost {lost}")
    for kind in ("can25", "bit7"):
        for _ in range(2):
            e, nw = test_digital(rng, kind)
            rec(f"digital trigger position {kind}", e, f"stored words {nw}")
    e = dig2_check(rng)
    rec("two digital channels, toggle / random bits, FIFO depth 1", e)
    res = arb_depth_check()
    for d, o in res.items():
        lines.append(f"arbiter depth {d}, 2 ch full-rate raw + headers, B offset 0..8: dropped-word flags {o['adrop']}, "
                     f"lost {o['lost']}, ch A header busy up to {o['hdr']} clocks per 2 segments")
    ok &= res[2]["adrop"] == 0 and res[2]["lost"] == 0
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
