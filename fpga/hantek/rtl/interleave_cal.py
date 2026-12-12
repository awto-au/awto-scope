#!/usr/bin/env python3
"""Automatic interleave calibration — continuous, adaptive, on-chip, 2 samples per clock.

- AD9288 = two 8-bit slices, A on ENCA, B on ENCB, 180° apart at 125 MHz -> 250 MSa/s.
  Each fabric clock carries one (A, B) pair (#227).
- Offset mismatch between the slices makes a spur at fs/2 ± f_sig. The OEM corrects it
  once in STM32 software (fw_cali_ch_balance_check); this loop tracks it continuously:
  mean(A) - mean(corrected B) over a window drives an offset on B (LMS, adder-only).
- Gain mismatch needs a multiply (MachXO2 has none): measured here as ppA - ppB for the
  STM32 to fold into the per-range cal LUT.

Amaranth, self-checked (loop converges, spur removed), emits interleave_cal.v.
"""
import os
from amaranth import Elaboratable, Module, Signal, signed
from amaranth.sim import Simulator
from amaranth.back import verilog

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "interleave_cal.log")


class InterleaveCal(Elaboratable):
    def __init__(self, sw=8, win_log2=6, mu_shift=1):
        self.sw = sw
        self.win = 1 << win_log2          # window length in pairs
        self.wl = win_log2
        self.mu = mu_shift
        self.a   = Signal(sw)             # slice A sample (earlier of the pair)
        self.b   = Signal(sw)             # slice B sample
        self.stb = Signal(init=1)
        self.out_a   = Signal(sw)                 # A, LATENCY cycles late
        self.out_b   = Signal(signed(sw + 2))     # offset-corrected B, LATENCY cycles late
        self.out_stb = Signal()
        self.off_b   = Signal(signed(sw + 2))     # applied B offset correction
        # diagnostics (readable over SPI-v2)
        self.meas_offset = Signal(signed(sw + 2))  # raw mean(B) - mean(A); + = B high
        self.gain_err    = Signal(signed(sw + 2))  # ppA - ppB
        self.stable      = Signal()                # residual within ±1 LSB

    LATENCY = 2   # pin register + correction register

    def elaborate(self, platform):
        m = Module()
        sw, wl = self.sw, self.wl
        accw = sw + wl + 2

        # stage 1: register at the pins
        a1 = Signal(sw); b1 = Signal(sw); v1 = Signal()
        m.d.sync += [a1.eq(self.a), b1.eq(self.b), v1.eq(self.stb)]
        # stage 2: apply the B offset
        a2 = Signal(sw); b2 = Signal(sw); cb2 = Signal(signed(sw + 2)); v2 = Signal()
        m.d.sync += [a2.eq(a1), b2.eq(b1), cb2.eq(b1 + self.off_b), v2.eq(v1)]
        m.d.comb += [self.out_a.eq(a2), self.out_b.eq(cb2), self.out_stb.eq(v2)]

        # window statistics on stage-2 data; one A and one B per valid pair
        sumA = Signal(signed(accw)); sumB = Signal(signed(accw)); sumBr = Signal(signed(accw))
        cnt = Signal(wl); wend = Signal()           # wend: this pair ends the window
        minA = Signal(sw, init=(1 << sw) - 1); maxA = Signal(sw)
        minB = Signal(sw, init=(1 << sw) - 1); maxB = Signal(sw)
        # window-end latches, then a 2-cycle update: err, then off_b (keeps adders unchained)
        finA = Signal(signed(accw)); finB = Signal(signed(accw)); finBr = Signal(signed(accw))
        ppA = Signal(sw); ppB = Signal(sw)
        upd1 = Signal(); upd2 = Signal()
        err = Signal(signed(sw + 2))

        m.d.sync += [upd1.eq(0), upd2.eq(upd1)]
        with m.If(v2):
            # B: corrected sum drives the loop, raw sum is the mismatch check
            nA = sumA + a2; nB = sumB + cb2; nBr = sumBr + b2
            lo_a = Signal(sw); hi_a = Signal(sw); lo_b = Signal(sw); hi_b = Signal(sw)
            m.d.comb += [lo_a.eq(minA), hi_a.eq(maxA), lo_b.eq(minB), hi_b.eq(maxB)]
            with m.If(a2 < minA): m.d.comb += lo_a.eq(a2)
            with m.If(a2 > maxA): m.d.comb += hi_a.eq(a2)
            with m.If(b2 < minB): m.d.comb += lo_b.eq(b2)
            with m.If(b2 > maxB): m.d.comb += hi_b.eq(b2)
            m.d.sync += [cnt.eq(cnt + 1), wend.eq(cnt == self.win - 2)]
            with m.If(wend):
                m.d.sync += [
                    finA.eq(nA), finB.eq(nB), finBr.eq(nBr),
                    ppA.eq(hi_a - lo_a), ppB.eq(hi_b - lo_b), upd1.eq(1),
                    sumA.eq(0), sumB.eq(0), sumBr.eq(0),
                    minA.eq((1 << sw) - 1), maxA.eq(0), minB.eq((1 << sw) - 1), maxB.eq(0)]
            with m.Else():
                m.d.sync += [sumA.eq(nA), sumB.eq(nB), sumBr.eq(nBr),
                             minA.eq(lo_a), maxA.eq(hi_a), minB.eq(lo_b), maxB.eq(hi_b)]

        with m.If(upd1):
            m.d.sync += [err.eq((finA >> wl) - (finB >> wl)),
                         self.meas_offset.eq((finBr >> wl) - (finA >> wl)),
                         self.gain_err.eq(ppA - ppB)]
        with m.If(upd2):
            m.d.sync += [self.off_b.eq(self.off_b + (err >> self.mu)),        # LMS correct
                         self.stable.eq((err <= 1) & (err >= -1))]
        return m


# ─────────────────────────────────────────────────────────────────────────
def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    import math
    DOB = 6                       # B slice offset mismatch (+6 LSB)
    dut = InterleaveCal(win_log2=6, mu_shift=1)

    # slow sine (DC 128, amp 40) sampled at 2 per clock: A clean, B offset +DOB
    def pair(k):
        def s(i):
            return 128 + 40 * math.sin(2 * math.pi * i / 500)
        a = int(round(s(2 * k)))
        b = max(0, min(255, int(round(s(2 * k + 1) + DOB))))
        return a, b

    def spur(pairs, offb=0):
        return abs(sum(a for a, _ in pairs) / len(pairs)
                   - sum(b + offb for _, b in pairs) / len(pairs)) / 2

    res = {}
    async def tb(ctx):
        res["before"] = spur([pair(k) for k in range(128)])
        trace = []
        for k in range(2000):
            a, b = pair(k)
            ctx.set(dut.a, a); ctx.set(dut.b, b)
            await ctx.tick()
            if k % 64 == 0:
                trace.append(ctx.get(dut.off_b))
        offb = ctx.get(dut.off_b)
        res.update(trace=trace, offb=offb,
                   after=spur([pair(k) for k in range(2000, 2128)], offb),
                   meas_offset=ctx.get(dut.meas_offset), gain_err=ctx.get(dut.gain_err),
                   stable=ctx.get(dut.stable))

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()

    out("═"*70); out(" AUTOMATIC INTERLEAVE CAL (2 samples/clock) — self-check"); out("═"*70)
    offb = res["offb"]
    out(f"  injected B offset mismatch : +{DOB} LSB")
    out(f"  converged off_b            : {offb}  (should track ≈ -{DOB})")
    out(f"  off_b trajectory (per 64)  : {res['trace'][:12]} …")
    out(f"  interleave spur amplitude  : {res['before']:.2f} → {res['after']:.2f} LSB")
    out(f"  meas_offset (raw mismatch) : {res['meas_offset']:+} LSB")
    out(f"  gain_err (ppA-ppB)         : {res['gain_err']} LSB")
    out(f"  stable                     : {res['stable']}")
    ok_conv  = abs(offb + DOB) <= 1
    ok_spur  = res["after"] < res["before"] / 4
    ok_check = res["meas_offset"] == DOB and res["stable"] == 1
    out(f"  loop converged near -offset : {'PASS' if ok_conv else 'FAIL'}")
    out(f"  spur reduced >4×            : {'PASS' if ok_spur else 'FAIL'}")
    out(f"  check reports true mismatch : {'PASS' if ok_check else 'FAIL'}")

    vpath = os.path.join(os.path.dirname(__file__), "interleave_cal.v")
    d2 = InterleaveCal()
    v = verilog.convert(d2, name="interleave_cal", ports=[
        d2.a, d2.b, d2.stb, d2.out_a, d2.out_b, d2.out_stb, d2.off_b,
        d2.meas_offset, d2.gain_err, d2.stable])
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    allok = ok_conv and ok_spur and ok_check
    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
