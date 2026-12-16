#!/usr/bin/env python3
"""AFE control: shift a channel's front-end byte into its 74HC595 (U7 = CH1, U1 = CH2).

- Byte layout (OEM REG 0x00/0x01, docs/hantek/fpga-spi.md §3): [7:5] range,
  [4] DC coupling, [3] relay coil >=500 mV, [2] BW limit, [1] channel off,
  [0] relay coil <=200 mV.
- Pads: SRCLK (shared shift clock, idle low, 8 rising edges), RCLK (per-chip latch, idle high,
  low during the shift, one rising edge at the end), DS. MSB first (or LSB first via `lsb`).
- `raw_en` hands the three pads to `raw` = {SRCLK, RCLK, DS} (bench bit-bang, no rebuild).
- The firmware owns the relay pulse: write with the coil bit, wait, write without.

Amaranth, self-checked against a behavioural 74HC595.
"""
import os
from amaranth import Elaboratable, Module, Signal, Mux
from amaranth.sim import Simulator

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(REPO, "tmp", "afe_shift.log")


class AfeShift(Elaboratable):
    """One 74HC595 driver. `go` (one cycle) starts shifting `value`; `busy` while active.

    74HC595 fmax: 6 MHz at VCC 2 V, 30 MHz at 4.5 V (NXP 74HC595 datasheet). U1/U7 VCC
    is untraced. One SHCP phase = 4 `step` strobes (default: every clock), so the pad rate
    is set by the strobe period; the fabric sets it (awto-2000#275).
    """
    def __init__(self):
        self.value = Signal(8)
        self.go = Signal()
        self.busy = Signal()
        self.step = Signal(init=1)
        self.lsb = Signal(); self.inv = Signal()
        self.raw_en = Signal(); self.raw = Signal(3)
        self.ds = Signal(); self.sclk = Signal(); self.latch = Signal(init=1)

    def elaborate(self, platform):
        m = Module()
        # c counts 0..67 steps: bits 0..7 are 8 steps each (SHCP high in the second half), then 4 latch-high steps
        sh = Signal(8); c = Signal(7); run = Signal()
        idx = Signal(3)
        m.d.comb += [idx.eq(Mux(self.lsb, c[3:6], ~c[3:6])), self.busy.eq(run)]
        with m.If(~run):
            with m.If(self.go):
                m.d.sync += [sh.eq(self.value ^ Mux(self.inv, 0xFF, 0)), c.eq(0), run.eq(1)]
        with m.Elif(self.step):
            m.d.sync += c.eq(c + 1)
            with m.If(c == 67):
                m.d.sync += run.eq(0)
        shifting = run & ~c[6]
        m.d.sync += [self.ds.eq(Mux(self.raw_en, self.raw[0], sh.bit_select(idx, 1))),
                     self.latch.eq(Mux(self.raw_en, self.raw[1], ~shifting)),
                     self.sclk.eq(Mux(self.raw_en, self.raw[2], shifting & c[2]))]
        return m


class Hc595Model:
    """Behavioural 74HC595 for testbenches: shift on SRCLK rise, latch on RCLK rise."""
    def __init__(self):
        self.sr = 0; self.q = None; self._sh = 0; self._st = 1

    def step(self, ds, sclk, latch):
        if sclk and not self._sh:
            self.sr = ((self.sr << 1) | ds) & 0xFF     # QA <- DS, shifts towards QH
        if latch and not self._st:
            self.q = self.sr                           # bit 7 = QH
        self._sh, self._st = sclk, latch


# ─────────────────────────────────────────────────────────────────────────
def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    dut = AfeShift()
    got = []
    async def send(ctx, hc, val):
        ctx.set(dut.value, val); ctx.set(dut.go, 1); await ctx.tick(); ctx.set(dut.go, 0)
        for _ in range(200):                # 8 bits x 8 steps + 4 latch steps = 68 clocks at step=1
            await ctx.tick()
            hc.step(ctx.get(dut.ds), ctx.get(dut.sclk), ctx.get(dut.latch))
            if not ctx.get(dut.busy):
                break
        await ctx.tick(); hc.step(ctx.get(dut.ds), ctx.get(dut.sclk), ctx.get(dut.latch))
    async def tb(ctx):
        hc = Hc595Model()
        for val in (0x81, 0x68, 0xF6, 0x00):
            await send(ctx, hc, val)
            got.append((f"0x{val:02X}", val, hc.q))
        ctx.set(dut.lsb, 1); await send(ctx, hc, 0x81 ^ 0x0E)    # LSB first = bit-reversed in the 595
        got.append(("lsb first 0x8F", 0xF1, hc.q)); ctx.set(dut.lsb, 0)
        ctx.set(dut.inv, 1); await send(ctx, hc, 0x68)
        got.append(("inverted 0x68", 0x97, hc.q)); ctx.set(dut.inv, 0)
        ctx.set(dut.raw_en, 1)                                   # bit-bang 0xA5, MSB first
        for i in range(7, -1, -1):
            for raw in ((0xA5 >> i) & 1, ((0xA5 >> i) & 1) | 4):
                ctx.set(dut.raw, raw); await ctx.tick(); await ctx.tick()
                hc.step(ctx.get(dut.ds), ctx.get(dut.sclk), ctx.get(dut.latch))
        for raw in (0, 2):
            ctx.set(dut.raw, raw); await ctx.tick(); await ctx.tick()
            hc.step(ctx.get(dut.ds), ctx.get(dut.sclk), ctx.get(dut.latch))
        got.append(("raw bit-bang 0xA5", 0xA5, hc.q)); ctx.set(dut.raw_en, 0)

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    out("═" * 70); out(" AFE 74HC595 driver — self-check"); out("═" * 70)
    ok = all(v == q for _, v, q in got)
    for n, v, q in got:
        out(f"  wrote {n} -> 595 QH..QA 0x{q if q is not None else 0:02X} (want 0x{v:02X})  {'PASS' if v == q else 'FAIL'}")
    out(""); out(f"OVERALL: {'PASS' if ok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
