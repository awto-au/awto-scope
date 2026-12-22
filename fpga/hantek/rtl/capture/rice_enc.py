#!/usr/bin/env python3
"""Rice block encoder (strategy 2pass_est) + bit-packer to 18-bit words (awto-2000#316).

- Format and strategy: rice_ref.py (this module must match it bit for bit; the test checks).
- Fill: samples go into one half of a 2K x 8 ping-pong buffer while both predictors' zigzag sums
  accumulate. Block end: one clock picks order (smaller sum), k (comparator chain), RICE or RAW (sum bound).
- Emit: exactly K codes per block (header with the first sample, then K-1 codes), one per clock,
  so a block is emitted in K clocks and the encoder keeps up with one input sample per clock.
- Pack: codes up to 16 bits/clock into an accumulator, one 18-bit word out when 18 bits are ready;
  `flush` pads the last word with zeros.

Self-check: python3 rice_enc.py  (log <repo>/tmp/logs/capture_rice_enc.log)
"""
import random
import sys
from pathlib import Path
from types import SimpleNamespace

from amaranth import Elaboratable, Module, Signal, Mux, Cat, Const
from amaranth.lib.memory import Memory
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rice_ref  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_rice_enc.log"
QMAX = 8
MODE_RAW, MODE_RICE = 0, 1


def zz8(m, e):
    """8-bit wrap residual -> zigzag 0..255: (e << 1) ^ (e >> 7 as all-ones)."""
    out = Signal(8)
    m.d.comb += out.eq(Cat(Const(0, 1), e[:7]) ^ Mux(e[7], 0xFF, 0))
    return out


class RiceEnc(Elaboratable):
    def __init__(self, K=64):
        assert K & (K - 1) == 0 and K >= 4
        self.K = K
        self.x = Signal(8)
        self.stb = Signal()
        self.force_raw = Signal()      # encoder mode register: RAW
        self.code = Signal(16)
        self.code_len = Signal(5)
        self.code_stb = Signal()

    def elaborate(self, platform):
        m = Module()
        g = SimpleNamespace()
        self._mem(m, g)
        self._fill(m, g)
        self._decide(m, g)
        self._emit(m, g)
        return m

    def _mem(self, m, g):
        K = self.K
        m.submodules.mem = mem = Memory(shape=8, depth=2 * K, init=[])
        wp = mem.write_port()
        rp = mem.read_port()
        vars(g).update(wp=wp, rp=rp)

    def _fill(self, m, g):
        wp = g.wp
        K = self.K
        nw = (K - 1).bit_length()
        sw = (255 * K).bit_length()
        # ── fill: write the sample, accumulate both predictors' zigzag sums ──
        wptr = Signal(nw); half = Signal()
        p1 = Signal(8); p2 = Signal(8)
        s0 = Signal(sw); s1 = Signal(sw)
        e0 = Signal(8); e1 = Signal(8)
        m.d.comb += [e0.eq(self.x - p1), e1.eq(self.x - Mux(wptr >= 2, (p1 << 1) - p2, p1))]
        z0 = zz8(m, e0); z1 = zz8(m, e1)
        m.d.comb += [wp.addr.eq(Cat(wptr, half)), wp.data.eq(self.x), wp.en.eq(self.stb)]

        done = Signal(); d_s0 = Signal(sw); d_s1 = Signal(sw); d_half = Signal()
        m.d.sync += done.eq(0)
        with m.If(self.stb):
            m.d.sync += [p1.eq(self.x), p2.eq(p1), wptr.eq(wptr + 1)]
            with m.If(wptr == 0):
                m.d.sync += [s0.eq(0), s1.eq(0)]
            with m.Else():
                m.d.sync += [s0.eq(s0 + z0), s1.eq(s1 + z1)]
            with m.If(wptr == K - 1):
                m.d.sync += [done.eq(1), d_s0.eq(s0 + z0), d_s1.eq(s1 + z1), d_half.eq(half), half.eq(~half)]
        vars(g).update(done=done, d_s0=d_s0, d_s1=d_s1, d_half=d_half)

    def _decide(self, m, g):
        done, d_s0, d_s1, d_half = g.done, g.d_s0, g.d_s1, g.d_half
        K = self.K
        sw = (255 * K).bit_length()
        # ── decide: order, k, mode (registered; one block pending at most) ──
        s = Signal(sw); order = Signal(); k = Signal(3)
        m.d.comb += [order.eq(d_s1 < d_s0), s.eq(Mux(order, d_s1, d_s0))]
        # largest k <= 7 with (K-1) << (k+1) <= s
        kk = Const(0, 3)
        for j in range(7):
            kk = Mux(s >= ((K - 1) << (j + 1)), j + 1, kk)
        m.d.comb += k.eq(kk)
        rice_ok = Signal()
        m.d.comb += rice_ok.eq((s >> k) + (K - 1) * (2 + k) < 8 * (K - 1))

        pend = Signal(); pq_half = Signal(); pq_order = Signal(); pq_k = Signal(3); pq_mode = Signal(2)
        with m.If(done):
            m.d.sync += [pend.eq(1), pq_half.eq(d_half), pq_order.eq(order), pq_k.eq(k),
                         pq_mode.eq(Mux(rice_ok & ~self.force_raw, MODE_RICE, MODE_RAW))]
        vars(g).update(pend=pend, pq_half=pq_half, pq_order=pq_order, pq_k=pq_k, pq_mode=pq_mode)

    def _emit(self, m, g):
        rp, done, pend, pq_half = g.rp, g.done, g.pend, g.pq_half
        pq_order, pq_k, pq_mode = g.pq_order, g.pq_k, g.pq_mode
        K = self.K
        nw = (K - 1).bit_length()
        # ── emit: read the block back, one code per clock ──
        busy = Signal(); i = Signal(nw + 1); e_half = Signal(); e_order = Signal(); e_k = Signal(3); e_mode = Signal(2)
        start = Signal()
        m.d.comb += start.eq(pend & ~busy)
        with m.If(start):
            m.d.sync += [busy.eq(1), i.eq(0), e_half.eq(pq_half), e_order.eq(pq_order), e_k.eq(pq_k),
                         e_mode.eq(pq_mode)]
            with m.If(~done):
                m.d.sync += pend.eq(0)
        with m.Elif(busy):
            m.d.sync += i.eq(i + 1)
            with m.If(i == K - 1):
                m.d.sync += busy.eq(0)
        m.d.comb += rp.addr.eq(Cat(i[:nw], e_half))

        # data for index i arrives one clock after its read
        v = Signal(); vi = Signal(nw)
        m.d.sync += [v.eq(busy), vi.eq(i[:nw])]
        d = rp.data
        q1 = Signal(8); q2 = Signal(8)
        pr = Signal(8)
        m.d.comb += pr.eq(Mux(e_order & (vi >= 2), (q1 << 1) - q2, q1))
        ee = Signal(8)
        m.d.comb += ee.eq(d - pr)
        u = zz8(m, ee)
        q = Signal(8)
        m.d.comb += q.eq(u >> e_k)
        ones = Signal(16)          # q ones then a zero: 2^(q+1) - 2, q < 8
        with m.Switch(q[:3]):
            for j in range(8):
                with m.Case(j):
                    m.d.comb += ones.eq((1 << (j + 1)) - 2)
        lowmask = Signal(8)
        m.d.comb += lowmask.eq((Const(1, 9) << e_k) - 1)

        m.d.sync += self.code_stb.eq(0)
        with m.If(v):
            m.d.sync += [self.code_stb.eq(1), q1.eq(d), q2.eq(q1)]
            with m.If(vi == 0):
                m.d.sync += [self.code.eq(Cat(d, e_k, e_order, e_mode)), self.code_len.eq(14)]
            with m.Elif(e_mode == MODE_RAW):
                m.d.sync += [self.code.eq(d), self.code_len.eq(8)]
            with m.Elif(q < QMAX):
                m.d.sync += [self.code.eq((ones << e_k) | (u & lowmask)), self.code_len.eq(q[:3] + 1 + e_k)]
            with m.Else():
                m.d.sync += [self.code.eq(Cat(d, Const(0xFF, 8))), self.code_len.eq(16)]


class BitPack(Elaboratable):
    W = 18

    def __init__(self):
        self.code = Signal(16)
        self.code_len = Signal(5)
        self.code_stb = Signal()
        self.flush = Signal()
        self.word = Signal(self.W)
        self.word_stb = Signal()

    def elaborate(self, platform):
        m = Module()
        W = self.W
        acc = Signal(W + 16)
        cnt = Signal(range(W + 16))
        acc_n = Signal.like(acc); cnt_n = Signal(range(2 * W + 16))
        m.d.comb += [acc_n.eq(Mux(self.code_stb, (acc << self.code_len) | self.code, acc)),
                     cnt_n.eq(cnt + Mux(self.code_stb, self.code_len, 0))]
        m.d.sync += self.word_stb.eq(0)
        with m.If(cnt_n >= W):
            m.d.sync += [self.word.eq(acc_n >> (cnt_n - W)[:5]), self.word_stb.eq(1),
                         acc.eq(acc_n), cnt.eq(cnt_n - W)]
        with m.Elif(self.flush & (cnt_n != 0)):
            m.d.sync += [self.word.eq(acc_n << (W - cnt_n)[:5]), self.word_stb.eq(1), acc.eq(0), cnt.eq(0)]
        with m.Else():
            m.d.sync += [acc.eq(acc_n), cnt.eq(cnt_n)]
        return m


class EncPack(Elaboratable):
    def __init__(self, K):
        self.enc = RiceEnc(K)
        self.pack = BitPack()

    def elaborate(self, platform):
        m = Module()
        m.submodules.enc = e = self.enc
        m.submodules.pack = p = self.pack
        m.d.comb += [p.code.eq(e.code), p.code_len.eq(e.code_len), p.code_stb.eq(e.code_stb)]
        return m


def run_case(K, x, gaps, force_raw=False):
    dut = EncPack(K)
    words = []

    async def tb(ctx):
        ctx.set(dut.enc.force_raw, force_raw)
        rng = random.Random(3)

        async def tick():
            await ctx.tick()
            if ctx.get(dut.pack.word_stb):
                words.append(ctx.get(dut.pack.word))

        for v in x:
            ctx.set(dut.enc.x, int(v)); ctx.set(dut.enc.stb, 1)
            await tick()
            ctx.set(dut.enc.stb, 0)
            for _ in range(rng.choice(gaps)):
                await tick()
        for _ in range(2 * K + 8):
            await tick()
        ctx.set(dut.pack.flush, 1)
        await tick()
        ctx.set(dut.pack.flush, 0)
        for _ in range(3):
            await tick()

    sim = Simulator(dut); sim.add_clock(8e-9); sim.add_testbench(tb); sim.run()
    bits = []
    for w in words:
        bits += [(w >> (17 - j)) & 1 for j in range(18)]
    return bits


def simulate(n=1024):
    lines = []

    def log(s):
        print(s); lines.append(s)

    allok = True
    sig = rice_ref.signals(n)
    for K in (64, 256):
        for name, x in sig.items():
            x = x[: len(x) - len(x) % K]
            ref, _, _ = rice_ref.encode(x, K, QMAX, "2pass_est")
            for gaps, tag in (((0,), "full rate"), ((0, 1, 3), "gaps")):
                got = run_case(K, x, gaps)
                pad = (-len(ref)) % 18
                ok = got == ref + [0] * pad and rice_ref.decode(got, len(x), K, QMAX) == [int(v) for v in x]
                allok &= ok
                log(f"K={K:<3} {name:16} {tag:9}: {len(got)} bits ({len(ref)} ref)  {'PASS' if ok else 'FAIL'}")
    x = sig["sine_f0.01"][:256]
    ref, _, _ = rice_ref.encode(x, 64, QMAX, "2pass_est")
    got = run_case(64, x, (0,), force_raw=True)
    ok = len(got) >= 4 * rice_ref.raw_bits(64) and rice_ref.decode(got, 256, 64, QMAX) == [int(v) for v in x]
    allok &= ok
    log(f"force_raw: {len(got)} bits  {'PASS' if ok else 'FAIL'}")
    log(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
