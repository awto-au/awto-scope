#!/usr/bin/env python3
"""Capture core: circular ring + Schmitt trigger + pre/post-trigger freeze, 2 samples per clock.

- Input: one (a, b) pair per valid clock; a is the earlier sample (#227).
- Ring: depth/2 x 16 bits in one EBR, byte write enables; readback is per sample (byte).
  split_mem (Diamond build): depth/4 words of 4 samples; words [0, 1024) in 4 byte-lane EBRs (1024 x 8),
  the rest in 2 EBRs of 512 x 16 (one pair each); depth 6144 = 4096 + 2048 B, 6 EBR, any depth/4 <= 1536.
  A pair memory has no byte enables: a lone last sample (post + trigger lane odd) is merged with the read-back word
  (rmw), so ring byte 0 (oldest) keeps its value.
  Ring address = sample index (linear), the write pointer wraps at depth/2 pairs.
- Pre-fill (fill_len, fill_len_en): a trigger counts once fill_len - post + 2 bytes were written; off = whole ring.
- Trigger: both samples compared per clock, first crossing wins. Data is delayed to line up
  with the trigger pipeline, so wp_trig names the first sample past the threshold.
- Contract (firmware scope_acq.c): wp_trig = trigger sample index; post_delay + 1 samples
  follow it; newest = wp_trig + post + 1, oldest = wp_trig + post + 2 (mod depth).
- Control: arm -> poll triggered/frozen -> read wp_trig -> read the frozen ring.
- Dual (`dual`, awto-2000#338): a = CH1, b = CH2 of the same clock. Each channel has its own Schmitt state; the trigger
  follows channel `tsel` (0 = a, 1 = b) and always lands on slice a of its pair (wp_trig even). Digital mode records
  the two channels' bits per clock.
- Digital mode (`dig`, awto-2000#316): the ring holds run-length words instead of samples. Per clock the Schmitt
  bits (a, b) form a symbol; a run of equal symbols is one 16-bit word {sym[1:0] = (b, a), clocks - 1 [13:0]}
  = ring bytes (low, high). A run also closes at the trigger edge, so the trigger clock opens the word that
  `wp_trig` names (low byte, k = 0); the word is written when its run ends. Thresholds are level +- hyst.
  A word per clock at worst, the raw ring's rate; post_delay counts words as 2 bytes each (use an even value).

Amaranth, self-checked, emits scope_capture.v.
"""
import os
from amaranth import Cat, Elaboratable, Module, Mux, Signal, signed
from amaranth.lib.memory import Memory
from amaranth.sim import Simulator
from amaranth.back import verilog

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # fpga/hantek/
LOG = os.path.join(REPO, "tmp", "scope_capture.log")

EDGE_RISING, EDGE_FALLING, EDGE_ANY = 0, 1, 2


class ScopeCapture(Elaboratable):
    LATENCY = 4   # input pair -> ring write (2 compare stages, Schmitt state stage, edge stage); arm is delayed to match

    def __init__(self, depth=256, sw=8, rd_domain="sync", split_mem=False, wr_domain="bus", pbits=16):
        # split_mem: 4 byte-lane memories written one 4-sample word per wr_domain clock (half the
        # pair rate, EBR clock limit); words are staged in sync and held for one wr_domain period.
        self.split_mem = split_mem
        self.wr_domain = wr_domain
        assert not split_mem or sw == 8
        assert depth >= 4 and depth % 4 == 0
        self.nwords = depth // 4
        self.wa = min(self.nwords, 1024)                  # words in the 4 byte-lane memories
        self.wb = self.nwords - self.wa                   # words in the 2 pair memories
        assert split_mem or depth & (depth - 1) == 0      # single memory: power of 2
        assert self.wa & (self.wa - 1) == 0 and self.wb in (0, 128, 256, 512, 1024)
        self.depth = depth
        self.rd_domain = rd_domain
        self.aw = (depth - 1).bit_length()
        self.sw = sw
        # sample pair stream
        self.a   = Signal(sw)
        self.b   = Signal(sw)
        self.stb = Signal(init=1)          # 1 = new pair this cycle
        # control registers
        self.arm        = Signal()
        self.trig_level = Signal(sw)
        self.trig_hyst  = Signal(sw)
        self.trig_edge  = Signal(2)
        self.post_delay = Signal(pbits)
        self.pbits = pbits
        self.dig        = Signal()         # digital mode (run-length words in the ring), set while idle
        self.dual       = Signal()         # a / b are two channels: independent Schmitt states, trigger on one of them
        self.sec        = Signal()         # dual MINMAX: the pair is the (max, max) entry; leading ones after arm are dropped so entry A sits on even pair addresses
        self.tsel       = Signal()         # dual: trigger channel, 0 = a, 1 = b
        self.force      = Signal()         # level: trigger on the next pair once the ring has filled (auto/forced)
        self.fill_len   = Signal(pbits)    # fill_len_en: pre-trigger bytes + post before a trigger counts (default: depth - 2, whole ring)
        self.fill_len_en = Signal()
        self.dig_cap    = Signal(3, init=1)   # digital: longest word = 2048 << (3 * dig_cap) clocks, 1..4
        # status registers
        self.armed      = Signal()
        self.triggered  = Signal()
        self.frozen     = Signal()
        self.wp_trig    = Signal(self.aw)
        self.wr_dbg     = Signal(self.aw)  # pair write address (debug)
        # frozen-ring readback, per sample: synchronous in rd_domain (EBR has independent
        # port clocks); rd_data is valid after the edge that samples rd_addr
        self.rd_addr    = Signal(self.aw)
        self.rd_data    = Signal(sw)

    def elaborate(self, platform):
        m = Module()
        sw, pw = self.sw, self.aw - 1
        rd_hi = Signal()
        m.d[self.rd_domain] += rd_hi.eq(self.rd_addr[0])
        if self.split_mem:
            wa, wb = self.wa, self.wb
            abits = (wa - 1).bit_length(); bbits = (wb - 1).bit_length() if wb else 0
            mems = [Memory(shape=sw, depth=wa, init=[]) for _ in range(4)]
            for i, mm in enumerate(mems):
                m.submodules[f"mem{i}"] = mm
            wports = [mm.write_port(domain=self.wr_domain) for mm in mems]
            rports = [mm.read_port(domain=self.rd_domain) for mm in mems]
            bmems = [Memory(shape=2 * sw, depth=wb, init=[]) for _ in range(2)] if wb else []
            for i, mm in enumerate(bmems):
                m.submodules[f"memb{i}"] = mm
            bwports = [mm.write_port(domain=self.wr_domain) for mm in bmems]   # no byte enables: LSE does not infer them
            brports = [mm.read_port(domain=self.rd_domain) for mm in bmems]
            rd_sel = Signal(2); rd_b = Signal()
            m.d[self.rd_domain] += [rd_sel.eq(self.rd_addr[:2]), rd_b.eq(self.rd_addr >= 4 * wa if wb else 0)]
            m.d.comb += [r.addr.eq(self.rd_addr[2:2 + abits]) for r in rports]
            with m.Switch(rd_sel):
                for i in range(4):
                    with m.Case(i):
                        if wb:
                            bd = brports[i >> 1].data
                            m.d.comb += self.rd_data.eq(Mux(rd_b, bd[sw * (i & 1):sw * (i & 1) + sw], rports[i].data))
                        else:
                            m.d.comb += self.rd_data.eq(rports[i].data)
        else:
            m.submodules.mem = mem = Memory(shape=2 * sw, depth=self.depth // 2, init=[])
            wrp = mem.write_port(granularity=sw)
            rdp = mem.read_port(domain=self.rd_domain)
            m.d.comb += [rdp.addr.eq(self.rd_addr[1:]),
                         self.rd_data.eq(Mux(rd_hi, rdp.data[sw:], rdp.data[:sw]))]

        # arm lags by the extra pipeline stage: input sample -> ring index stays as it was at 3 stages
        arm_q = Signal()
        m.d.sync += arm_q.eq(self.arm)

        # ── trigger pipeline ───────────────────────────────────────────────
        # thresholds: registered twice (they change only on a config write), saturated to
        # sw bits so the per-sample compares are plain sw-bit unsigned
        hi_r = Signal(sw + 1); lo_r = Signal(signed(sw + 2)); hi = Signal(sw); lo = Signal(sw)
        m.d.sync += [hi_r.eq(self.trig_level + self.trig_hyst),
                     lo_r.eq(self.trig_level - self.trig_hyst),
                     hi.eq(Mux(hi_r[sw], (1 << sw) - 1, hi_r[:sw])),
                     lo.eq(Mux(lo_r[-1], 0, lo_r[:sw]))]
        # stage 1: compare per nibble (a full 8-bit compare + routing misses one clock)
        h = sw // 2
        a0 = Signal(sw, reset_less=True); b0 = Signal(sw, reset_less=True); v0 = Signal()
        m.d.sync += [a0.eq(self.a), b0.eq(self.b), v0.eq(self.stb)]
        sc = [Signal(name=f"sec{i}") for i in range(4)]       # sec follows the pair through the 4 stages to v2
        m.d.sync += [sc[0].eq(self.sec)] + [sc[i].eq(sc[i - 1]) for i in range(1, 4)]
        def nib(x, name):
            gt, eq, ge, lt, le = (Signal(name=f"{name}_{n}") for n in ("gt", "eq", "ge", "lt", "le"))
            m.d.sync += [gt.eq(x[h:] > hi[h:]), eq.eq(x[h:] == hi[h:]), ge.eq(x[:h] >= hi[:h]),
                         lt.eq(x[h:] < lo[h:]), le.eq(x[:h] <= lo[:h])]
            eql = Signal(name=f"{name}_eql")
            m.d.sync += eql.eq(x[h:] == lo[h:])
            return gt | (eq & ge), lt | (eql & le)
        a_hi, a_lo = nib(self.a, "a"); b_hi, b_lo = nib(self.b, "b")
        # stage 1b: combine the nibbles
        a1 = Signal(sw, reset_less=True); b1 = Signal(sw, reset_less=True); v1 = Signal()
        ah = Signal(); al = Signal(); bh = Signal(); bl = Signal()
        m.d.sync += [a1.eq(a0), b1.eq(b0), v1.eq(v0),
                     ah.eq(a_hi), al.eq(a_lo), bh.eq(b_hi), bl.eq(b_lo)]
        # stage 2: Schmitt state through a then b (the only loop: sch)
        sch = Signal(); schb = Signal()      # dual: schb = channel b's own state; else b continues from a's
        s0 = Mux(ah, 1, Mux(al, 0, sch))
        s1 = Mux(bh, 1, Mux(bl, 0, Mux(self.dual, schb, s0)))
        a1b = Signal(sw, reset_less=True); b1b = Signal(sw, reset_less=True); v1b = Signal(); s0r = Signal(); s1r = Signal(); spr = Signal()
        spb = Signal()
        m.d.sync += [a1b.eq(a1), b1b.eq(b1), v1b.eq(v1), s0r.eq(s0), s1r.eq(s1), spr.eq(sch), spb.eq(Mux(self.dual, schb, s0))]
        with m.If(v1):
            m.d.sync += [sch.eq(Mux(self.dual, s0, s1)), schb.eq(s1)]
        # stage 3: edge per sample from the registered states
        a2 = Signal(sw, reset_less=True); b2 = Signal(sw, reset_less=True); v2 = Signal(); ev0 = Signal(); fire = Signal()
        e0 = Signal(); e1 = Signal(); ea = Signal(); eb = Signal()
        with m.Switch(self.trig_edge):
            with m.Case(EDGE_RISING):
                m.d.comb += [e0.eq(s0r & ~spr), e1.eq(s1r & ~spb)]
            with m.Case(EDGE_FALLING):
                m.d.comb += [e0.eq(~s0r & spr), e1.eq(~s1r & spb)]
            with m.Default():
                m.d.comb += [e0.eq(s0r ^ spr), e1.eq(s1r ^ spb)]
        # dual: one edge source per pair, on slice a; else an edge on a or b
        m.d.comb += [ea.eq(Mux(self.dual, Mux(self.tsel, e1, e0), e0)), eb.eq(e1 & ~self.dual)]
        m.d.sync += [a2.eq(a1b), b2.eq(b1b), v2.eq(v1b), ev0.eq(0), fire.eq(0)]
        with m.If(v1b):
            m.d.sync += [ev0.eq(ea | self.force), fire.eq(ea | eb | self.force)]   # fire: edge on a or b, or forced

        # digital mode: run-length encode the symbol (s0, s1) per clock; the emitted word replaces the sample pair.
        # One stage behind the raw path (registered symbol and edge flag), so the run logic stays short.
        v1d = Signal(); s0d = Signal(); s1d = Signal(); te = Signal()
        m.d.sync += [v1d.eq(v1b), s0d.eq(s0r), s1d.eq(s1r), te.eq(ea | eb | self.force)]
        # Word = {sym[1:0], e[2:0], m[10:0]}: clocks ~ (m + 1) << (3 e). The run counts clocks in m at e = 0 (exact up to 2048);
        # when m fills, e steps up and m falls back by 8 (m = 255): from then m counts coarse units (8 ** e clocks) taken from a
        # shared free-running prescaler, so the first unit after a step is short by up to a unit (<= 1 / 256 of the run). The run is cut
        # at m = 2047 of e = dig_cap (MCU-set by timebase, 1..4): a word is at most 2048 << (3 dig_cap) clocks.
        cur = Signal(2); mc = Signal(11); ec = Signal(3); full = Signal(); vrun = Signal(); tmark = Signal()
        chg = Signal(); emit = Signal()
        ps = Signal(12)                      # prescaler, free running per clock
        tick = Signal(); tick_n = Signal()   # tick: registered; tick_n: the prescaler pattern of the current exponent
        with m.Switch(ec):
            for k in range(0, 5):
                with m.Case(k):
                    m.d.comb += tick_n.eq(1 if k == 0 else ps[:3 * k].all())
            with m.Default():
                m.d.comb += tick_n.eq(0)
        m.d.comb += chg.eq((Cat(s0d, s1d) != cur) | full | te)
        m.d.comb += emit.eq(v1d & chg & vrun)
        with m.If(v1d):
            m.d.sync += [ps.eq(ps + 1), tick.eq(tick_n)]
        with m.If(arm_q):
            m.d.sync += [vrun.eq(0), full.eq(0), tmark.eq(0)]
        with m.Elif(v1d):
            with m.If(chg | ~vrun):
                m.d.sync += [cur.eq(Cat(s0d, s1d)), mc.eq(0), ec.eq(0), full.eq(0), tmark.eq(te), vrun.eq(1), tick.eq(1)]
            with m.Elif(tick):
                with m.If(mc == 2047):
                    with m.If(ec != self.dig_cap):
                        m.d.sync += [ec.eq(ec + 1), mc.eq(255)]
                with m.Else():
                    m.d.sync += [mc.eq(mc + 1), full.eq((mc == 2046) & (ec == self.dig_cap))]
        with m.If(self.dig):
            m.d.sync += [a2.eq(mc[:8]), b2.eq(Cat(mc[8:], ec, cur)), v2.eq(emit),
                         fire.eq(emit & tmark), ev0.eq(emit & tmark)]

        # ── ring write ─────────────────────────────────────────────────────
        wr = Signal(pw)                      # pair address
        m.d.comb += self.wr_dbg.eq(wr)
        en_a = Signal(); en_b = Signal()
        if self.split_mem:
            # stage pairs into a 32-bit word (lane = 2*(pair&1) + slice); commit on the odd pair,
            # or flush a lone even pair once frozen. Committed word/enables hold for 2 sync clocks
            # = one wr_domain period (same-PLL clocks), so each commit is sampled exactly once.
            wd = Signal(32, reset_less=True); he = Signal(4); wadr = Signal(pw - 1, reset_less=True)
            cw = Signal(32, reset_less=True); cadr = Signal(pw - 1, reset_less=True); cen = Signal(4); hc = Signal(2)
            odd_done = Signal(); wr_ev = Signal()
            m.d.comb += wr_ev.eq(v2 & (en_a | en_b))
            m.d.sync += odd_done.eq(wr_ev & wr[0])
            # A pair memory has no byte enables (LSE does not infer them): a word with one lane of a pair missing (the lone
            # last sample) is read back and merged into the write data, else the stale lane clobbers the oldest ring byte.
            rmw = Signal(2); ovr = Signal()
            m.d.comb += ovr.eq((rmw != 0) | (hc != 0))
            m.d.comb += [r.addr.eq(Mux(ovr, cadr[:bbits], self.rd_addr[2:2 + bbits])) for r in brports]
            hany = Signal()       # he != 0, one cycle late (the flush waits 2 cycles for hc, so a stale 1 is harmless)
            m.d.sync += hany.eq(he != 0)
            lone = Signal()       # the word being staged holds a lone sample in a pair memory (set with the last pair, cleared by the merge)
            m.d.sync += lone.eq(lone | (wr_ev & ~en_b & (wr >= 2 * wa if wb else 0)))
            defer = lone
            with m.If(wr_ev):
                m.d.sync += wadr.eq(wr[1:])
                with m.If(wr[0]):
                    m.d.sync += [wd[16:24].eq(a2), wd[24:32].eq(b2), he[2].eq(en_a), he[3].eq(en_b)]
                with m.Else():
                    m.d.sync += [wd[0:8].eq(a2), wd[8:16].eq(b2), he[0].eq(en_a), he[1].eq(en_b)]
            with m.If(odd_done & ~defer):
                # a new even pair may land on this edge: keep its enables
                m.d.sync += [cw.eq(wd), cadr.eq(wadr), cen.eq(he), hc.eq(2), he[2:].eq(0),
                             he[:2].eq(Mux(wr_ev, Cat(en_a, en_b), 0))]
            with m.Elif(rmw != 0):
                m.d.sync += rmw.eq(rmw - 1)
                with m.If(rmw == 1):   # the old word is on the read port, held through the write
                    m.d.sync += [cw.eq(wd), cen.eq(he), he.eq(0), hc.eq(2), lone.eq(0)]
            with m.Elif(self.frozen & hany & (hc == 0)):   # wait out the previous commit
                with m.If(defer):
                    m.d.sync += [rmw.eq(3), cadr.eq(wadr)]
                with m.Else():
                    m.d.sync += [cw.eq(wd), cadr.eq(wadr), cen.eq(he), he.eq(0), hc.eq(2)]
            with m.Elif(hc != 0):
                m.d.sync += hc.eq(hc - 1)
            with m.If(arm_q):
                m.d.sync += [he.eq(0), hc.eq(0), rmw.eq(0), lone.eq(0)]
            in_b = Signal()
            m.d.comb += in_b.eq(cadr >= wa if wb else 0)
            for i, wp_ in enumerate(wports):
                m.d.comb += [wp_.addr.eq(cadr[:abits]), wp_.data.eq(cw[8 * i:8 * i + 8]),
                             wp_.en.eq(cen[i] & (hc != 0) & ~in_b)]
            for j, wp_ in enumerate(bwports):
                m.d.comb += [wp_.addr.eq(cadr[:bbits]),
                             wp_.data.eq(Cat(cw[16 * j:16 * j + 8], Mux(cen[2 * j + 1], cw[16 * j + 8:16 * j + 16], brports[j].data[8:16]))),
                             wp_.en.eq((hc != 0) & in_b & (cen[2 * j] | cen[2 * j + 1]))]
        else:
            m.d.comb += [wrp.addr.eq(wr), wrp.data.eq(Cat(a2, b2)),
                         wrp.en.eq(Cat(en_a & v2, en_b & v2))]

        # Pre-trigger fill hold-off: a trigger counts only once this capture's samples will fill the ring.
        # fp = pairs still missing from a full ring (-1 per pair, from (depth - 2) / 2); ok once 2 fp <= post
        # (fill + 1 + post + 1 >= depth); fill_ok trails by one cycle: conservative. post >= depth - 2: ok at arm.
        fp = Signal(range(self.depth // 2)); fp_ok = Signal(); fill_ok = Signal()
        half = self.depth // 2
        wlast = Signal()                     # wr == half - 1: next advance wraps
        def advance():
            m.d.sync += [wr.eq(Mux(wlast, 0, wr + 1)), wlast.eq(wr == half - 2)]
        post_r = Signal(self.pbits)          # post_delay comes from the bus clock: one register before any logic
        m.d.sync += [fill_ok.eq(fp_ok), post_r.eq(self.post_delay)]
        fp0 = Signal(self.pbits - 1, reset_less=True)   # static config, written long before arm
        m.d.sync += fp0.eq(Mux(self.fill_len_en, self.fill_len[1:], half - 1))
        # Pairs after the trigger pair: n = (post >> 1) + cin, cin = post[0] for a trigger on a, 1 on b; `left` counts from
        # post >> 1, `last` flags the final pair. An odd (post[0] ^ k) writes only a in the last pair.
        p2 = post_r[1:]
        nlast = [Signal(name=f"nlast{k}") for k in (0, 1)]
        nodd = [Signal(name=f"nodd{k}") for k in (0, 1)]
        m.d.sync += [nlast[0].eq(Mux(post_r[0], p2 == 0, p2 == 1)), nlast[1].eq(p2 == 0)]
        for k in (0, 1):
            m.d.sync += nodd[k].eq(post_r[0] ^ k)
        post_zero = Signal()
        m.d.sync += post_zero.eq(post_r == 0)
        left = Signal(self.pbits - 1); last = Signal(); odd = Signal(); cin = Signal()
        zl = Signal()        # left < 16 one cycle ago (left only falls): the end compare needs 4 bits
        m.d.sync += zl.eq(left[4:] == 0)

        # fp counts one pair late (own enable flop: v2 fans out widely), only more conservative
        fp_en = Signal()
        first = Signal(); drop = Signal()       # first: no entry A since arm; a leading entry B is dropped
        m.d.comb += drop.eq(first & sc[3])
        with m.If(arm_q):
            m.d.sync += first.eq(1)
        with m.Elif(v2 & ~sc[3]):
            m.d.sync += first.eq(0)
        m.d.sync += fp_en.eq(v2 & self.armed & ~drop)
        with m.If(arm_q & self.frozen):
            m.d.sync += [fp.eq(fp0), fp_ok.eq(0), fill_ok.eq(0)]   # fill_ok must not outlive the old fill
        with m.Elif(fp_en & ~fp_ok):
            m.d.sync += [fp.eq(fp - 1), fp_ok.eq((fp << 1) <= post_r)]

        with m.FSM():
            with m.State("IDLE"):
                m.d.comb += self.frozen.eq(1)
                with m.If(arm_q):
                    m.d.sync += [wr.eq(0), wlast.eq(0)]
                    m.next = "ARMED"
            with m.State("ARMED"):
                m.d.comb += [self.armed.eq(1), en_a.eq(~drop), en_b.eq(~drop)]
                with m.If(v2 & ~drop):
                    advance()
                    with m.If(fire & fill_ok):
                        # trigger at a (k=0) or b (k=1); k=0 already wrote 1 post sample (b)
                        m.d.sync += [self.wp_trig.eq(Cat(~ev0, wr)),
                                     left.eq(p2), zl.eq(p2[4:] == 0), cin.eq(Mux(ev0, post_r[0], 1)),
                                     last.eq(Mux(ev0, nlast[0], nlast[1])),
                                     odd.eq(Mux(ev0, nodd[0], nodd[1]))]
                        with m.If(ev0 & post_zero):
                            m.next = "FROZEN"
                        with m.Else():
                            m.next = "POST"
            with m.State("POST"):
                m.d.comb += [self.armed.eq(1), self.triggered.eq(1),
                             en_a.eq(1), en_b.eq(~(last & odd))]
                with m.If(v2):
                    advance()
                    m.d.sync += [left.eq(left - 1), last.eq(zl & (left[:4] == 2 - cin))]
                    with m.If(last):
                        m.next = "FROZEN"
            with m.State("FROZEN"):
                m.d.comb += [self.triggered.eq(1), self.frozen.eq(1)]
                with m.If(arm_q):
                    m.d.sync += [wr.eq(0), wlast.eq(0)]
                    m.next = "ARMED"
        return m


# ─────────────────────────────────────────────────────────────────────────
def run_case(edge_at, post, depth=256, early=range(10, 20), edge=EDGE_RISING):
    """Step at sample edge_at; `early` pulse lands inside the fill hold-off (must not trigger)."""
    dut = ScopeCapture(depth=depth)
    lo_v, hi_v = (60, 200) if edge != EDGE_FALLING else (200, 60)
    def x(i):
        if i in early:
            return hi_v
        return lo_v if i < edge_at else hi_v
    res = {"trig": None}

    async def tb(ctx):
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post)
        ctx.set(dut.a, x(0)); ctx.set(dut.b, x(1))
        ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()           # post_delay -> need -> fl take 2 clocks; the bus writes them long before arm
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, (edge_at + 2 * depth) // 2):
            ctx.set(dut.a, x(2 * k)); ctx.set(dut.b, x(2 * k + 1))
            await ctx.tick()
            if ctx.get(dut.triggered) and res["trig"] is None:
                res["trig"] = 2 * k
            if ctx.get(dut.frozen) and res["trig"] is not None:
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return res


def run_dual(k1, k2, tsel, post, depth=256, edge=EDGE_RISING, dig=False):
    """Dual: a = CH1 steps at pair k1, b = CH2 steps at pair k2; trigger on tsel. Returns wp / ring."""
    dut = ScopeCapture(depth=depth)
    lo_v, hi_v = (60, 200) if edge != EDGE_FALLING else (200, 60)
    def x(k, k_step):
        return lo_v if k < k_step else hi_v
    res = {}

    async def tb(ctx):
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8); ctx.set(dut.dual, 1); ctx.set(dut.tsel, tsel)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post); ctx.set(dut.dig, int(dig))
        ctx.set(dut.a, x(0, k1)); ctx.set(dut.b, x(0, k2)); ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, max(k1, k2) + depth):
            ctx.set(dut.a, x(k, k1)); ctx.set(dut.b, x(k, k2))
            await ctx.tick()
            if ctx.get(dut.frozen) and ctx.get(dut.triggered):
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return res


def dual_check(out):
    ok = True
    DEPTH = 256
    # (k1, k2, tsel, post, edge): CH1 and CH2 step at different pairs; the trigger follows tsel, wp_trig is even
    for k1, k2, tsel, post, edge in [(300, 340, 0, 30, EDGE_RISING), (300, 340, 1, 30, EDGE_RISING), (340, 300, 0, 30, EDGE_RISING),
                                     (340, 300, 1, 30, EDGE_RISING), (300, 340, 1, 0, EDGE_RISING), (310, 305, 1, 60, EDGE_FALLING)]:
        r = run_dual(k1, k2, tsel, post, DEPTH, edge)
        ring = r["ring"]
        ks = k2 if tsel else k1
        trig_at = DEPTH - post - 2
        sel = ring[tsel::2]      # selected channel's bytes: the step sits at pair trig_at / 2
        lo_first = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
        ok_case = r["frozen"] and r["wp"] == 2 * ks % DEPTH and lo_first == [trig_at // 2]
        ok &= ok_case
        out(f"  dual CH1 step {k1} CH2 step {k2} trigger CH{tsel + 1} post {post:2}: wp_trig {r['wp']} (want {2 * ks % DEPTH}), "
            f"selected-channel step at pair {lo_first} (want [{trig_at // 2}])  {'PASS' if ok_case else 'FAIL'}")
    return ok


def schmitt_bits(xs, lo=120, hi=136):
    lvl, out = 0, []
    for x in xs:
        lvl = 1 if x >= hi else 0 if x < lo else lvl
        out.append(lvl)
    return out


def dig_decode(ring):
    """Ring bytes (oldest first) -> (bits, [clock index of each word start])."""
    bits, starts = [], []
    for k in range(0, len(ring), 2):
        w = ring[k] | ring[k + 1] << 8
        n = ((w & 0x7FF) + 1) << (3 * (w >> 11 & 7))
        starts.append(len(bits) // 2)
        bits += [w >> 14 & 1, w >> 15 & 1] * n
    return bits, starts


def run_dig(xs, post, edge=EDGE_RISING, depth=256, force=False, dual=False, tsel=0, dig_cap=1, fill=None):
    """Digital mode: feed pairs of xs, freeze, decode the ring. Returns dict with ring, wp, bits, word starts."""
    dut = ScopeCapture(depth=depth)
    res = {}

    async def tb(ctx):
        ctx.set(dut.dual, int(dual)); ctx.set(dut.tsel, tsel)
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post); ctx.set(dut.dig, 1); ctx.set(dut.force, int(force)); ctx.set(dut.dig_cap, dig_cap)
        if fill:
            ctx.set(dut.fill_len, fill); ctx.set(dut.fill_len_en, 1)
        ctx.set(dut.a, xs[0]); ctx.set(dut.b, xs[1])
        ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, len(xs) // 2):
            ctx.set(dut.a, xs[2 * k]); ctx.set(dut.b, xs[2 * k + 1])
            await ctx.tick()
            if ctx.get(dut.frozen) and ctx.get(dut.triggered):
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = res["oldest"] = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    ring = res["ring"][depth - fill:] if fill else res["ring"]   # only the filled tail is this capture's
    res["bits"], res["starts"] = dig_decode(ring)
    res["fill"] = fill
    return res


def run_list(bits):
    """Clock bit pairs -> [(sym, clocks)] merged runs."""
    out = []
    for i in range(0, len(bits) - 1, 2):
        sym = (bits[i], bits[i + 1])
        if out and out[-1][0] == sym:
            out[-1][1] += 1
        else:
            out.append([sym, 1])
    return out


def runs_match(ref, bits):
    """Clock offset of the decoded run list in the reference (interior runs equal, lengths within 1/256 + 4 clocks per word), else None."""
    rr, dr = run_list(ref), run_list(bits)
    starts, p = [], 0
    for _, n in rr:
        starts.append(p); p += n
    for i in range(len(rr) - len(dr) + 1):
        if all(rr[i + j][0] == dr[j][0] and (j in (0, len(dr) - 1) or abs(rr[i + j][1] - dr[j][1]) <= dr[j][1] // 128 + 4) for j in range(len(dr))):
            return 2 * (starts[i] + (rr[i][1] - dr[0][1]))
    return None


def dig_stimulus(rng, n, plateau=(4, 300), glitch=0.15, long_every=0):
    xs, lvl, cntp = [], 60, 0
    while len(xs) < n:
        cntp += 1
        lvl = 200 if lvl == 60 else 60
        L = rng.randint(*plateau)
        if long_every and cntp % long_every == long_every - 1:
            L = 40000          # > 2 x 16384 clocks: split by the run counter
        xs += [lvl + rng.randint(-3, 3) for _ in range(L)]
        if rng.random() < glitch:                       # 1..2 sample spike to the other level
            xs += [(260 - lvl) + rng.randint(-3, 3)] * rng.randint(1, 2)
    return xs[:n]


def dig_check(out, lines):
    import random
    rng = random.Random(316)
    ok = True
    cases = [("random 4..300", dict(), 30, EDGE_RISING), ("falling", dict(), 30, EDGE_FALLING), ("any edge", dict(), 30, EDGE_ANY),
             ("fast 2..6", dict(plateau=(2, 6)), 20, EDGE_RISING), ("post 0", dict(), 0, EDGE_RISING),
             ("long runs", dict(long_every=25), 4, EDGE_RISING),
             ("long cap 2", dict(plateau=(150000, 800000), glitch=0.0, cap=2), 0, EDGE_RISING)]   # cap 2 = 131072 clocks per word
    for name, kw, post, edge in cases:
        cap = kw.pop("cap", 1)
        xs = dig_stimulus(rng, 300000 if name == "long runs" else 3000000 if "cap" in name else 20000, **kw)
        ref = schmitt_bits(xs)
        r = run_dig(xs, post, edge, dig_cap=cap, fill=8 if cap > 1 else None)
        bits = r["bits"]
        off = None
        if "long" in name:   # words over 2048 clocks are rounded: compare run lengths, 1 / 128 + 4 clocks per word
            off = runs_match(ref, bits)
        else:
            for o in range(0, 2 * len(xs) // 2 - len(bits) + 1, 2):   # decoded stream starts on a clock boundary
                if ref[o:o + len(bits)] == bits:
                    off = o
                    break
        if off is None and "long" in name:
            out(f"    decoded runs {run_list(bits)}\n    ref runs {run_list(ref)[:20]}")
        wp = r["wp"]
        k_tr = ((wp - r["oldest"]) % 256 - (256 - r["fill"] if r["fill"] else 0)) // 2   # word index of the trigger word in the decoded tail
        t_clk = r["starts"][k_tr] if off is not None else None
        sel = {EDGE_RISING: (1,), EDGE_FALLING: (0,), EDGE_ANY: (0, 1)}[edge]
        edge_here = False
        if off is not None and "long" in name:   # lossy word lengths: the decoded stream itself must change symbol at the trigger word
            i = 2 * t_clk
            edge_here = i >= 2 and bits[i - 2:i] != bits[i:i + 2] and any(bits[i + j] != bits[i + j - 2] and bits[i + j] in sel for j in (0, 1))
        elif off is not None:
            c = off + 2 * t_clk
            prev = ref[c - 1] if c else 0
            edge_here = any(ref[c + j] != (ref[c + j - 1] if c + j else 0) and ref[c + j] in sel for j in (0, 1))
        ok_case = r["frozen"] and off is not None and edge_here and (wp & 1) == 0 and k_tr == (r["fill"] // 2 if r["fill"] else 128) - 1 - post // 2
        ok &= ok_case
        out(f"  digital {name:14s} post {post:2d}: words 128, decoded {len(bits) // 2} clocks match at clock {None if off is None else off // 2}, "
            f"trigger word {k_tr} starts on an edge {edge_here}, frozen {r['frozen']} wp {wp}  {'PASS' if ok_case else 'FAIL'}")
    return ok


def dig_dual_check(out):
    """Dual digital: the ring's symbol bits are CH1 / CH2 Schmitt states, trigger word on an edge of the selected channel."""
    import random
    rng = random.Random(338)
    ok = True
    for tsel in (0, 1):
        c1 = dig_stimulus(rng, 20000); c2 = dig_stimulus(rng, 20000, plateau=(10, 200))
        xs = [v for p in zip(c1, c2) for v in p]
        r = run_dig(xs, 30, EDGE_RISING, dual=True, tsel=tsel)
        bits = r["bits"]
        ref = [schmitt_bits(c1), schmitt_bits(c2)]
        n = len(bits) // 2
        off = next((o for o in range(0, len(c1) - n + 1) if ref[0][o:o + n] == bits[0::2] and ref[1][o:o + n] == bits[1::2]), None)
        wp = r["wp"]
        k_tr = ((wp - r["oldest"]) % 256) // 2
        edge_here = False
        if off is not None:
            c = off + r["starts"][k_tr]
            rr = ref[tsel]
            edge_here = c > 0 and rr[c] == 1 and rr[c - 1] == 0
        ok_case = r["frozen"] and off is not None and edge_here and (wp & 1) == 0
        ok &= ok_case
        out(f"  digital dual trigger CH{tsel + 1}: {n} clocks, both channels match at clock {off}, trigger word on a CH{tsel + 1} rising edge {edge_here}  {'PASS' if ok_case else 'FAIL'}")
    return ok


def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    DEPTH = 256
    out("═"*70); out(" CAPTURE CORE (2 samples/clock) — self-check"); out("═"*70)
    allok = True
    # edge on slice a and on slice b; odd/even post (last pair writes 1 or 2 samples);
    # post 0; falling edge
    cases = [(300, 30, EDGE_RISING), (301, 30, EDGE_RISING), (300, 31, EDGE_RISING),
             (301, 31, EDGE_RISING), (300, 0, EDGE_RISING), (301, 0, EDGE_RISING),
             (301, 126, EDGE_RISING), (302, 126, EDGE_FALLING)]
    for edge_at, post, edge in cases:
        r = run_case(edge_at, post, DEPTH, edge=edge)
        ring = r["ring"]
        trig_at = DEPTH - post - 2
        steps = [i for i in range(1, DEPTH) if (ring[i - 1] < 128) != (ring[i] < 128)]
        ok = (r["frozen"] and r["wp"] == edge_at % DEPTH
              and steps == [trig_at])
        allok &= ok
        out(f"  edge {'rise' if edge == EDGE_RISING else 'fall'} at {edge_at} post {post:3}: "
            f"wp_trig {r['wp']:3} (want {edge_at % DEPTH}), ring step at {steps} "
            f"(want [{trig_at}])  {'PASS' if ok else 'FAIL'}")

    allok &= dual_check(out)
    allok &= dig_check(out, lines)
    allok &= dig_dual_check(out)

    vpath = os.path.join(os.path.dirname(__file__), "scope_capture.v")
    d2 = ScopeCapture(depth=DEPTH)
    v = verilog.convert(d2, name="scope_capture", ports=[
        d2.a, d2.b, d2.stb, d2.arm, d2.trig_level, d2.trig_hyst, d2.trig_edge,
        d2.post_delay, d2.armed, d2.triggered, d2.frozen, d2.wp_trig,
        d2.rd_addr, d2.rd_data])
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
