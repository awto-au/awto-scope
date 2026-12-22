#!/usr/bin/env python3
"""Self-check of clkplan.py: PLL model, CfgXfer / SnapXfer crossings, LockMon, ClockPlan stub. Log: tmp/logs/capture_clkplan.log"""
import math
import random
from fractions import Fraction
from pathlib import Path

from amaranth.sim import Simulator

from clkplan import (CfgXfer, ClockPlan, IO_LVTTL33_MAX, LOCK_TIMEOUT_MS, LockMon, PLAN_100, PLAN_125, PllCfg, SnapXfer,
                     ladder, search)

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_clkplan.log"

class _Check:
    def __init__(self):
        self.lines = []
        self.ok = True

    def log(self, s):
        print(s); self.lines.append(s)

    def chk(self, name, cond, extra=""):
        self.ok &= bool(cond)
        self.log(f"{name:62s} {'PASS' if cond else 'FAIL'} {extra}")


def _check_pll(c):
    log, chk = c.log, c.chk
    log("== PLL model ==")
    chk("OEM plan within DS-02056 limits", PLAN_125.check() == [], f"VCO {PLAN_125.vco:.0f} MHz, fPFD {PLAN_125.fpfd:.0f}")
    outs = {k: PLAN_125.fout(k) for k in PLAN_125.div}
    chk("OEM outputs 250 / 125 / 62.5 / 250 MHz", outs == {"op": 250.0, "os": 125.0, "os2": 62.5, "os3": 250.0}, str(outs))
    chk("fallback plan: ENC 100 MHz, CLKOP 250", PLAN_100.check() == [] and PLAN_100.fout("os") == 100.0)
    chk("ENC 125 MHz <= LVTTL33 I/O limit 150 MHz", PLAN_125.fout("os") <= IO_LVTTL33_MAX)
    bad = PllCfg(25, 1, 10, {"op": 2, "os": 1, "os2": 8, "os3": 2})        # CLKOS = 500 MHz
    chk("model rejects fOUT 500 MHz", any("fOUT" in b for b in bad.check()), str(bad.check()))
    bad = PllCfg(25, 1, 20, {"op": 2, "os": 4, "os2": 8, "os3": 2})        # VCO 1000
    chk("model rejects fVCO 1000 MHz", any("fVCO" in b for b in bad.check()))
    hits = search(25.0, {"op": 250.0, "os": 125.0})
    chk("search finds the OEM config among exact 250/125 configs", any((h.clki, h.clkfb, h.div["op"]) == (1, 10, 2) for h in hits),
        f"{len(hits)} configs")
    h150 = search(25.0, {"op": 300.0, "os": 150.0})
    chk("a 150 MHz ENC (I/O limit) is reachable in spec", len(h150) > 0, f"{len(h150)} configs, e.g. VCO {h150[0].vco:.0f}" if h150 else "")
    log("ladder, ENC 125 MHz (N = decimation per ADC half; interleaved is 2x):")
    for n, r, ri in ladder(125.0, 10 ** 4):
        log(f"  N={n:<6d} {r:>10.4f} MS/s per channel   {ri:>10.4f} MS/s single-channel interleaved")
    def only25(n):
        d = Fraction(125, n).denominator
        while d % 2 == 0:
            d //= 2
        while d % 5 == 0:
            d //= 5
        return d == 1
    chk("every 1-2-5 step of the 125 MHz ladder is a finite decimal rate", all(only25(n) for n, _, _ in ladder(125.0)))
    chk("LockMon limit = 1.25 x 17.5 ms at 25 MHz", math.ceil(LOCK_TIMEOUT_MS * 25_000) == 546875, f"{math.ceil(LOCK_TIMEOUT_MS * 25_000)} clocks")


def _check_cfgxfer(c):
    log, chk = c.log, c.chk
    log("== CfgXfer sck -> cap, async clocks 48 MHz / 125 MHz, patterns that expose torn words ==")
    dut = CfgXfer(16)
    sent, got = [], []
    pats = [0x0000, 0xFFFF, 0xAAAA, 0x5555, 0x00FF, 0xFF00, 0x1234, 0xEDCB]
    rng = random.Random(3)

    async def tb_put(ctx):
        for i in range(60):
            for _ in range(rng.randint(24, 40)):           # SPI framing: >= 24 SCK clocks between writes
                await ctx.tick("sck")
            v = pats[i % len(pats)]
            ctx.set(dut.din, v); ctx.set(dut.put, 1)
            await ctx.tick("sck")
            ctx.set(dut.put, 0); ctx.set(dut.din, v ^ 0xFFFF)    # din changes right after put: hold must keep v
            sent.append(v)

    async def tb_get(ctx):
        for _ in range(60 * 45 * 3):
            await ctx.tick("cap")
            if ctx.get(dut.dstb):
                got.append(ctx.get(dut.dout))

    s = Simulator(dut)
    s.add_clock(1 / 48e6, domain="sck"); s.add_clock(8e-9, phase=3.1e-9, domain="cap")
    s.add_testbench(tb_put); s.add_testbench(tb_get); s.run()
    chk("60 writes arrive in order, none torn", got == sent and len(sent) == 60, f"sent {len(sent)} got {len(got)}")


def _check_snapxfer(c):
    log, chk = c.log, c.chk
    log("== SnapXfer cap -> sck ==")
    dut = SnapXfer(16)
    snaps = []

    async def tb_cnt(ctx):
        v = 0
        for _ in range(4000):
            v = (v + 0x1111) & 0xFFFF
            ctx.set(dut.live, v)
            await ctx.tick("cap")

    async def tb_rd(ctx):
        for i in range(12):
            for _ in range(30):
                await ctx.tick("sck")
            ctx.set(dut.snap_req, 1); await ctx.tick("sck"); ctx.set(dut.snap_req, 0)
            for _ in range(10):
                await ctx.tick("sck")
            a = ctx.get(dut.snap)
            for _ in range(20):                       # static between requests
                await ctx.tick("sck")
            snaps.append((a, ctx.get(dut.snap)))

    s = Simulator(dut)
    s.add_clock(1 / 48e6, domain="sck"); s.add_clock(8e-9, phase=1.7e-9, domain="cap")
    s.add_testbench(tb_cnt); s.add_testbench(tb_rd); s.run()
    chk("snapshot static after a request, distinct per request", all(a == b for a, b in snaps) and len({a for a, _ in snaps}) == 12,
        f"{len(snaps)} reads")


def _check_lockmon(c):
    log, chk = c.log, c.chk
    log("== LockMon ==")
    for lock_at, name in ((40, "lock before limit"), (None, "never locks")):
        dut = LockMon(limit=100)
        res = {}

        async def tb(ctx, lock_at=lock_at):
            for k in range(300):
                ctx.set(dut.lock, 1 if lock_at is not None and k >= lock_at else 0)
                await ctx.tick("xtal")
                if k == 150:
                    res["t150"] = (ctx.get(dut.timeout), ctx.get(dut.ok))
            if lock_at is not None:
                ctx.set(dut.lock, 0)
                for _ in range(10):
                    await ctx.tick("xtal")
                res["lost"] = ctx.get(dut.lost)

        s = Simulator(dut); s.add_clock(40e-9, domain="xtal"); s.add_testbench(tb); s.run()
        if lock_at is not None:
            chk(f"LockMon {name}: no timeout, ok=1, lost set after drop", res["t150"] == (0, 1) and res["lost"] == 1, str(res))
        else:
            chk(f"LockMon {name}: timeout=1, ok=0", res["t150"] == (1, 0), str(res))


def _check_clockplan(c):
    log, chk = c.log, c.chk
    log("== ClockPlan (hw=False): ENCA/ENCB antiphase, enables, reset until lock ==")
    dut = ClockPlan(hw=False)
    res = {"a": [], "b": [], "rst": []}

    async def tb(ctx):
        ctx.set(dut.lock, 0)
        for _ in range(4):
            await ctx.tick("cap")
        res["rst_pre"] = ctx.get(dut.cap_rst)
        ctx.set(dut.lock, 1)
        for _ in range(6):
            await ctx.tick("cap")
        res["rst_post"] = ctx.get(dut.cap_rst)
        for k in range(8):
            await ctx.tick("cap")
            res["a"].append(ctx.get(dut.enca)); res["b"].append(ctx.get(dut.encb))
        ctx.set(dut.en_b, 0)
        for _ in range(4):
            await ctx.tick("cap")
        res["b_off"] = ctx.get(dut.encb)

    s = Simulator(dut)
    s.add_clock(8e-9, domain="cap")
    s.add_testbench(tb)
    try:
        s.run()
        chk("cap reset held while LOCK low, released after", res["rst_pre"] == 1 and res["rst_post"] == 0, str((res["rst_pre"], res["rst_post"])))
        chk("ENCA/ENCB never both high (antiphase) and B stops when disabled", all(not (x and y) for x, y in zip(res["a"], res["b"])) and res["b_off"] == 0)
    except Exception as e:                      # stub clock wiring is a sim convenience only
        chk("ClockPlan sim stub", False, repr(e))


def simulate():
    c = _Check()
    _check_pll(c)
    _check_cfgxfer(c)
    _check_snapxfer(c)
    _check_lockmon(c)
    _check_clockplan(c)
    log, ok, lines = c.log, c.ok, c.lines
    log(f"OVERALL: {'PASS' if ok else 'FAIL'}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
