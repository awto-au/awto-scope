#!/usr/bin/env python3
"""Decimation of the 2-wide sample stream (A earlier, B later per clock), before the capture ring.

- `log2` = n, `minmax` = mode. Output is one (out_a, out_b) pair per `out_stb`.
- n = 0: pairs pass through (250 MSa/s), either mode.
- `dual` (both channels on, awto-2000#338): a = CH1 and b = CH2 sampled together, each at 125 MSa/s. n = 0 passes the pair.
  SAMPLE: the pair of the first clock of every 2^n-clock window. MINMAX: per window two pairs, (min a, min b) then
  (max a, max b), min / max per channel over 2^n samples.
- SAMPLE (minmax = 0): slice A of the first clock of every 2^(n-1)-clock window; two kept samples per pair.
- MINMAX (minmax = 1): per window of 2^n clocks (2^(n+1) samples) one pair (min, max) over both slices.
  Same time per pair as SAMPLE at the same n. The CPU orders each pair along the waveform.
- Windows are counted by a 15-bit down counter with a registered "first clock" flag; no shifter or adder
  on the data path. Stages: input, pair compare, pair sort (lo, hi), compare flags one clock ahead, min/max accumulate (also the output register).
- `out_stb` is combinational from stage flags; (out_a, out_b) is valid in that cycle only.

Amaranth, self-checked against a Python model: python3 decimate.py  (log <repo>/tmp/decimate.log)
"""
import os
import random
from types import SimpleNamespace
from amaranth import Elaboratable, Module, Signal, Mux
from amaranth.sim import Simulator

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "decimate.log")


class Decimate(Elaboratable):
    MAX_LOG2 = 15
    CW = 15

    def __init__(self, sw=8):
        self.sw = sw
        self.a = Signal(sw); self.b = Signal(sw); self.stb = Signal(init=1)
        self.log2 = Signal(4)
        self.minmax = Signal()
        self.dual = Signal()
        self.out_a = Signal(sw); self.out_b = Signal(sw); self.out_stb = Signal()
        self.out_sec = Signal()   # dual MINMAX: this output is the (max, max) entry

    def elaborate(self, platform):
        m = Module()
        g = SimpleNamespace()
        self._mask(m, g)
        self._front(m, g)
        self._accumulate(m, g)
        self._output(m, g)
        return m

    def _mask(self, m, g):
        # clocks per window - 1; registered: log2 / minmax change only on a config write
        mask = Signal(self.CW)
        mm = Signal(); bypass = Signal(); mask0 = Signal(); dl = Signal()
        with m.Switch(self.log2):
            for n in range(1, self.MAX_LOG2 + 1):
                with m.Case(n):
                    m.d.sync += mask.eq(Mux(self.minmax | self.dual, (1 << n) - 1, (1 << (n - 1)) - 1))
            with m.Default():
                m.d.sync += mask.eq(0)
        m.d.sync += [mm.eq(self.minmax), dl.eq(self.dual), bypass.eq(self.log2 == 0), mask0.eq(mask == 0)]
        vars(g).update(mask=mask, mm=mm, bypass=bypass, mask0=mask0, dl=dl)

    def _front(self, m, g):
        mask, mask0, mm, bypass, dl = g.mask, g.mask0, g.mm, g.bypass, g.dl
        sw = self.sw
        # stage 0: window counter. `keep` = this clock opens a window (registered).
        cnt = Signal(self.CW); keep = Signal(init=1)
        a0 = Signal(sw, reset_less=True); b0 = Signal(sw, reset_less=True); f0 = Signal(); v0 = Signal()
        m.d.sync += [a0.eq(self.a), b0.eq(self.b), f0.eq(keep), v0.eq(self.stb)]
        with m.If(bypass):
            m.d.sync += [cnt.eq(0), keep.eq(1)]
        with m.Elif(self.stb):
            with m.If(keep):
                m.d.sync += [cnt.eq(mask), keep.eq(mask0)]
            with m.Else():
                m.d.sync += [cnt.eq(cnt - 1), keep.eq(cnt == 1)]

        # stage 1: register the pair compare (own stage: compare + select did not fit one clock)
        gt1 = Signal(reset_less=True); a1 = Signal(sw, reset_less=True); b1 = Signal(sw, reset_less=True); f1a = Signal(); v1a = Signal()
        m.d.sync += [gt1.eq(a0 > b0), a1.eq(a0), b1.eq(b0), f1a.eq(f0), v1a.eq(v0)]

        # stage 2: sort the pair (MINMAX), or pass a / a (SAMPLE), or a / b (bypass)
        lo1 = Signal(sw, reset_less=True); hi1 = Signal(sw, reset_less=True); f1 = Signal(); v1 = Signal()
        sel_lo = Signal(); sel_hi = Signal()
        # dual: SAMPLE keeps (a, b); MINMAX lane A takes a only (lane B below takes b)
        m.d.comb += [sel_lo.eq(mm & ~bypass & ~dl & gt1), sel_hi.eq(bypass | (dl & ~mm) | (mm & ~dl & ~gt1))]
        lbx = Signal(sw, reset_less=True)
        m.d.sync += [lo1.eq(Mux(sel_lo, b1, a1)), hi1.eq(Mux(sel_hi, b1, a1)), f1.eq(f1a), v1.eq(v1a), lbx.eq(b1)]
        vars(g).update(lo1=lo1, hi1=hi1, f1=f1, v1=v1, lbx=lbx)

    def _accumulate(self, m, g):
        lo1, hi1, f1, v1, lbx, bypass, mm, dl = g.lo1, g.hi1, g.f1, g.v1, g.lbx, g.bypass, g.mm, g.dl
        sw = self.sw
        # stage 3: accumulate into mn / mx (the output registers). The compares have no feedback path:
        # stage 2 holds x[k] while mn / mx hold the result through x[k-2], so
        #   x[k] < min(x[0..k-1])  =  (x[k] < mn) & (x[k] < x[k-1])      (x[k-1] opens the window: only the 2nd term)
        # is computed one clock ahead into flag registers. Needs a continuous `stb`.
        mn = Signal(sw, reset_less=True); mx = Signal(sw, reset_less=True)
        lo2 = Signal(sw, reset_less=True); hi2 = Signal(sw, reset_less=True); f2 = Signal(); v2 = Signal(); fp2 = Signal()
        lt_a = Signal(reset_less=True); lt_b = Signal(reset_less=True); gt_a = Signal(reset_less=True); gt_b = Signal(reset_less=True)   # flags: no reset term in the compare cone
        m.d.sync += [lo2.eq(lo1), hi2.eq(hi1), f2.eq(f1), v2.eq(v1), fp2.eq(f2),
                     lt_a.eq(lo1 < mn), lt_b.eq(lo1 < lo2), gt_a.eq(hi1 > mx), gt_b.eq(hi1 > hi2)]
        half = Signal(); started = Signal(); emit_s = Signal()
        take_mn = Signal(); take_mx = Signal()
        new = Signal()
        m.d.comb += new.eq(v2 & f2)
        with m.If(bypass):
            m.d.comb += [take_mn.eq(v2), take_mx.eq(v2)]
        with m.Elif(dl & ~mm):
            m.d.comb += [take_mn.eq(new), take_mx.eq(new)]
        with m.Elif(mm):
            m.d.comb += [take_mn.eq(v2 & (f2 | (lt_b & (fp2 | lt_a)))),
                         take_mx.eq(v2 & (f2 | (gt_b & (fp2 | gt_a))))]
        with m.Else():
            m.d.comb += [take_mn.eq(new & ~half), take_mx.eq(new & half)]
        with m.If(take_mn):
            m.d.sync += mn.eq(lo2)
        with m.If(take_mx):
            m.d.sync += mx.eq(hi2)
        m.d.sync += emit_s.eq(Mux(bypass, v2, new & (half | dl) & ~mm))
        with m.If(bypass | mm | dl):
            m.d.sync += half.eq(0)
        with m.Elif(new):
            m.d.sync += half.eq(~half)
        with m.If(bypass | ~mm):
            m.d.sync += started.eq(0)
        with m.Elif(new):
            m.d.sync += started.eq(1)

        # dual MINMAX lane B: the same accumulate on b (lo = hi = b), same flags / strobes as lane A
        lb2 = Signal(sw, reset_less=True); mnb = Signal(sw, reset_less=True); mxb = Signal(sw, reset_less=True)
        lt_a2 = Signal(reset_less=True); lt_b2 = Signal(reset_less=True); gt_a2 = Signal(reset_less=True); gt_b2 = Signal(reset_less=True)
        m.d.sync += [lb2.eq(lbx), lt_a2.eq(lbx < mnb), lt_b2.eq(lbx < lb2), gt_a2.eq(lbx > mxb), gt_b2.eq(lbx > lb2)]
        with m.If(v2 & (f2 | (lt_b2 & (fp2 | lt_a2)))):
            m.d.sync += mnb.eq(lb2)
        with m.If(v2 & (f2 | (gt_b2 & (fp2 | gt_a2)))):
            m.d.sync += mxb.eq(lb2)
        vars(g).update(mn=mn, mx=mx, mnb=mnb, mxb=mxb, new=new, started=started, emit_s=emit_s)

    def _output(self, m, g):
        bypass, mm, dl, mn = g.bypass, g.mm, g.dl, g.mn
        mx, mnb, mxb, new = g.mx, g.mnb, g.mxb, g.new
        started, emit_s = g.started, g.emit_s
        sw = self.sw
        # output registers. dual MINMAX: entry 1 = (min a, min b) at the window event, entry 2 = (max a, max b) one clock later
        ev = Signal(); ev2 = Signal(); hx = Signal(sw, reset_less=True); hxb = Signal(sw, reset_less=True)
        oa = Signal(sw, reset_less=True); ob = Signal(sw, reset_less=True); ost = Signal(); osec = Signal()
        m.d.comb += ev.eq(mm & dl & ~bypass & new & started)
        m.d.sync += [ev2.eq(ev), hx.eq(mx), hxb.eq(mxb),
                     oa.eq(Mux(ev2, hx, mn)),
                     ob.eq(Mux(ev2, hxb, Mux(dl & mm, mnb, mx))),
                     ost.eq(Mux(bypass | ~mm, emit_s, new & started) | ev2), osec.eq(ev2)]
        m.d.comb += [self.out_a.eq(oa), self.out_b.eq(ob), self.out_stb.eq(ost), self.out_sec.eq(osec)]


def model(clocks, n, minmax, phase, dual=False):
    """Expected (a, b) pairs for a stream of (a, b) clocks; windows start at clock `phase`."""
    if n == 0:
        return list(clocks)
    out = []
    if dual:
        w = 1 << n
        for s in range(phase, len(clocks) - w + 1, w):
            win = clocks[s:s + w]
            if minmax:
                out += [(min(c[0] for c in win), min(c[1] for c in win)), (max(c[0] for c in win), max(c[1] for c in win))]
            else:
                out.append(win[0])
        return out
    if minmax:
        w = 1 << n
        for s in range(phase, len(clocks) - w + 1, w):
            v = [x for c in clocks[s:s + w] for x in c]
            out.append((min(v), max(v)))
    else:
        w = 1 << (n - 1)
        kept = [clocks[s][0] for s in range(phase, len(clocks), w)]
        out = [(kept[i], kept[i + 1]) for i in range(0, len(kept) - 1, 2)]
    return out


def simulate():
    lines = []

    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    dut = Decimate()
    res = {}
    rnd = random.Random(316)
    cases = [(0, 0, 0), (0, 1, 0), (1, 0, 0), (2, 0, 0), (4, 0, 0), (1, 1, 0), (2, 1, 0), (3, 1, 0), (5, 1, 0),
             (0, 0, 1), (1, 0, 1), (3, 0, 1), (1, 1, 1), (2, 1, 1), (3, 1, 1), (5, 1, 1)]

    def stream(k, n):
        # noise 100..110 plus one single-sample spike per ~2 windows, on either slice
        w = 1 << max(n, 1)
        s = [(rnd.randint(100, 110), rnd.randint(100, 110)) for _ in range(k)]
        for i in range(0, k - w, 2 * w + 3):
            j = i + rnd.randrange(w)
            s[j] = (255, s[j][1]) if rnd.random() < 0.5 else (s[j][0], rnd.choice((0, 255)))
        return s

    async def tb(ctx):
        for n, mmode, dl in cases:
            ctx.set(dut.log2, 0); ctx.set(dut.minmax, 0); ctx.set(dut.dual, 0)
            for _ in range(4):
                await ctx.tick()
            ctx.set(dut.log2, n); ctx.set(dut.minmax, mmode); ctx.set(dut.dual, dl)
            for _ in range(4):
                await ctx.tick()
            data = stream(24 * (1 << max(n, 1)) + 40, n)
            got = []
            for a, b in data:
                ctx.set(dut.a, a); ctx.set(dut.b, b)
                await ctx.tick()
                if ctx.get(dut.out_stb):
                    got.append((ctx.get(dut.out_a), ctx.get(dut.out_b)))
            res[(n, mmode, dl)] = (data, got)

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()

    out("═" * 70); out(" DECIMATE (2-wide, SAMPLE + MINMAX) — self-check"); out("═" * 70)
    allok = True
    for (n, mmode, dl), (data, got) in res.items():
        w = (1 << n) if (mmode or dl) else (1 << max(n - 1, 0))
        period = 1 if n == 0 else (w if (mmode or dl) else 2 * w)
        ok, found = False, None
        if n == 0:
            core = got[6:]
            ok = len(core) > 20 and any(model(data, 0, 0, 0)[k:k + len(core)] == core for k in range(0, 12))
            found = "pass"
        else:
            core = got[7:-2] if (dl and mmode) else got[4:-2]
            for ph in range(period):
                exp = model(data, n, mmode, ph, bool(dl))
                for lag in range(0, 8):
                    if len(core) > 4 and exp[lag:lag + len(core)] == core:
                        ok, found = True, f"phase {ph}"
                        break
                if ok:
                    break
        allok &= ok
        out(f"  n={n} {'dual ' if dl else ''}{'MINMAX' if mmode else 'SAMPLE'}: {len(got)} outputs, {found}  {'PASS' if ok else 'FAIL'}")
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
