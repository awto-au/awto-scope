#!/usr/bin/env python3
"""ADC interleave merge + per-capture even/odd balance (awto-2000#316, #324; bench data #318).

- AD9288: half A on ENCA, half B on ENCB, antiphase. One pair per capture clock, A (even) first.
- ilv = 0: pass-through, A and B are two channels. ilv = 1: one channel, 2 samples per clock; B is balanced to A.
- Offset: skew = mean(B_gain_corrected - A) over 2^6/8/10/12 pairs (`win_sel`), Q.2, open loop; B -= round(skew).
  First window after `restart` loads directly, later ones are IIR (`mu` shift). Residual after rounding <= 0.5 LSB.
- `track` high = estimating. The capture FSM drops it at the trigger, so the correction is constant over the record.
  `one_shot` = one window per arm, then freeze. `off_set` preloads skew (UFM delta, or manual mode with track = 0).
- Gain hook (default off): B += or -= (B - 128) >> (g_s + 4). Mismatch is read from a raw capture (ilv = 0) or pp_a / pp_b.
- No multipliers, no wide barrel shifters: window mean and IIR use fixed slices picked by a 2-bit select.
- Options: `with_pp` raw peak-to-peak per window; `with_pair` pair sum / min / max for a 1-sample-per-clock decimator.

Amaranth, self-checked against a Python model: python3 ilv_bal.py  (log <repo>/tmp/logs/capture_ilv_bal.log)
"""
import math
import random
from pathlib import Path

from amaranth import Elaboratable, Module, Mux, Signal, signed
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_ilv_bal.log"
WIN_LOG2 = (6, 8, 10, 12)
SUM_W = 10 + 12            # dif is signed 10 b, window up to 2^12
APPLY_DELAY = 7            # pairs between a window's last pair and the first pair using the new skew


def sra(x, n):
    return x >> n          # Python int >> is arithmetic


def clamp8(v):
    return 0 if v < 0 else 255 if v > 255 else v


class IlvBal(Elaboratable):
    def __init__(self, with_pp=False, with_pair=False):
        self.with_pp, self.with_pair = with_pp, with_pair
        self.latency = 6 if with_pair else 5           # clocks from a / b / stb to out_*
        # config (cap domain, static while capturing)
        self.ilv = Signal()
        self.track = Signal()
        self.restart = Signal()        # pulse at arm
        self.one_shot = Signal()
        self.win_sel = Signal(2)
        self.mu = Signal(2)
        self.off_set = Signal()        # pulse: load off_in into skew
        self.off_in = Signal(signed(12))
        self.g_en = Signal()
        self.g_neg = Signal()
        self.g_s = Signal(2)
        # data
        self.a = Signal(8)
        self.b = Signal(8)
        self.stb = Signal(init=1)
        self.out_a = Signal(8)
        self.out_b = Signal(8)
        self.out_stb = Signal()
        self.pair_sum = Signal(9)
        self.pair_min = Signal(8)
        self.pair_max = Signal(8)
        # status
        self.skew_q2 = Signal(signed(12))              # B - A estimate, Q.2 (B high = positive)
        self.mean_q2 = Signal(signed(12))              # last window
        self.bal_valid = Signal()
        self.pp_a = Signal(8)
        self.pp_b = Signal(8)

    def elaborate(self, platform):
        m = Module()
        S = m.d.sync
        # stage 0: input registers
        a0 = Signal(8); b0 = Signal(8); v0 = Signal()
        S += [a0.eq(self.a), b0.eq(self.b), v0.eq(self.stb)]

        # stage 1: gain term (shift of B - 128), stage 1b: add
        sb0 = Signal(signed(8)); gt0 = Signal(signed(8)); gt = Signal(signed(8)); b_g = Signal(signed(10))
        b1 = Signal(8); a1 = Signal(8); rb1 = Signal(8); v1 = Signal(); a1b = Signal(8); b1b = Signal(8); v1b = Signal()
        gact = Signal(); gact_r = Signal()
        m.d.comb += [sb0.eq(b0 ^ 0x80), gact.eq(self.ilv & self.g_en)]
        with m.Switch(self.g_s):
            for k in range(4):
                with m.Case(k):
                    m.d.comb += gt0.eq(sb0 >> (k + 4))
        S += [gt.eq(gt0), gact_r.eq(gact), b1b.eq(b0), a1b.eq(a0), v1b.eq(v0)]
        S += [b_g.eq(Mux(gact_r, Mux(self.g_neg, b1b - gt, b1b + gt), b1b)),
              a1.eq(a1b), rb1.eq(b1b), v1.eq(v1b)]

        # stage 2: dif for the estimator, skew removed from B
        ob = Signal(signed(10))
        dif = Signal(signed(10)); b_o = Signal(signed(11))
        a2 = Signal(8); rb2 = Signal(8); v2 = Signal()
        S += [dif.eq(b_g - a1), b_o.eq(b_g - Mux(self.ilv, ob, 0)),
              a2.eq(a1), rb2.eq(rb1), v2.eq(v1)]
        S += ob.eq((self.skew_q2 + 2) >> 2)

        # stage 3: clamp
        b3 = Signal(8); a3 = Signal(8); v3 = Signal()
        neg = Signal(); over = Signal()
        m.d.comb += [neg.eq(b_o[10]), over.eq(~b_o[10] & (b_o[8] | b_o[9]))]
        S += [b3.eq(Mux(neg, 0, Mux(over, 255, b_o[:8]))), a3.eq(a2), v3.eq(v2)]
        if self.with_pair:
            S += [self.out_a.eq(a3), self.out_b.eq(b3), self.out_stb.eq(v3),
                  self.pair_sum.eq(a3 + b3),
                  self.pair_min.eq(Mux(a3 < b3, a3, b3)), self.pair_max.eq(Mux(a3 > b3, a3, b3))]
        else:
            m.d.comb += [self.out_a.eq(a3), self.out_b.eq(b3), self.out_stb.eq(v3)]

        # estimator: runs on the stage-2 registers (dif, a2, rb2, v2), same clock as the clamp stage
        mask = Signal(12)
        m.d.comb += mask.eq(Mux(self.win_sel[1], Mux(self.win_sel[0], 0xFFF, 0x3FF),
                                Mux(self.win_sel[0], 0x0FF, 0x03F)))
        trk = Signal()
        m.d.comb += trk.eq(self.track & self.ilv)
        sumr = Signal(signed(SUM_W))
        cnt = Signal(12); last = Signal(); wfirst = Signal(init=1)
        upd1 = Signal(); upd2 = Signal(); upd3 = Signal(); upd4 = Signal()
        first = Signal(init=1)
        err = Signal(signed(13))
        mean = self.mean_q2
        S += [upd1.eq(0), upd2.eq(upd1), upd3.eq(upd2), upd4.eq(upd3)]
        clr = Signal()
        m.d.comb += clr.eq(self.restart | ~trk)
        with m.If(self.restart):
            S += first.eq(1)
        with m.If(clr):
            S += [cnt.eq(0), last.eq(0), wfirst.eq(1)]
        with m.Elif(v2):
            S += [sumr.eq(Mux(wfirst, dif, sumr + dif)), wfirst.eq(last)]
            with m.If(last):
                S += [cnt.eq(0), last.eq(0), upd1.eq(1)]
            with m.Else():
                S += [cnt.eq(cnt + 1), last.eq((cnt | (~mask & 0xFFF)) == 0xFFE)]
        with m.If(upd1):             # sumr holds the finished window for exactly this clock
            S += mean.eq(Mux(self.win_sel[1], Mux(self.win_sel[0], sumr[10:22], sumr[8:20]),
                             Mux(self.win_sel[0], sumr[6:18], sumr[4:16])))
        with m.If(upd2):
            S += err.eq(mean - self.skew_q2)
        step = Signal(signed(13))
        with m.If(upd3):
            S += step.eq(Mux(first, err, Mux(self.mu[1], Mux(self.mu[0], err >> 3, err >> 2),
                                              Mux(self.mu[0], err >> 1, err))))
        with m.If(self.off_set):
            S += self.skew_q2.eq(self.off_in)
        with m.Elif(upd4 & ~(self.one_shot & ~first)):
            S += [self.skew_q2.eq(self.skew_q2 + step), first.eq(0)]
        m.d.comb += self.bal_valid.eq(~first)

        if self.with_pp:
            lo_a = Signal(8, init=255); hi_a = Signal(8); lo_b = Signal(8, init=255); hi_b = Signal(8)
            fla = Signal(8); fha = Signal(8); flb = Signal(8); fhb = Signal(8)
            nlo_a = Signal(8); nhi_a = Signal(8); nlo_b = Signal(8); nhi_b = Signal(8)
            m.d.comb += [nlo_a.eq(Mux(a2 < lo_a, a2, lo_a)), nhi_a.eq(Mux(a2 > hi_a, a2, hi_a)),
                         nlo_b.eq(Mux(rb2 < lo_b, rb2, lo_b)), nhi_b.eq(Mux(rb2 > hi_b, rb2, hi_b))]
            with m.If(clr):
                S += [lo_a.eq(255), hi_a.eq(0), lo_b.eq(255), hi_b.eq(0)]
            with m.Elif(v2):
                with m.If(last):
                    S += [fla.eq(nlo_a), fha.eq(nhi_a), flb.eq(nlo_b), fhb.eq(nhi_b),
                          lo_a.eq(255), hi_a.eq(0), lo_b.eq(255), hi_b.eq(0)]
                with m.Else():
                    S += [lo_a.eq(nlo_a), hi_a.eq(nhi_a), lo_b.eq(nlo_b), hi_b.eq(nhi_b)]
            with m.If(upd1):
                S += [self.pp_a.eq(fha - fla), self.pp_b.eq(fhb - flb)]
        return m


# ---------------------------------------------------------------- model
def model(a, b, ilv=1, win_sel=0, mu=0, gain=(0, 0, 0), off0=0, one_shot=0, track=None, restart_first=True):
    """Slot model, one pair per clock. gain = (en, neg, g_s). Returns (out_a, out_b, offsets per window, pp list)."""
    n = len(a)
    track = track or [1] * n
    W = WIN_LOG2[win_sel]
    off = off0
    first = restart_first
    pending = []          # (pair index where it takes effect, new skew_q2)
    cnt = 0
    sm = 0
    lo_a, hi_a, lo_b, hi_b = 255, 0, 255, 0
    out_a, out_b, wins, pps = [], [], [], []
    for i in range(n):
        for idx, v in list(pending):
            if i >= idx:
                off = v
                pending.remove((idx, v))
        en, ng, gs = gain
        bg = b[i]
        if ilv and en:
            gt = sra(b[i] - 128, gs + 4)
            bg = b[i] - gt if ng else b[i] + gt
        ob = sra(off + 2, 2) if ilv else 0
        out_a.append(a[i])
        out_b.append(clamp8(bg - ob))
        if not (track[i] and ilv):
            cnt = 0; sm = 0
            lo_a, hi_a, lo_b, hi_b = 255, 0, 255, 0
            continue
        sm += bg - a[i]
        lo_a, hi_a = min(lo_a, a[i]), max(hi_a, a[i])
        lo_b, hi_b = min(lo_b, b[i]), max(hi_b, b[i])
        cnt += 1
        if cnt == 1 << W:
            mean = sra(sm, W - 2)
            if one_shot and not first:
                new = None
            else:
                new = mean if first else off + sra(mean - off, mu)
                first = False
                pending.append((i + APPLY_DELAY, new))
            wins.append((i, mean, new))
            pps.append((hi_a - lo_a, hi_b - lo_b))
            cnt = 0; sm = 0
            lo_a, hi_a, lo_b, hi_b = 255, 0, 255, 0
    return out_a, out_b, wins, pps


# ---------------------------------------------------------------- self-check
def wave(n, rng, kind, dob=0.0, gb=1.0, noise=0.7):
    """A and B samples of one signal, B antiphase: A at 2k, B at 2k+1; B has offset dob and gain gb."""
    def s(t):
        if kind == "dc":
            return 100.0
        if kind == "sine_slow":
            return 128 + 90 * math.sin(2 * math.pi * t / 1400.0)
        if kind == "sine_fast":
            return 128 + 90 * math.sin(2 * math.pi * t / 7.3)
        if kind == "square":
            return 60.0 if (t // 90) % 2 else 190.0
        return 128 + rng.uniform(-100, 100)
    a = [clamp8(round(s(2 * k) + rng.gauss(0, noise))) for k in range(n)]
    b = [clamp8(round(128 + (s(2 * k + 1) - 128) * gb + dob + rng.gauss(0, noise))) for k in range(n)]
    return a, b


def run_hdl(a, b, cfg, track=None, gaps=False, **dut_kw):
    dut = IlvBal(**{**dict(with_pp=True, with_pair=True), **dut_kw})
    n = len(a)
    outs = []; st = {}
    rng = random.Random(5)

    async def tb(ctx):
        ctx.set(dut.ilv, cfg.get("ilv", 1)); ctx.set(dut.win_sel, cfg.get("win_sel", 0))
        ctx.set(dut.mu, cfg.get("mu", 0)); ctx.set(dut.one_shot, cfg.get("one_shot", 0))
        g = cfg.get("gain", (0, 0, 0))
        ctx.set(dut.g_en, g[0]); ctx.set(dut.g_neg, g[1]); ctx.set(dut.g_s, g[2])
        if cfg.get("off0"):
            ctx.set(dut.off_in, cfg["off0"]); ctx.set(dut.off_set, 1)
        ctx.set(dut.restart, 1); ctx.set(dut.track, 0); ctx.set(dut.stb, 0)
        await ctx.tick()
        ctx.set(dut.restart, 0); ctx.set(dut.off_set, 0)
        await ctx.tick()
        tr = track or [1] * n
        sched = []                      # per clock: pair index or None (idle)
        for k in range(n):
            sched.append(k)
            if gaps and rng.random() < 0.3:
                sched += [None] * rng.randint(1, 2)
        sched += [None] * (dut.latency + 12)
        for c, k in enumerate(sched):
            # track gates a pair at its stage-3 clock (4 clocks after it is presented)
            kk = sched[c - 4] if c >= 4 else None
            ctx.set(dut.track, tr[kk] if kk is not None else 1)
            if k is not None:
                ctx.set(dut.a, a[k]); ctx.set(dut.b, b[k]); ctx.set(dut.stb, 1)
            else:
                ctx.set(dut.stb, 0)
            await ctx.tick()
            if ctx.get(dut.out_stb):
                outs.append((ctx.get(dut.out_a), ctx.get(dut.out_b), ctx.get(dut.pair_sum),
                             ctx.get(dut.pair_min), ctx.get(dut.pair_max)))
        st["off"] = ctx.get(dut.skew_q2); st["valid"] = ctx.get(dut.bal_valid)
        st["mean"] = ctx.get(dut.mean_q2); st["pp"] = (ctx.get(dut.pp_a), ctx.get(dut.pp_b))

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return outs, st


def simulate():
    lines = []

    def log(x):
        print(x); lines.append(x)

    rng = random.Random(324)
    ok = True
    log("== bit-exact vs model (1 pair per clock) ==")
    cases = [
        ("sine_slow B+3", dict(kind="sine_slow", dob=3.0), dict(win_sel=0, mu=0)),
        ("sine_slow B-4.5 W8 mu1", dict(kind="sine_slow", dob=-4.5), dict(win_sel=1, mu=1)),
        ("square B+2.5 W6 mu2", dict(kind="square", dob=2.5), dict(win_sel=0, mu=2)),
        ("noise B+7 W10 mu3", dict(kind="noise", dob=7.0), dict(win_sel=2, mu=3)),
        ("dc B-2 W12", dict(kind="dc", dob=-2.0), dict(win_sel=3, mu=0)),
        ("sine_fast gain 1.03", dict(kind="sine_fast", dob=1.0, gb=1.03), dict(win_sel=1, mu=0, gain=(1, 1, 1))),
        ("sine_slow gain 0.97 +off", dict(kind="sine_slow", dob=2.0, gb=0.97), dict(win_sel=1, mu=1, gain=(1, 0, 1), off0=12)),
        ("one_shot", dict(kind="sine_slow", dob=3.0), dict(win_sel=0, mu=0, one_shot=1)),
        ("bypass ilv=0", dict(kind="sine_slow", dob=3.0), dict(ilv=0)),
    ]
    for name, wk, cfg in cases:
        n = 6000 if cfg.get("win_sel", 0) < 3 else 14000
        a, b = wave(n, rng, **wk)
        outs, st = run_hdl(a, b, cfg)
        mo = model(a, b, ilv=cfg.get("ilv", 1), win_sel=cfg.get("win_sel", 0), mu=cfg.get("mu", 0),
                   gain=cfg.get("gain", (0, 0, 0)), off0=cfg.get("off0", 0), one_shot=cfg.get("one_shot", 0))
        same = [(o[0], o[1]) for o in outs] == list(zip(mo[0], mo[1]))
        pair_ok = all(o[2] == o[0] + o[1] and o[3] == min(o[0], o[1]) and o[4] == max(o[0], o[1]) for o in outs)
        wins = mo[2]
        off_ok = (not wins) or st["off"] == [w[2] for w in wins if w[2] is not None][-1]
        pp_ok = (not mo[3]) or st["pp"] == mo[3][-1]
        good = same and pair_ok and off_ok and pp_ok and len(outs) == n
        ok &= good
        fin = st["off"] / 4
        log(f"{name:28s} outputs={len(outs)} bit-exact={same} pair={pair_ok} off={off_ok} pp={pp_ok} "
            f"final off {fin:+.2f} LSB  {'PASS' if good else 'FAIL'}")

    log("== balance quality (HDL, W=8 mu=1, noise 0.7 LSB) ==")
    for dob in (-6.0, -2.5, 0.0, 1.0, 3.5, 9.0):
        a, b = wave(8000, rng, "sine_slow", dob=dob)
        outs, st = run_hdl(a, b, dict(win_sel=1, mu=1))
        tail = outs[len(outs) // 2:]
        mdiff = sum(o[1] - o[0] for o in tail) / len(tail)
        before = sum(bb - aa for aa, bb in zip(a[4000:], b[4000:])) / len(a[4000:])
        g = abs(mdiff) <= 0.75
        ok &= g
        log(f"B offset {dob:+.1f}: mean(B-A) {before:+.2f} -> {mdiff:+.2f} LSB  {'PASS' if g else 'FAIL'}")

    log("== gain hook: B gain 1.05 on a slow sine, trim 1/16 (g_s 0) removes most of it ==")
    a, b = wave(8000, rng, "sine_slow", dob=0.0, gb=1.05)
    errs = []
    for g in ((0, 0, 0), (1, 1, 0)):
        outs, _ = run_hdl(a, b, dict(win_sel=1, mu=1, gain=g))
        tail = outs[3000:]
        errs.append(sum(abs(o[1] - o[0]) for o in tail) / len(tail))
    g_ok = errs[1] < errs[0] * 0.5
    ok &= g_ok
    log(f"mean |B-A|: no trim {errs[0]:.2f} LSB, trim {errs[1]:.2f} LSB  {'PASS' if g_ok else 'FAIL'}")

    log("== track low (record running): offset frozen ==")
    a, b = wave(6000, rng, "sine_slow", dob=3.0)
    tr = [1] * 2500 + [0] * 3500
    outs, st = run_hdl(a, b, dict(win_sel=0, mu=0), track=tr)
    mo = model(a, b, win_sel=0, mu=0, track=tr)
    same = [(o[0], o[1]) for o in outs] == list(zip(mo[0], mo[1]))
    last_win = max(w[0] for w in mo[2])
    frozen = last_win < 2500 + APPLY_DELAY and st["off"] == [w[2] for w in mo[2]][-1]
    ok &= same and frozen
    log(f"hold after pair 2500: model-exact={same} last window ends at pair {last_win} frozen={frozen}  "
        f"{'PASS' if same and frozen else 'FAIL'}")

    log("== strobe gaps: converges to the same offset ==")
    a, b = wave(6000, rng, "sine_slow", dob=3.0)
    o1, s1 = run_hdl(a, b, dict(win_sel=0, mu=0))
    o2, s2 = run_hdl(a, b, dict(win_sel=0, mu=0), gaps=True)
    g = len(o2) == len(a) and abs(s1["off"] - s2["off"]) <= 2
    ok &= g
    log(f"gapless final off {s1['off']/4:+.2f}, gapped {s2['off']/4:+.2f} LSB, {len(o2)} outputs  {'PASS' if g else 'FAIL'}")

    allok = ok
    log(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
