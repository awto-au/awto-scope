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
from types import SimpleNamespace

from amaranth import Elaboratable, Module, Mux, Signal, signed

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
        g = SimpleNamespace()
        self._pipeline(m, g)
        self._estimator(m, g)
        self._peak(m, g)
        return m

    def _pipeline(self, m, g):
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
        vars(g).update(dif=dif, a2=a2, rb2=rb2, v2=v2)

    def _estimator(self, m, g):
        dif, v2 = g.dif, g.v2
        S = m.d.sync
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
        vars(g).update(clr=clr, last=last, upd1=upd1)

    def _peak(self, m, g):
        a2, rb2, v2, clr, last, upd1 = g.a2, g.rb2, g.v2, g.clr, g.last, g.upd1
        S = m.d.sync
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


if __name__ == "__main__":
    from ilv_bal_sim import simulate
    raise SystemExit(0 if simulate() else 1)
