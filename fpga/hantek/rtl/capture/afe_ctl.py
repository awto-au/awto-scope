#!/usr/bin/env python3
"""Front-end control: two 74HC595 (U7 = CH1, U1 = CH2) with the latching-relay coil pulse in hardware (awto-2000#316, #324).

- Pads (aw2-pins.tsv): DS = pad 8 / 62, SRCLK = pad 10 / 64, RCLK = pad 9 / 63. DS and SRCLK nets are shared
  by both chips, RCLK is per chip. A frame shifts BOTH registers; only the chip whose RCLK rises takes it.
- Frame: RCLK low, 8 SRCLK rising edges MSB first (bit 7 ends at QH), RCLK rising edge. RCLK idles high.
- Byte layout: [7:5] range, [4] DC, [3] coil >=500 mV, [2] BW limit, [1] CH_OFF, [0] coil <=200 mV.
- `val1` / `val2` must hold their value from `wr` until the job starts (CPU register outputs).
- Write with a coil bit: frame(value), wait `pulse`, frame(value & ~coils), then wait `settle`.
  Write without a coil bit: one frame. CPU writes the value and polls `busy`; it never times the relay.
- One job (frames + waits) runs at a time, so the two coils never carry current together. A write to a
  channel that is still queued replaces the queued value. A write during its own sequence queues after it.
- `pulse` / `settle` are in ticks of 2^TICK_LOG2 clocks (default 1.05 ms at 125 MHz); default 48 = stock's 50 ms.
  Shortest working pulse is unbenched (awto-2000#225); stock value stays until it is.
- SRCLK half period = `half` + 1 clocks. Default 16 clocks per half = 3.9 MHz: 74HC595 fmax is 6 MHz at VCC 2 V
  (NXP datasheet) and VCC is untraced.

Amaranth, self-checked against a behavioural 74HC595 per chip: python3 afe_ctl.py  (log <repo>/tmp/logs/capture_afe_ctl.log)
"""
import random
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, Mux, Signal
from amaranth.sim import Simulator

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_afe_ctl.log"
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

COILS = 0x09
PULSE_TICKS = 48
SETTLE_TICKS = 48
HALF_INIT = 15
TICK_LOG2 = 17          # 2^17 clocks at 125 MHz = 1.0486 ms


class AfeCtl(Elaboratable):
    def __init__(self, tick_log2=TICK_LOG2):
        self.tick_log2 = tick_log2
        # config (cap domain)
        self.val1 = Signal(8); self.wr1 = Signal()      # CH1 / U7, wr = 1-clock pulse
        self.val2 = Signal(8); self.wr2 = Signal()      # CH2 / U1
        self.pulse = Signal(8, init=PULSE_TICKS)
        self.settle = Signal(8, init=SETTLE_TICKS)
        self.half = Signal(4, init=HALF_INIT)
        self.raw_en = Signal()
        self.raw = Signal(4)                            # {RCLK2, RCLK1, DS, SRCLK}
        # pads
        self.ds = Signal(); self.srclk = Signal()
        self.rclk1 = Signal(init=1); self.rclk2 = Signal(init=1)
        # status
        self.busy = Signal(2)                           # [0] CH1, [1] CH2: queued, running or settling

    def elaborate(self, platform):
        m = Module()
        S = m.d.sync
        p = [Signal(), Signal()]
        wr = [self.wr1, self.wr2]

        # one timer for pulse and settle, prescaler restarted when a wait begins
        tl = self.tick_log2
        pre = Signal(tl + 1)
        tick = pre[tl]                                 # carry out of the low bits, one clock every 2^tl
        pre_clr = Signal()
        S += [pre.eq(Mux(pre_clr, 0, pre[:tl] + 1)), pre_clr.eq(0)]

        run = Signal(); hp = Signal(5); hc = Signal(4)
        cur = Signal(); cv = Signal(8); sh = Signal(8)
        step = Signal(2)                                # 0 coil frame, 1 clear frame, 2 plain frame
        wait_p = Signal(); wcnt = Signal(8)
        # hp: 0 RCLK low; odd = bit setup (SRCLK low), even 2..16 = SRCLK high; 17 low hold; 18 RCLK high (latch); 19 end

        for i in range(2):
            with m.If(wr[i]):
                S += p[i].eq(1)                        # val1 / val2 are CPU register outputs: held until the job starts

        def start_frame(val, st):
            return [cv.eq(val), sh.eq(val), step.eq(st), run.eq(1), hp.eq(0), hc.eq(self.half)]

        with m.If(~run & ~wait_p & (p[0] | p[1])):
            c = ~p[0]
            val = Mux(p[0], self.val1, self.val2)
            S += [cur.eq(c)] + start_frame(val, Mux((val & COILS) != 0, 0, 2))
            for i in range(2):
                with m.If(c == i):
                    S += p[i].eq(wr[i])                # a write landing this clock stays queued
        with m.If(run):
            with m.If(hc != 0):
                S += hc.eq(hc - 1)
            with m.Else():
                S += hc.eq(self.half)
                with m.If(hp == 19):
                    S += run.eq(0)
                    with m.If(step != 2):
                        S += [wait_p.eq(1), wcnt.eq(Mux(step == 0, self.pulse, self.settle)), pre_clr.eq(1)]
                with m.Else():
                    S += hp.eq(hp + 1)
                    with m.If((hp[0] == 0) & (hp >= 2) & (hp <= 16)):   # SRCLK falls: next bit
                        S += sh.eq(sh << 1)
        with m.If(wait_p & tick):
            with m.If(wcnt[1:] == 0):
                S += wait_p.eq(0)
                with m.If(step == 0):
                    S += start_frame(cv & ~COILS & 0xFF, 1)
            with m.Else():
                S += wcnt.eq(wcnt - 1)

        low = Signal()                                 # RCLK of the selected chip is low
        m.d.comb += low.eq(run & (hp <= 17))
        S += [self.ds.eq(Mux(self.raw_en, self.raw[1], sh[7])),
              self.srclk.eq(Mux(self.raw_en, self.raw[0], run & ~hp[0] & (hp >= 2) & (hp <= 16))),
              self.rclk1.eq(Mux(self.raw_en, self.raw[2], ~(low & (cur == 0)))),
              self.rclk2.eq(Mux(self.raw_en, self.raw[3], ~(low & (cur == 1))))]
        for i in range(2):
            m.d.comb += self.busy[i].eq(p[i] | ((run | wait_p) & (cur == i)))
        return m


# ---------------------------------------------------------------- self-check
class Chip:
    """Behavioural 74HC595 with an output-change log."""
    def __init__(self):
        self.sr = 0; self.q = 0; self.sh = 0; self.st = 1; self.log = []

    def step(self, ds, sclk, rclk, t):
        if sclk and not self.sh:
            self.sr = ((self.sr << 1) | ds) & 0xFF
        if rclk and not self.st:
            if self.sr != self.q:
                self.log.append((t, self.sr))
            self.q = self.sr
        self.sh, self.st = sclk, rclk


SIM_TL2 = 4
TICK = 1 << SIM_TL2


def run_sim():
    dut = AfeCtl(tick_log2=SIM_TL2)
    c1, c2 = Chip(), Chip()
    res = {}

    async def tb(ctx):
        t = 0

        async def clk(n=1):
            nonlocal t
            for _ in range(n):
                await ctx.tick()
                t += 1
                ds, sk = ctx.get(dut.ds), ctx.get(dut.srclk)
                c1.step(ds, sk, ctx.get(dut.rclk1), t)
                c2.step(ds, sk, ctx.get(dut.rclk2), t)

        async def write(ch, v):
            ctx.set(dut.val1 if ch == 0 else dut.val2, v)
            ctx.set(dut.wr1 if ch == 0 else dut.wr2, 1)
            await clk()
            ctx.set(dut.wr1, 0); ctx.set(dut.wr2, 0)

        async def idle():
            for _ in range(20000):
                await clk()
                if not ctx.get(dut.busy):
                    return True
            return False

        ctx.set(dut.half, 1); ctx.set(dut.pulse, 5); ctx.set(dut.settle, 3)
        await clk(3)
        # 1. coil write on CH1 (200 mV range 0x01 style): pulse then clear
        await write(0, 0x81)
        res["idle1"] = await idle()
        res["c1_log"] = list(c1.log); res["c2_log"] = list(c2.log)
        # 2. both channels back to back, both with coils
        c1.log.clear(); c2.log.clear()
        await write(0, 0x68); await write(1, 0xC8)
        res["idle2"] = await idle()
        res["both"] = (list(c1.log), list(c2.log))
        # 3. plain write (no coil): one frame, no waits
        c1.log.clear(); c2.log.clear(); t0 = t
        await write(1, 0xF6)
        res["idle3"] = await idle()
        res["plain"] = (list(c1.log), list(c2.log), t - t0)
        # 4. latest-wins: second write to CH1 while CH2's sequence is running
        c1.log.clear(); c2.log.clear()
        await write(1, 0x09)
        await clk(2)
        await write(0, 0x10); await write(0, 0x30)
        res["idle4"] = await idle()
        res["lw"] = (list(c1.log), list(c2.log))
        # 5. raw bit-bang 0xA5 on chip 1
        c1.log.clear()
        ctx.set(dut.raw_en, 1)
        for i in range(7, -1, -1):
            for sk in (0, 1):
                ctx.set(dut.raw, ((0xA5 >> i) & 1) << 1 | sk | 0xC)
                await clk(2)
        ctx.set(dut.raw, 0x8); await clk(2); ctx.set(dut.raw, 0xC); await clk(2)
        res["raw"] = c1.q

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return res


def simulate():
    lines = []

    def log(s):
        print(s); lines.append(s)

    res = run_sim()
    ok = True

    def chk(name, cond, extra=""):
        nonlocal ok
        ok &= bool(cond)
        log(f"{name:56s} {'PASS' if cond else 'FAIL'} {extra}")

    L = res["c1_log"]
    chk("coil write CH1: two output changes 0x81 then 0x80", [v for _, v in L] == [0x81, 0x80] and res["idle1"], str(L))
    width = L[1][0] - L[0][0]
    chk("pulse >= 5 ticks and < 6 ticks + frame", 5 * TICK <= width < 6 * TICK + 400, f"width {width} clk, tick {TICK}")
    chk("other chip untouched", res["c2_log"] == [])
    a, b = res["both"]
    chk("both coils: CH1 0x68->0x60, CH2 0xC8->0xC0", [v for _, v in a] == [0x68, 0x60] and [v for _, v in b] == [0xC8, 0xC0] and res["idle2"], f"{a} {b}")
    # coils never overlap: CH1 coil interval = [a0, a1], CH2 coil interval = [b0, b1]
    chk("coil intervals do not overlap", a[1][0] <= b[0][0] or b[1][0] <= a[0][0], f"CH1 {a[0][0]}-{a[1][0]} CH2 {b[0][0]}-{b[1][0]}")
    p1, p2, dt = res["plain"]
    chk("plain write: one change 0xF6, no wait", [v for _, v in p2] == [0xF6] and p1 == [] and dt < 400, f"{dt} clk")
    l1, l2 = res["lw"]
    chk("latest wins: CH1 gets 0x30 only", [v for _, v in l1] == [0x30], f"{l1}")
    chk("CH2 0x09 pulse then clear", [v for _, v in l2] == [0x09, 0x00], f"{l2}")
    chk("raw bit-bang MSB first = 0xA5", res["raw"] == 0xA5, f"0x{res['raw']:02X}")
    log(f"OVERALL: {'PASS' if ok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
