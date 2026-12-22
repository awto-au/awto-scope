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
from types import SimpleNamespace
from amaranth import Cat, Elaboratable, Module, Mux, Signal, signed
from amaranth.lib.memory import Memory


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
        rd_hi = Signal()
        m.d[self.rd_domain] += rd_hi.eq(self.rd_addr[0])
        r = self._ring_mem(m, rd_hi)

        # arm lags by the extra pipeline stage: input sample -> ring index stays as it was at 3 stages
        arm_q = Signal()
        m.d.sync += arm_q.eq(self.arm)

        t = self._trig_pipe(m)
        self._dig_rle(m, t, arm_q)
        wr, en_a, en_b = self._ring_write(m, r, t, arm_q)
        self._capture_fsm(m, t, arm_q, wr, en_a, en_b)
        return m

    def _ring_mem(self, m, rd_hi):
        sw = self.sw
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
        ring = SimpleNamespace(wports=None, bwports=None, brports=None, wrp=None)
        if self.split_mem:
            ring.wports, ring.bwports, ring.brports = wports, bwports, brports
        else:
            ring.wrp = wrp
        return ring

    def _trig_pipe(self, m):
        sw = self.sw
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

        return SimpleNamespace(sc=sc, a2=a2, b2=b2, v2=v2, ev0=ev0, fire=fire, v1b=v1b, s0r=s0r, s1r=s1r, ea=ea, eb=eb)

    def _dig_rle(self, m, t, arm_q):
        a2, b2, v2, ev0, fire, v1b, s0r, s1r, ea, eb = t.a2, t.b2, t.v2, t.ev0, t.fire, t.v1b, t.s0r, t.s1r, t.ea, t.eb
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

    def _ring_write(self, m, r, t, arm_q):
        pw = self.aw - 1
        a2, b2, v2 = t.a2, t.b2, t.v2
        wa, wb = self.wa, self.wb
        abits = (wa - 1).bit_length(); bbits = (wb - 1).bit_length() if wb else 0
        wports, bwports, brports, wrp = r.wports, r.bwports, r.brports, r.wrp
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

        return wr, en_a, en_b

    def _capture_fsm(self, m, t, arm_q, wr, en_a, en_b):
        sc, v2, ev0, fire = t.sc, t.v2, t.ev0, t.fire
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


if __name__ == "__main__":
    from scope_capture_sim import simulate
    raise SystemExit(0 if simulate() else 1)
