#!/usr/bin/env python3
"""Self-check of ilv_bal.py: HDL vs model, balance quality, gain hook, track hold, strobe gaps. Log: tmp/logs/capture_ilv_bal.log"""
import math
import random
from pathlib import Path

from amaranth.sim import Simulator

from ilv_bal import APPLY_DELAY, IlvBal, clamp8, model

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_ilv_bal.log"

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


class _Run:
    def __init__(self):
        self.lines = []
        self.rng = random.Random(324)
        self.ok = True

    def log(self, x):
        print(x); self.lines.append(x)


def _check_bit_exact(c):
    log, rng = c.log, c.rng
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
        c.ok &= good
        fin = st["off"] / 4
        log(f"{name:28s} outputs={len(outs)} bit-exact={same} pair={pair_ok} off={off_ok} pp={pp_ok} "
            f"final off {fin:+.2f} LSB  {'PASS' if good else 'FAIL'}")


def _check_balance(c):
    log, rng = c.log, c.rng
    log("== balance quality (HDL, W=8 mu=1, noise 0.7 LSB) ==")
    for dob in (-6.0, -2.5, 0.0, 1.0, 3.5, 9.0):
        a, b = wave(8000, rng, "sine_slow", dob=dob)
        outs, st = run_hdl(a, b, dict(win_sel=1, mu=1))
        tail = outs[len(outs) // 2:]
        mdiff = sum(o[1] - o[0] for o in tail) / len(tail)
        before = sum(bb - aa for aa, bb in zip(a[4000:], b[4000:])) / len(a[4000:])
        g = abs(mdiff) <= 0.75
        c.ok &= g
        log(f"B offset {dob:+.1f}: mean(B-A) {before:+.2f} -> {mdiff:+.2f} LSB  {'PASS' if g else 'FAIL'}")


def _check_gain(c):
    log, rng = c.log, c.rng
    log("== gain hook: B gain 1.05 on a slow sine, trim 1/16 (g_s 0) removes most of it ==")
    a, b = wave(8000, rng, "sine_slow", dob=0.0, gb=1.05)
    errs = []
    for g in ((0, 0, 0), (1, 1, 0)):
        outs, _ = run_hdl(a, b, dict(win_sel=1, mu=1, gain=g))
        tail = outs[3000:]
        errs.append(sum(abs(o[1] - o[0]) for o in tail) / len(tail))
    g_ok = errs[1] < errs[0] * 0.5
    c.ok &= g_ok
    log(f"mean |B-A|: no trim {errs[0]:.2f} LSB, trim {errs[1]:.2f} LSB  {'PASS' if g_ok else 'FAIL'}")


def _check_track(c):
    log, rng = c.log, c.rng
    log("== track low (record running): offset frozen ==")
    a, b = wave(6000, rng, "sine_slow", dob=3.0)
    tr = [1] * 2500 + [0] * 3500
    outs, st = run_hdl(a, b, dict(win_sel=0, mu=0), track=tr)
    mo = model(a, b, win_sel=0, mu=0, track=tr)
    same = [(o[0], o[1]) for o in outs] == list(zip(mo[0], mo[1]))
    last_win = max(w[0] for w in mo[2])
    frozen = last_win < 2500 + APPLY_DELAY and st["off"] == [w[2] for w in mo[2]][-1]
    c.ok &= same and frozen
    log(f"hold after pair 2500: model-exact={same} last window ends at pair {last_win} frozen={frozen}  "
        f"{'PASS' if same and frozen else 'FAIL'}")


def _check_strobe(c):
    log, rng = c.log, c.rng
    log("== strobe gaps: converges to the same offset ==")
    a, b = wave(6000, rng, "sine_slow", dob=3.0)
    o1, s1 = run_hdl(a, b, dict(win_sel=0, mu=0))
    o2, s2 = run_hdl(a, b, dict(win_sel=0, mu=0), gaps=True)
    g = len(o2) == len(a) and abs(s1["off"] - s2["off"]) <= 2
    c.ok &= g
    log(f"gapless final off {s1['off']/4:+.2f}, gapped {s2['off']/4:+.2f} LSB, {len(o2)} outputs  {'PASS' if g else 'FAIL'}")


def simulate():
    c = _Run()
    for part in (_check_bit_exact, _check_balance, _check_gain, _check_track, _check_strobe):
        part(c)
    log, allok, lines = c.log, c.ok, c.lines
    log(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
