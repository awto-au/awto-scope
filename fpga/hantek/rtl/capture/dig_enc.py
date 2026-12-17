#!/usr/bin/env python3
"""Digital-mode capture encoder: Schmitt trigger -> 1 bit -> transitions only (awto-2000#316, #323; Dan 2026-12-17).

- Bit: 1 when x > hi, 0 when x < lo, else unchanged (lo/hi set by the CPU per channel; start level 0).
- 18-bit output words, each self-contained (decodable from any word, so ring wrap needs no resync; except the flagged partial last word):
  - RUN  [17]=1 [16]=level [15:0]=n: n samples (1..65535) at `level`.
  - LIT  [17]=0 [16:0]: a window of 17 bits, oldest in bit 0.
- v2 algorithm (#323, replaces the block-aligned v1; same words, same decoder): state RUN counts the open run.
  A level change emits RUN for the old run and opens a 17-sample window starting at that sample.
  A window without a further change is a 17-sample run (back to RUN, no word); with one it emits LIT and the next window starts.
  Worst case 1 word per 17 samples (7.5x raw 8-bit). One 16-bit counter serves run and window.
- Trigger: `trig` (with the sample's `stb`) marks the sample. The word that covers it gets `hit` with `word_stb`;
  `trig_off` = its offset inside that word (RUN: samples from run start = open-run count at the trigger; LIT: bit index)
  unless `trig_at_start` (the trigger sample opened its run: offset 0).
  The CPU latches the pool write pointer at `hit`, then the trigger is at (start of that word) + trig_off.
- Stop: `flush` (external `stb` low) emits the open run, or a partial window, as the last word one clock later.
  Partial window with a transition: LIT with `partial` = j valid samples in bits [15:16-j], oldest lowest; else RUN.
- `clr` restarts a capture (level 0, empty run).
Self-check against the Python model: python3 dig_enc.py  (log <repo>/tmp/logs/capture_dig_enc.log)
"""
import random
from pathlib import Path

from amaranth import Cat, Elaboratable, Module, Mux, Signal
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_dig_enc.log"
BLK = 17
RUN_MAX = 0xFFFF


def run_word(level, n):
    return (1 << 17) | (level << 16) | n


# ---------------------------------------------------------------- model
class EncModel:
    """Sample-by-sample mirror of the HDL. words = [(word, hit, trig_off, trig_at_start)]."""

    def __init__(self):
        self.clr()

    def clr(self):
        self.win, self.lvl, self.sr, self.anyt = 1, 0, [0] * BLK, 0
        self.rc, self.t_pend, self.t_off, self.t_zero, self.partial = 0, 0, 0, 0, 0
        self.words = []

    def bit(self, x, lo, hi):
        return 1 if x > hi else 0 if x < lo else self.lvl

    def _emit(self, w):
        self.words.append((w, self.t_pend, self.t_off, self.t_zero))
        self.t_pend = 0

    def step(self, b, trig=False):
        tr = b != self.lvl
        self.sr = (self.sr + [b])[-BLK:]
        ovf = not self.win and self.rc == RUN_MAX
        emit_run = not self.win and (tr or ovf)
        lit = self.win and self.rc == BLK - 1 and (self.anyt or tr)
        if emit_run:
            self._emit(run_word(self.lvl, self.rc))
        if trig:
            self.t_off, self.t_zero = self.rc, int(emit_run)
        if lit:
            self.t_pend |= int(trig)
            self._emit(sum(v << j for j, v in enumerate(self.sr)))
        elif trig:
            self.t_pend = 1
        if self.win:
            self.anyt |= tr
            if self.rc == BLK - 1:
                self.win = 0 if not lit else 1
                self.rc = 0 if lit else BLK
                self.anyt = 0
            else:
                self.rc += 1
        elif emit_run:
            self.win, self.rc, self.anyt = int(tr), 1, 0
        else:
            self.rc += 1
        self.lvl = b

    def flush(self):
        """Partial LIT: samples in bits [15 : 16-j] (oldest lowest); bit 16 and bits below 16-j are not defined."""
        if self.win and self.rc == 0:
            return
        if self.win and self.anyt:
            self.partial = self.rc
            sr = (self.sr + [0])[-BLK:]
            self._emit(sum(v << j for j, v in enumerate(sr)) & lit_mask(self.partial))
        else:
            self._emit(run_word(self.lvl, self.rc))


def lit_mask(j):
    return ((1 << j) - 1) << (16 - j)


def schmitt(xs, lo, hi):
    m, out = EncModel(), []
    for x in xs:
        b = m.bit(x, lo, hi)
        out.append(b)
        m.lvl = b
    return out


def encode(xs, lo, hi, trig_at=None, flush=True):
    m = EncModel()
    for i, x in enumerate(xs):
        m.step(m.bit(x, lo, hi), trig=(i == trig_at))
    if flush:
        m.flush()
    return m


def decode(words, partial=0):
    bits = []
    for k, w in enumerate(words):
        if w >> 17:
            bits += [(w >> 16) & 1] * (w & 0xFFFF)
        elif partial and k == len(words) - 1:
            bits += [(w >> (16 - partial + j)) & 1 for j in range(partial)]
        else:
            bits += [(w >> j) & 1 for j in range(BLK)]
    return bits


def word_len(w, partial=0):
    return (w & 0xFFFF) if w >> 17 else partial or BLK


# ---------------------------------------------------------------- HDL
class DigEnc(Elaboratable):
    def __init__(self, sw=8):
        self.x = Signal(sw)
        self.stb = Signal()
        self.lo = Signal(sw)
        self.hi = Signal(sw)
        self.trig = Signal()           # with stb: this sample is the trigger
        self.flush = Signal()          # pulse; stb must be low; the last word follows one clock later
        self.clr = Signal()            # pulse; restart
        self.word = Signal(18)
        self.word_stb = Signal()
        self.hit = Signal()            # with word_stb: the trigger sample is in this word
        self.trig_off = Signal(16)     # raw: run samples before the trigger (RUN) / bit index (LIT)
        self.trig_at_start = Signal()  # 1: the trigger sample opened its run, offset 0
        self.partial = Signal(5)       # j > 0: the last word is a partial LIT of j samples

    def elaborate(self, platform):
        m = Module()
        win = Signal(reset=1)          # 0 = RUN state, 1 = window
        lvl = Signal()
        sr = Signal(BLK)
        rc = Signal(16)                # RUN: samples in the open run; window: samples so far (0..16)
        anyt = Signal()
        t_pend = Signal()

        b = Signal()
        m.d.comb += b.eq((self.x > self.hi) | (lvl & ~(self.x < self.lo)))
        tr = Signal()
        ovf = Signal()
        last = Signal()
        m.d.comb += [tr.eq(b ^ lvl), ovf.eq(rc == RUN_MAX), last.eq(rc[4])]
        sr_n = Signal(BLK)
        m.d.comb += sr_n.eq(Cat(sr[1:], b))
        run_w = Signal(18)
        m.d.comb += run_w.eq(Cat(rc, lvl, 1))
        trg = Signal()
        m.d.comb += trg.eq(self.trig & self.stb)
        part = Signal()                # flush with a partial window
        m.d.comb += part.eq(win & (rc[:5] != 0))

        m.d.sync += [self.word_stb.eq(0), self.hit.eq(0)]

        def emit(word, hit):
            return [self.word.eq(word), self.word_stb.eq(1), self.hit.eq(hit), t_pend.eq(0)]

        with m.If(self.stb):
            m.d.sync += [lvl.eq(b), sr.eq(sr_n), rc.eq(rc + 1)]
            with m.If(~win):
                with m.If(tr | ovf):
                    m.d.sync += emit(run_w, t_pend) + [rc.eq(1), win.eq(tr), anyt.eq(0)]
            with m.Else():
                m.d.sync += anyt.eq(anyt | tr)
                with m.If(last):
                    m.d.sync += [anyt.eq(0), win.eq(anyt | tr)]
                    with m.If(anyt | tr):
                        m.d.sync += emit(sr_n, t_pend | trg) + [rc.eq(0)]
            with m.If(trg & ~(win & last & (anyt | tr))):
                m.d.sync += t_pend.eq(1)
            with m.If(trg):
                m.d.sync += [self.trig_off.eq(rc), self.trig_at_start.eq(~win & (tr | ovf))]
        with m.Elif(self.flush):
            with m.If(~win | (part & ~anyt)):
                m.d.sync += emit(run_w, t_pend)
            with m.Elif(part):
                m.d.sync += emit(sr_n, t_pend) + [self.partial.eq(rc[:5])]

        with m.If(self.clr):
            m.d.sync += [win.eq(1), anyt.eq(0), lvl.eq(0), rc.eq(0), t_pend.eq(0), self.partial.eq(0)]
        return m


# ---------------------------------------------------------------- self-check
def run_hdl(xs, lo, hi, gap, trig_at=None):
    """Returns ([(word, hit, off, at_start)], partial)."""
    dut = DigEnc()
    got, part = [], [0]

    def grab(ctx):
        if ctx.get(dut.word_stb):
            got.append((ctx.get(dut.word), ctx.get(dut.hit), ctx.get(dut.trig_off), ctx.get(dut.trig_at_start)))

    async def bench(ctx):
        ctx.set(dut.lo, lo)
        ctx.set(dut.hi, hi)
        rng = random.Random(1)
        for i, x in enumerate(xs):
            ctx.set(dut.x, x)
            ctx.set(dut.stb, 1)
            ctx.set(dut.trig, int(i == trig_at))
            await ctx.tick()
            grab(ctx)
            ctx.set(dut.stb, 0)
            ctx.set(dut.trig, 0)
            for _ in range(rng.randint(0, 2) if gap else 0):
                await ctx.tick()
                grab(ctx)
        ctx.set(dut.x, rng.randint(0, 255))
        ctx.set(dut.flush, 1)
        await ctx.tick()
        grab(ctx)
        ctx.set(dut.flush, 0)
        await ctx.tick()
        grab(ctx)
        part[0] = ctx.get(dut.partial)

    sim = Simulator(dut)
    sim.add_clock(1e-8)
    sim.add_testbench(bench)
    sim.run()
    return got, part[0]


def cases(rng):
    def nrz(n, bit, noise):
        lv = []
        while len(lv) < n:
            lv += [rng.choice((80, 176))] * bit
        return [min(255, max(0, round(v + rng.gauss(0, noise)))) for v in lv[:n]]
    yield "dc", [128 + rng.choice((-1, 0, 1)) for _ in range(3000)]
    yield "can_bit25", nrz(3000, 25, 0.7)
    yield "can_bit100", nrz(5000, 100, 1.5)
    yield "fast_toggle", [80 if i % 2 else 176 for i in range(1000)]
    yield "random_bits", nrz(2000, 1, 0.7)
    yield "mixed_bits3", nrz(2000, 3, 0.7)
    yield "odd_len_run", [176] * 25 + [80] * 40 + [176] * 7
    yield "long_run", [176] * 140000 + [80] * 40 + [176] * 30


def norm(words, partial):
    """Effective (word, hit, offset) with the undefined bits of a partial LIT masked."""
    out = []
    for k, (w, h, off, z) in enumerate(words):
        if partial and k == len(words) - 1 and not w >> 17:
            w &= lit_mask(partial)
        out.append((w, h, (0 if z else off) if h else 0))
    return out


def main():
    rng = random.Random(316)
    lines, ok = [], True
    for name, xs in cases(rng):
        for trig_at in ((None, len(xs) // 3, 100000) if len(xs) > 20000 else (None, len(xs) // 3, len(xs) - 2)):
            for gap in (False, True):
                if len(xs) > 20000 and gap:
                    continue
                mdl = encode(xs, 120, 136, trig_at)
                ws = [w for w, _, _, _ in mdl.words]
                good_rt = decode(ws, mdl.partial) == schmitt(xs, 120, 136)
                place = True
                if trig_at is not None:
                    hits = [(sum(word_len(v) for v, _, _, _ in mdl.words[:k]),
                             0 if z else off) for k, (_, h, off, z) in enumerate(mdl.words) if h]
                    place = len(hits) == 1 and hits[0][0] + hits[0][1] == trig_at
                got, part = run_hdl(xs, 120, 136, gap, trig_at)
                same = norm(got, part) == norm(mdl.words, mdl.partial) and part == mdl.partial
                ok &= good_rt and place and same
                ratio = len(xs) / 2.25 / max(1, len(ws))
                lines.append(f"{name:12s} trig={str(trig_at):6s} gap={int(gap)} words={len(ws):6d} partial={mdl.partial:2d} "
                             f"ratio_vs_raw={ratio:8.1f} hdl={'PASS' if same else 'FAIL'} "
                             f"roundtrip={'PASS' if good_rt else 'FAIL'} place={'PASS' if place else 'FAIL'}")
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
