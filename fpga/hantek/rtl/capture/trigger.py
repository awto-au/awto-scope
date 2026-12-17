#!/usr/bin/env python3
"""Trigger engine for the capture pipeline (awto-2000#316, #323). Runs on raw samples, before decimation.

- Source: `src` 0 = xa, 1 = xb. Edge on `slope` 0 rise, 1 fall, 2/3 both (REG02 b4:3 coding).
- Hysteresis: the CPU sets level, lo, hi (lo = level - hyst, hi = level + hyst; no adders here). Rising fires at
  x >= level after x < lo was seen; falling fires at x < level after x >= hi was seen.
- Sequence: arm -> PRE (fill `pre` cnt_stb ticks; 0 acts as 1) -> WAIT (edge | force | AUTO timeout) -> POST (`post` ticks)
  -> FLUSH (pulse `flush`) -> DONE. `stop` jumps to FLUSH. `arm` restarts from any state.
- cnt_stb = one tick per stored unit (decimator out_stb; digital mode: the raw stb). WAIT counts raw stb.
- AUTO: `auto_en` and `auto_to` = N raw samples in WAIT without a trigger -> fires on the Nth (trig_real = 0, like force).
- `fire` (comb, same cycle as the sample) goes to DigEnc.trig; `trig_phase` latches `phase` (raw-sample index inside the
  decimation window, from the decimator) so the CPU can place the trigger to raw-sample resolution.
- FLUSH lasts 2 clocks: `flush` in the first (DigEnc emits its last word, visible in the second), then DONE.
Fields for the register map: cfg = src, slope, level, lo, hi, pre, post, auto_en, auto_to; pulses = arm, force, stop;
status = state, trig_valid, trig_real, trig_phase, done.
Self-check against the Python model: python3 trigger.py  (log <repo>/tmp/logs/capture_trigger.log)
"""
import random
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, Mux, Signal
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_trigger.log"
IDLE, PRE, WAIT, POST, FLUSH, DONE = range(6)
CNT_W = 24


# ---------------------------------------------------------------- model
class TrigModel:
    def __init__(self, cfg):
        self.c = cfg
        self.state = IDLE
        self.fire_idx = None
        self.n = 0

    @property
    def cap_en(self):
        return self.state in (PRE, WAIT, POST)

    def arm(self):
        self.state, self.ra, self.fa, self.fp = PRE, 0, 0, 0
        self.cnt = self.c["pre"]
        self.valid = self.real = 0
        self.phase = 0
        self.fire_idx, self.n = None, 0

    def force(self):
        if self.state in (PRE, WAIT):
            self.fp = 1

    def stop(self):
        if self.cap_en:
            self.state = FLUSH

    def sample(self, xa, xb, cnt_stb, phase):
        c = self.c
        x = xb if c["src"] else xa
        lo, hi = c["lo"], c["hi"]
        ge = x >= c["level"]
        last = self.cnt <= 1
        fire = False
        if self.state == PRE:
            if cnt_stb:
                if last:
                    self.state, self.cnt = WAIT, c["auto_to"]
                else:
                    self.cnt -= 1
        elif self.state == WAIT:
            edge = (c["slope"] != 1 and self.ra and ge) or (c["slope"] != 0 and self.fa and not ge)
            auto = c["auto_en"] and last
            if edge or self.fp or auto:
                fire = True
                self.state, self.cnt = POST, c["post"]
                self.valid, self.real, self.phase = 1, int(bool(edge)), phase
                self.fire_idx = self.n
            else:
                self.cnt -= 1
        elif self.state == POST:
            if cnt_stb:
                if last:
                    self.state = FLUSH
                else:
                    self.cnt -= 1
        if self.state in (PRE, WAIT) or fire:
            self.ra |= x < lo
            self.fa |= x >= hi
        self.n += 1
        return fire


# ---------------------------------------------------------------- HDL
class Trigger(Elaboratable):
    def __init__(self, sw=8):
        self.xa = Signal(sw)
        self.xb = Signal(sw)
        self.stb = Signal()
        self.cnt_stb = Signal()
        self.phase = Signal(CNT_W)
        self.src = Signal()
        self.slope = Signal(2)
        self.level = Signal(sw)
        self.lo = Signal(sw)
        self.hi = Signal(sw)
        self.pre = Signal(16)
        self.post = Signal(16)
        self.auto_en = Signal()
        self.auto_to = Signal(CNT_W)
        self.arm = Signal()
        self.force = Signal()
        self.stop = Signal()
        self.fire = Signal()           # comb, same cycle as the firing sample
        self.cap_en = Signal()         # gate stb to the capture path with this
        self.wr_en = Signal()          # memory write enable (cap_en + flush words)
        self.flush = Signal()          # one-clock pulse
        self.state = Signal(3)
        self.trig_valid = Signal()
        self.trig_real = Signal()
        self.trig_phase = Signal(CNT_W)
        self.done = Signal()

    def elaborate(self, platform):
        m = Module()
        sw = len(self.xa)
        st = self.state
        cnt = Signal(CNT_W)
        fl2 = Signal()
        ra = Signal()
        fa = Signal()
        fp = Signal()

        x = Signal(sw)
        m.d.comb += x.eq(Mux(self.src, self.xb, self.xa))
        ge = Signal()
        m.d.comb += ge.eq(x >= self.level)
        last = Signal()
        m.d.comb += last.eq(cnt[1:] == 0)
        edge = Signal()
        m.d.comb += edge.eq(((self.slope != 1) & ra & ge) | ((self.slope != 0) & fa & ~ge))
        waiting = Signal()
        m.d.comb += [waiting.eq(st == WAIT),
                     self.fire.eq(self.stb & waiting & (edge | fp | (self.auto_en & last))),
                     self.cap_en.eq((st == PRE) | waiting | (st == POST)),
                     self.wr_en.eq(self.cap_en | (st == FLUSH)),
                     self.flush.eq((st == FLUSH) & ~fl2),
                     self.done.eq(st == DONE)]

        with m.If(self.force & ((st == PRE) | waiting)):
            m.d.sync += fp.eq(1)
        with m.If(self.stb & ((st == PRE) | waiting)):
            m.d.sync += [ra.eq(ra | (x < self.lo)), fa.eq(fa | (x >= self.hi))]

        with m.Switch(st):
            with m.Case(PRE):
                with m.If(self.cnt_stb):
                    with m.If(last):
                        m.d.sync += [st.eq(WAIT), cnt.eq(self.auto_to)]
                    with m.Else():
                        m.d.sync += cnt.eq(cnt - 1)
            with m.Case(WAIT):
                with m.If(self.stb):
                    with m.If(self.fire):
                        m.d.sync += [st.eq(POST), cnt.eq(self.post), self.trig_valid.eq(1),
                                     self.trig_real.eq(edge), self.trig_phase.eq(self.phase)]
                    with m.Else():
                        m.d.sync += cnt.eq(cnt - 1)
            with m.Case(POST):
                with m.If(self.cnt_stb):
                    with m.If(last):
                        m.d.sync += st.eq(FLUSH)
                    with m.Else():
                        m.d.sync += cnt.eq(cnt - 1)
            with m.Case(FLUSH):
                m.d.sync += fl2.eq(~fl2)
                with m.If(fl2):
                    m.d.sync += st.eq(DONE)

        with m.If(self.stop & ((st == PRE) | waiting | (st == POST))):
            m.d.sync += st.eq(FLUSH)
        with m.If(self.arm):
            m.d.sync += [st.eq(PRE), cnt.eq(self.pre), ra.eq(0), fa.eq(0), fp.eq(0), fl2.eq(0),
                         self.trig_valid.eq(0), self.trig_real.eq(0)]
        return m


class CaptureDig(Elaboratable):
    """One digital-mode channel: trigger engine + DigEnc wired as the top level will (cnt_stb = stb)."""

    def __init__(self):
        from dig_enc import DigEnc
        self.trig = Trigger()
        self.dig = DigEnc()
        self.xa, self.xb, self.stb = self.trig.xa, self.trig.xb, self.trig.stb

    def elaborate(self, platform):
        m = Module()
        t, d = self.trig, self.dig
        m.submodules.trig = t
        m.submodules.dig = d
        m.d.comb += [t.cnt_stb.eq(t.stb), d.x.eq(t.xa), d.stb.eq(t.stb & t.cap_en),
                     d.trig.eq(t.fire), d.clr.eq(t.arm), d.flush.eq(t.flush)]
        return m


def run_integration(cfg, xs, lo, hi):
    """Trigger + DigEnc: decoded words must equal the Schmitt bits of the stored samples, trigger in the hit word."""
    dut = CaptureDig()
    out = dict(words=[], fire=None, n=0, partial=0)

    async def bench(ctx):
        t, d = dut.trig, dut.dig
        for k in ("src", "slope", "level", "lo", "hi", "pre", "post", "auto_en", "auto_to"):
            ctx.set(getattr(t, k), cfg[k])
        ctx.set(d.lo, lo)
        ctx.set(d.hi, hi)
        ctx.set(t.arm, 1)
        await ctx.tick()
        ctx.set(t.arm, 0)
        i = cyc = 0
        limit = len(xs) * 2 + 120
        while True:
            cyc += 1
            assert cyc <= limit, f"integration did not finish: {limit} cycles = 2 x samples + margin"
            feed = ctx.get(t.cap_en) and i < len(xs)
            ctx.set(t.stb, int(feed))
            ctx.set(t.stop, int(i == len(xs) and ctx.get(t.cap_en)))
            if feed:
                ctx.set(t.xa, xs[i][0])
                ctx.set(t.xb, xs[i][1])
            await ctx.delay(1e-9)
            if feed and ctx.get(t.fire):
                out["fire"] = i
            await ctx.tick()
            if ctx.get(d.word_stb):
                out["words"].append((ctx.get(d.word), ctx.get(d.hit), ctx.get(d.trig_off), ctx.get(d.trig_at_start)))
            if feed:
                i += 1
            if ctx.get(t.done):
                break
        out["n"], out["partial"] = i, ctx.get(d.partial)

    sim = Simulator(dut)
    sim.add_clock(1e-8)
    sim.add_testbench(bench)
    sim.run()
    return out


def integration_cases(rng):
    def nrz(n, bit, noise):
        lv = []
        while len(lv) < n:
            lv += [rng.choice((60, 200))] * bit
        return [min(255, max(0, round(v + rng.gauss(0, noise)))) for v in lv[:n]]
    for name, bit, post, pre, src in (("nrz25", 25, 300, 20, 0), ("nrz3", 3, 100, 5, 0), ("nrz100_b", 100, 700, 50, 1),
                                      ("nrz1", 1, 60, 10, 0), ("nrz17", 17, 77, 0, 0)):
        a = nrz(4000, bit, 0.7)
        b = nrz(4000, bit * 2 + 1, 0.7) if src else a
        yield name, cfg_of(src=src, slope=2, hyst=8, pre=pre, post=post, auto_en=1, auto_to=3000), list(zip(a, b))


def integration(lines):
    from dig_enc import BLK, decode, schmitt, word_len
    rng = random.Random(7)
    ok = True
    for name, cfg, xs in integration_cases(rng):
        r = run_integration(cfg, xs, 120, 136)
        dec = decode([w for w, _, _, _ in r["words"]], r["partial"])
        stored = [a for a, _ in xs[:r["n"]]]
        rt = dec == schmitt(stored, 120, 136)
        hits = [(sum(word_len(w) for w, _, _, _ in r["words"][:k]), 0 if z else off)
                for k, (_, h, off, z) in enumerate(r["words"]) if h]
        place = len(hits) == 1 and r["fire"] is not None and hits[0][0] + hits[0][1] == r["fire"]
        ok &= rt and place
        lines.append(f"integ {name:10s} stored={r['n']:5d} words={len(r['words']):4d} partial={r['partial']:2d} fire={r['fire']} "
                     f"roundtrip={'PASS' if rt else 'FAIL'} place={'PASS' if place else 'FAIL'}")
    return ok


# ---------------------------------------------------------------- self-check
def run_hdl(cfg, xs, dec, force_at, stop_at, gap_rng):
    """xs = [(xa, xb)]. Feeds samples while cap_en is high. Returns dict like the model's results."""
    dut = Trigger()
    res = {}

    async def bench(ctx):
        for k in ("src", "slope", "level", "lo", "hi", "pre", "post", "auto_en", "auto_to"):
            ctx.set(getattr(dut, k), cfg[k])
        ctx.set(dut.arm, 1)
        await ctx.tick()
        ctx.set(dut.arm, 0)
        i = cyc = 0
        fire_idx = None
        limit = len(xs) * 4 + 60
        while not ctx.get(dut.done):
            cyc += 1
            assert cyc <= limit, f"capture did not finish: {limit} cycles = 4 x samples + margin"
            feed = ctx.get(dut.cap_en) and i < len(xs) and (gap_rng.random() < 0.7 if gap_rng else True)
            ctx.set(dut.stb, int(feed))
            ctx.set(dut.force, int(feed and i == force_at))
            ctx.set(dut.stop, int((feed and i == stop_at) or (i == len(xs) and ctx.get(dut.cap_en))))
            if feed:
                ctx.set(dut.xa, xs[i][0])
                ctx.set(dut.xb, xs[i][1])
                ctx.set(dut.cnt_stb, int(i % dec == 0))
                ctx.set(dut.phase, (i * 37) & 0xFFFFFF)
            else:
                ctx.set(dut.cnt_stb, 0)
            await ctx.delay(1e-9)
            if feed and ctx.get(dut.fire):
                fire_idx = i
            await ctx.tick()
            if feed:
                i += 1
        res.update(fire_idx=fire_idx, n=i, valid=ctx.get(dut.trig_valid), real=ctx.get(dut.trig_real),
                   phase=ctx.get(dut.trig_phase))

    sim = Simulator(dut)
    sim.add_clock(1e-8)
    sim.add_testbench(bench)
    sim.run()
    return res


def run_model(cfg, xs, dec, force_at, stop_at):
    m = TrigModel(cfg)
    m.arm()
    i = 0
    while m.cap_en and i < len(xs):
        m.sample(xs[i][0], xs[i][1], int(i % dec == 0), (i * 37) & 0xFFFFFF)
        if i == force_at:
            m.force()
        if i == stop_at:
            m.stop()
        i += 1
    m.stop()
    return dict(fire_idx=m.fire_idx, n=i, valid=m.valid, real=m.real, phase=m.phase)


def cfg_of(**kw):
    c = dict(src=0, slope=0, level=128, hyst=4, pre=10, post=20, auto_en=0, auto_to=0)
    c.update(kw)
    c["lo"], c["hi"] = max(c["level"] - c["hyst"], 0), min(c["level"] + c["hyst"], 255)
    return c


def cases(rng):
    def noisy(vals, s):
        return [min(255, max(0, round(v + rng.gauss(0, s)))) for v in vals]
    sine = [128 + 90 * __import__("math").sin(i * 0.12) for i in range(600)]
    glitch = [140] * 80 + [128 + rng.choice((-3, 3)) for _ in range(80)] + [110] * 40 + [140] * 80 + [118] * 120
    flat = [100] * 400
    pair = lambda a, b=None: list(zip(a, b if b is not None else [255 - v for v in a]))
    yield "rise", cfg_of(), pair(noisy(sine, 1.0)), 1, None, None
    yield "fall", cfg_of(slope=1), pair(noisy(sine, 1.0)), 1, None, None
    yield "both", cfg_of(slope=2, pre=3, post=7), pair(noisy(sine, 1.0)), 1, None, None
    yield "src_b_rise", cfg_of(src=1), pair(noisy(sine, 1.0)), 1, None, None
    yield "hyst_blocks_glitch", cfg_of(hyst=8, pre=4), pair(glitch), 1, None, None
    yield "hyst0_glitch", cfg_of(hyst=0, pre=4), pair(glitch), 1, None, None
    yield "dec4_phase", cfg_of(pre=5, post=9), pair(noisy(sine, 1.0)), 4, None, None
    yield "auto", cfg_of(auto_en=1, auto_to=50), pair(flat), 1, None, None
    yield "auto_dec8", cfg_of(auto_en=1, auto_to=33, pre=2, post=2), pair(flat), 8, None, None
    yield "no_trigger", cfg_of(), pair(flat), 1, None, None
    yield "force", cfg_of(), pair(flat), 1, 77, None
    yield "force_in_pre", cfg_of(pre=40), pair(flat), 1, 5, None
    yield "stop_in_wait", cfg_of(), pair(flat), 1, None, 120
    yield "stop_in_post", cfg_of(post=500), pair(noisy(sine, 1.0)), 1, None, 150
    yield "post0_pre0", cfg_of(pre=0, post=0), pair(noisy(sine, 1.0)), 1, None, None


def main():
    rng = random.Random(323)
    lines, ok = [], True
    for name, cfg, xs, dec, force_at, stop_at in cases(rng):
        exp = run_model(cfg, xs, dec, force_at, stop_at)
        for gap in (False, True):
            got = run_hdl(cfg, xs, dec, force_at, stop_at, random.Random(5) if gap else None)
            same = got == exp
            ok &= same
            lines.append(f"{name:20s} gap={int(gap)} fire={exp['fire_idx']} real={exp['real']} "
                         f"phase={exp['phase']} n={exp['n']} {'PASS' if same else 'FAIL ' + str(got) + ' vs ' + str(exp)}")
    ok &= integration(lines)
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
