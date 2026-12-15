#!/usr/bin/env python3
"""Capture core: circular ring + Schmitt trigger + pre/post-trigger freeze, 2 samples per clock.

- Input: one (a, b) pair per valid clock; a is the earlier sample (#227).
- Ring: depth/2 x 16 bits in one EBR, byte write enables; readback is per sample (byte).
- Trigger: both samples compared per clock, first crossing wins. Data is delayed to line up
  with the trigger pipeline, so wp_trig names the first sample past the threshold.
- Contract (firmware scope_acq.c): wp_trig = trigger sample index; post_delay + 1 samples
  follow it; newest = wp_trig + post + 1, oldest = wp_trig + post + 2 (mod depth).
- Control: arm -> poll triggered/frozen -> read wp_trig -> read the frozen ring.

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
    LATENCY = 3   # input pair -> ring write (2 compare stages + Schmitt/edge stage)

    def __init__(self, depth=256, sw=8, rd_domain="sync", split_mem=False, wr_domain="bus", pbits=16):
        # split_mem: 4 byte-lane memories written one 4-sample word per wr_domain clock (half the
        # pair rate, EBR clock limit); words are staged in sync and held for one wr_domain period.
        self.split_mem = split_mem
        self.wr_domain = wr_domain
        assert not split_mem or sw == 8
        assert depth & (depth - 1) == 0 and depth >= 4    # power of 2: fill saturates on its top bit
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
        self.force      = Signal()         # level: trigger on the next pair once the ring has filled (auto/forced)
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
            mems = [Memory(shape=sw, depth=self.depth // 4, init=[]) for _ in range(4)]
            for i, mm in enumerate(mems):
                m.submodules[f"mem{i}"] = mm
            wports = [mm.write_port(domain=self.wr_domain) for mm in mems]
            rports = [mm.read_port(domain=self.rd_domain) for mm in mems]
            rd_sel = Signal(2)
            m.d[self.rd_domain] += rd_sel.eq(self.rd_addr[:2])
            m.d.comb += [r.addr.eq(self.rd_addr[2:]) for r in rports]
            with m.Switch(rd_sel):
                for i in range(4):
                    with m.Case(i): m.d.comb += self.rd_data.eq(rports[i].data)
        else:
            m.submodules.mem = mem = Memory(shape=2 * sw, depth=self.depth // 2, init=[])
            wrp = mem.write_port(granularity=sw)
            rdp = mem.read_port(domain=self.rd_domain)
            m.d.comb += [rdp.addr.eq(self.rd_addr[1:]),
                         self.rd_data.eq(Mux(rd_hi, rdp.data[sw:], rdp.data[:sw]))]

        # ── trigger pipeline ───────────────────────────────────────────────
        # thresholds: registered twice (they change only on a config write), saturated to
        # sw bits so the per-sample compares are plain sw-bit unsigned
        hi_r = Signal(sw + 1); lo_r = Signal(signed(sw + 2)); hi = Signal(sw); lo = Signal(sw)
        m.d.sync += [hi_r.eq(self.trig_level + self.trig_hyst),
                     lo_r.eq(self.trig_level - self.trig_hyst),
                     hi.eq(Mux(hi_r[sw], (1 << sw) - 1, hi_r[:sw])),
                     lo.eq(Mux(lo_r[-1], 0, lo_r[:sw]))]
        # stage 1: compare per nibble (a full 8-bit compare + routing misses 8 ns)
        h = sw // 2
        a0 = Signal(sw); b0 = Signal(sw); v0 = Signal()
        m.d.sync += [a0.eq(self.a), b0.eq(self.b), v0.eq(self.stb)]
        def nib(x, name):
            gt, eq, ge, lt, le = (Signal(name=f"{name}_{n}") for n in ("gt", "eq", "ge", "lt", "le"))
            m.d.sync += [gt.eq(x[h:] > hi[h:]), eq.eq(x[h:] == hi[h:]), ge.eq(x[:h] >= hi[:h]),
                         lt.eq(x[h:] < lo[h:]), le.eq(x[:h] <= lo[:h])]
            eql = Signal(name=f"{name}_eql")
            m.d.sync += eql.eq(x[h:] == lo[h:])
            return gt | (eq & ge), lt | (eql & le)
        a_hi, a_lo = nib(self.a, "a"); b_hi, b_lo = nib(self.b, "b")
        # stage 1b: combine the nibbles
        a1 = Signal(sw); b1 = Signal(sw); v1 = Signal()
        ah = Signal(); al = Signal(); bh = Signal(); bl = Signal()
        m.d.sync += [a1.eq(a0), b1.eq(b0), v1.eq(v0),
                     ah.eq(a_hi), al.eq(a_lo), bh.eq(b_hi), bl.eq(b_lo)]
        # stage 2: Schmitt state through a then b; edge per sample
        sch = Signal()
        s0 = Mux(ah, 1, Mux(al, 0, sch))
        s1 = Mux(bh, 1, Mux(bl, 0, s0))
        a2 = Signal(sw); b2 = Signal(sw); v2 = Signal(); ev0 = Signal(); fire = Signal()
        e0 = Signal(); e1 = Signal()
        with m.Switch(self.trig_edge):
            with m.Case(EDGE_RISING):
                m.d.comb += [e0.eq(s0 & ~sch), e1.eq(s1 & ~s0)]
            with m.Case(EDGE_FALLING):
                m.d.comb += [e0.eq(~s0 & sch), e1.eq(~s1 & s0)]
            with m.Default():
                m.d.comb += [e0.eq(s0 ^ sch), e1.eq(s1 ^ s0)]
        m.d.sync += [a2.eq(a1), b2.eq(b1), v2.eq(v1), ev0.eq(0), fire.eq(0)]
        with m.If(v1):
            m.d.sync += [sch.eq(s1), ev0.eq(e0 | self.force), fire.eq(e0 | e1 | self.force)]   # fire: edge on a or b, or forced

        # ── ring write ─────────────────────────────────────────────────────
        wr = Signal(pw)                      # pair address
        m.d.comb += self.wr_dbg.eq(wr)
        en_a = Signal(); en_b = Signal()
        if self.split_mem:
            # stage pairs into a 32-bit word (lane = 2*(pair&1) + slice); commit on the odd pair,
            # or flush a lone even pair once frozen. Committed word/enables hold for 2 sync clocks
            # = one wr_domain period (same-PLL clocks), so each commit is sampled exactly once.
            wd = Signal(32); he = Signal(4); wadr = Signal(pw - 1)
            cw = Signal(32); cadr = Signal(pw - 1); cen = Signal(4); hc = Signal(2)
            odd_done = Signal(); wr_ev = Signal()
            m.d.comb += wr_ev.eq(v2 & (en_a | en_b))
            m.d.sync += odd_done.eq(wr_ev & wr[0])
            with m.If(wr_ev):
                m.d.sync += wadr.eq(wr[1:])
                with m.If(wr[0]):
                    m.d.sync += [wd[16:24].eq(a2), wd[24:32].eq(b2), he[2].eq(en_a), he[3].eq(en_b)]
                with m.Else():
                    m.d.sync += [wd[0:8].eq(a2), wd[8:16].eq(b2), he[0].eq(en_a), he[1].eq(en_b)]
            with m.If(odd_done):
                # a new even pair may land on this edge: keep its enables
                m.d.sync += [cw.eq(wd), cadr.eq(wadr), cen.eq(he), hc.eq(2), he[2:].eq(0),
                             he[:2].eq(Mux(wr_ev, Cat(en_a, en_b), 0))]
            with m.Elif(self.frozen & (he != 0) & (hc == 0)):   # wait out the previous commit
                m.d.sync += [cw.eq(wd), cadr.eq(wadr), cen.eq(he), he.eq(0), hc.eq(2)]
            with m.Elif(hc != 0):
                m.d.sync += hc.eq(hc - 1)
            with m.If(self.arm):
                m.d.sync += [he.eq(0), hc.eq(0)]
            for i, wp_ in enumerate(wports):
                m.d.comb += [wp_.addr.eq(cadr), wp_.data.eq(cw[8 * i:8 * i + 8]),
                             wp_.en.eq(cen[i] & (hc != 0))]
        else:
            m.d.comb += [wrp.addr.eq(wr), wrp.data.eq(Cat(a2, b2)),
                         wrp.en.eq(Cat(en_a & v2, en_b & v2))]

        # Pre-trigger fill hold-off: a trigger counts only once this capture's samples will
        # fill the ring (fill + 1 + post + 1 >= depth). fill_ok is one pair late: conservative.
        fill = Signal(range(self.depth + 1))
        need = Signal(range(self.depth))
        fill_ok = Signal()
        m.d.sync += [need.eq(Mux(self.post_delay >= self.depth - 2, 0,
                                 self.depth - 2 - self.post_delay)),
                     fill_ok.eq(fill >= need)]
        # Post-trigger pairs, precomputed per trigger lane k (post_delay is static while armed):
        # post + k samples remain after the trigger pair -> ceil(/2) pairs; odd -> last pair
        # writes only a. Registered flags keep compares off the FSM's enable path.
        npairs = [Signal(self.pbits, name=f"npairs{k}") for k in (0, 1)]
        nlast = [Signal(name=f"nlast{k}") for k in (0, 1)]
        nodd = [Signal(name=f"nodd{k}") for k in (0, 1)]
        for k in (0, 1):
            m.d.sync += [npairs[k].eq((self.post_delay + k + 1) >> 1),
                         nlast[k].eq(npairs[k] == 1), nodd[k].eq(self.post_delay[0] ^ k)]
        post_zero = Signal()
        m.d.sync += post_zero.eq(self.post_delay == 0)
        left = Signal(self.pbits); last = Signal(); odd = Signal()

        with m.FSM():
            with m.State("IDLE"):
                m.d.comb += self.frozen.eq(1)
                with m.If(self.arm):
                    m.d.sync += [wr.eq(0), fill.eq(0), fill_ok.eq(0)]   # fill_ok must not outlive the old fill
                    m.next = "ARMED"
            with m.State("ARMED"):
                m.d.comb += [self.armed.eq(1), en_a.eq(1), en_b.eq(1)]
                with m.If(v2):
                    m.d.sync += wr.eq(wr + 1)
                    with m.If(~fill[-1]):                     # saturate at depth (power of 2)
                        m.d.sync += fill.eq(fill + 2)
                    with m.If(fire & fill_ok):
                        # trigger at a (k=0) or b (k=1); k=0 already wrote 1 post sample (b)
                        m.d.sync += [self.wp_trig.eq(Cat(~ev0, wr)),
                                     left.eq(Mux(ev0, npairs[0], npairs[1])),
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
                    m.d.sync += [wr.eq(wr + 1), left.eq(left - 1), last.eq(left == 2)]
                    with m.If(last):
                        m.next = "FROZEN"
            with m.State("FROZEN"):
                m.d.comb += [self.triggered.eq(1), self.frozen.eq(1)]
                with m.If(self.arm):
                    m.d.sync += [wr.eq(0), fill.eq(0), fill_ok.eq(0)]   # fill_ok must not outlive the old fill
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
        ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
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
