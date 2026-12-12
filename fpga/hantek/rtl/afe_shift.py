#!/usr/bin/env python3
"""AFE control: shift a channel's front-end byte into its 74HC595 (U1 = CH1, U7 = CH2).

- Byte layout (OEM REG 0x00/0x01, docs/hantek/fpga-spi.md §3): [7:5] range,
  [4] DC coupling, [3] relay coil >=500 mV, [2] BW limit, [1] channel off,
  [0] relay coil <=200 mV.
- Shifted MSB first, then STCP pulses: bit 7 lands on QH. The byte-to-Q mapping is
  an unverified assumption (V07's U1 bit order is not traced).
- The firmware owns the relay pulse: write with the coil bit, wait, write without.

Amaranth, self-checked against a behavioural 74HC595.
"""
import os
from amaranth import Elaboratable, Module, Signal
from amaranth.sim import Simulator

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "afe_shift.log")


class AfeShift(Elaboratable):
    """One 74HC595 driver. `go` (one cycle) starts shifting `value`; `busy` while active.

    74HC595 fmax: 6 MHz at VCC 2 V, 30 MHz at 4.5 V (NXP 74HC595 datasheet). U1/U7 VCC
    is untraced, so each SHCP phase lasts `div` fabric clocks: div=4 -> 15.6 MHz at 125 MHz.
    """
    def __init__(self, div=4):
        self.div = div
        self.value = Signal(8)
        self.go = Signal()
        self.busy = Signal()
        self.ds = Signal(); self.shcp = Signal(); self.stcp = Signal()

    def elaborate(self, platform):
        m = Module()
        sh = Signal(8); nbit = Signal(range(9)); tick = Signal(range(self.div))
        step = Signal()
        m.d.comb += [step.eq(tick == self.div - 1), self.ds.eq(sh[7])]
        with m.FSM() as fsm:
            with m.State("IDLE"):
                m.d.sync += tick.eq(0)
                with m.If(self.go):
                    m.d.sync += [sh.eq(self.value), nbit.eq(8)]
                    m.next = "LOW"
            with m.State("LOW"):            # DS valid while SHCP low
                m.d.sync += tick.eq(tick + 1)
                with m.If(step):
                    m.d.sync += [self.shcp.eq(1), tick.eq(0)]
                    m.next = "HIGH"
            with m.State("HIGH"):           # rising SHCP has shifted DS in
                m.d.sync += tick.eq(tick + 1)
                with m.If(step):
                    m.d.sync += [self.shcp.eq(0), sh.eq(sh << 1), nbit.eq(nbit - 1), tick.eq(0)]
                    with m.If(nbit == 1):
                        m.next = "LATCH"
                    with m.Else():
                        m.next = "LOW"
            with m.State("LATCH"):          # STCP high for one phase copies the shift reg out
                m.d.sync += [self.stcp.eq(1), tick.eq(tick + 1)]
                with m.If(step):
                    m.d.sync += [self.stcp.eq(0), tick.eq(0)]
                    m.next = "IDLE"
        m.d.comb += self.busy.eq(~fsm.ongoing("IDLE"))
        return m


class Hc595Model:
    """Behavioural 74HC595 for testbenches: shift on SHCP rise, latch on STCP rise."""
    def __init__(self):
        self.sr = 0; self.q = None; self._sh = 0; self._st = 0

    def step(self, ds, shcp, stcp):
        if shcp and not self._sh:
            self.sr = ((self.sr << 1) | ds) & 0xFF     # QA <- DS, shifts towards QH
        if stcp and not self._st:
            self.q = self.sr                           # bit 7 = QH
        self._sh, self._st = shcp, stcp


# ─────────────────────────────────────────────────────────────────────────
def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    dut = AfeShift(div=4)
    got = []
    async def tb(ctx):
        hc = Hc595Model()
        for val in (0x81, 0x68, 0xF6, 0x00):
            ctx.set(dut.value, val); ctx.set(dut.go, 1); await ctx.tick(); ctx.set(dut.go, 0)
            for _ in range(200):            # 8 bits x 2 phases x div + latch = 72 clocks
                await ctx.tick()
                hc.step(ctx.get(dut.ds), ctx.get(dut.shcp), ctx.get(dut.stcp))
                if not ctx.get(dut.busy):
                    break
            got.append((val, hc.q))

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    out("═" * 70); out(" AFE 74HC595 driver — self-check"); out("═" * 70)
    ok = all(v == q for v, q in got)
    for v, q in got:
        out(f"  wrote 0x{v:02X} -> 595 QH..QA 0x{q if q is not None else 0:02X}  {'PASS' if v == q else 'FAIL'}")
    out(""); out(f"OVERALL: {'PASS' if ok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
