#!/usr/bin/env python3
"""Clock plan for the capture gateware (awto-2000#316, #324): PLL model, sample-rate ladder, clock-domain crossings.

- PllCfg: EHXPLLJ limits from DS-02056 Table 3.29 / Fig 2.7 (fVCO 200-800 MHz, fPFD 7-400, fOUT <= 400,
  CLKI/CLKFB dividers 1-40, output dividers 1-128). `check()` lists violations; `search()` finds configs.
- Domains: `cap` = CLKOS (ENCA/ENCB ODDR SCLK + capture fabric), `sck` = SPI SCK (runs only while CS is low),
  `xtal` = crystal (lock monitor only). CLKOP / CLKOS3 stay for the AWG.
- CfgXfer sck -> cap: data held in the SCK domain, toggle crosses (2 FF). SnapXfer cap -> sck: request toggle
  crosses, cap copies live -> snap, the CPU reads snap in a LATER transaction. No handshake needs SCK to run.
- ClockPlan: EHXPLLJ + two ODDRXE for ENCA / ENCB (antiphase), enable per half, dynamic phase pins, lock sync.
  `hw=False` replaces the primitives with logic for simulation.
- LockMon: crystal-domain counter; `timeout` if no lock within 1.25 x worst tLOCK.

Amaranth, self-checked: python3 clkplan.py  (log <repo>/tmp/logs/capture_clkplan.log)
"""
from dataclasses import dataclass, field

from amaranth import ClockDomain, ClockSignal, Elaboratable, Instance, Module, Mux, ResetSignal, Signal
from amaranth.lib.cdc import FFSynchronizer, ResetSynchronizer

# DS-02056 Table 3.29 (sysCLOCK PLL timing), Fig 2.7 (divider ranges). MHz.
FIN = (7.0, 400.0)
FPFD = (7.0, 400.0)
FVCO = (200.0, 800.0)
FOUT = (1.5625, 400.0)
DIV_IN = (1, 40)
DIV_OUT = (1, 128)
IO_LVTTL33_MAX = 150.0       # Table 3.26: LVTTL33 maximum I/O toggle frequency
TLOCK_MS = 17.5              # Table 3.29, larger of the two columns (15 / 17.5 ms)
LOCK_TIMEOUT_MS = TLOCK_MS * 1.25


@dataclass
class PllCfg:
    """INT_DIVD feedback: fVCO = fin / clki * clkfb * clkop (the OEM mode, docs/hantek/fpga.md)."""
    fin: float = 25.0
    clki: int = 1
    clkfb: int = 10
    div: dict = field(default_factory=lambda: {"op": 2, "os": 4, "os2": 8, "os3": 2})

    @property
    def fpfd(self):
        return self.fin / self.clki

    @property
    def vco(self):
        return self.fpfd * self.clkfb * self.div["op"]

    def fout(self, name):
        return self.vco / self.div[name]

    def check(self):
        bad = []
        if not FIN[0] <= self.fin <= FIN[1]:
            bad.append(f"fin {self.fin}")
        if not DIV_IN[0] <= self.clki <= DIV_IN[1] or not DIV_IN[0] <= self.clkfb <= DIV_IN[1]:
            bad.append("CLKI/CLKFB divider range")
        if not FPFD[0] <= self.fpfd <= FPFD[1]:
            bad.append(f"fPFD {self.fpfd}")
        if not FVCO[0] <= self.vco <= FVCO[1]:
            bad.append(f"fVCO {self.vco}")
        for k, d in self.div.items():
            if not DIV_OUT[0] <= d <= DIV_OUT[1]:
                bad.append(f"{k} divider {d}")
            elif not FOUT[0] <= self.fout(k) <= FOUT[1]:
                bad.append(f"fOUT {k} {self.fout(k)}")
        return bad


# OEM plan, bit-decoded from V07 (docs/hantek/fpga.md): known to lock on the unit.
PLAN_125 = PllCfg()
# Fallback if the full-rate capture fabric does not close timing: lower ENC clock (interleaved).
PLAN_100 = PllCfg(div={"op": 2, "os": 5, "os2": 8, "os3": 2})


def search(fin, want, tol=1e-9):
    """All (clki, clkfb, {name: div}) giving exactly the wanted MHz per output name, within the limits."""
    out = []
    for clki in range(DIV_IN[0], DIV_IN[1] + 1):
        for clkfb in range(DIV_IN[0], DIV_IN[1] + 1):
            for dop in range(DIV_OUT[0], DIV_OUT[1] + 1):
                c = PllCfg(fin, clki, clkfb, {"op": dop})
                if c.check():
                    continue
                divs = {"op": dop}
                for name, f in want.items():
                    if name == "op":
                        continue
                    d = c.vco / f
                    if abs(d - round(d)) > tol * d or not DIV_OUT[0] <= round(d) <= DIV_OUT[1]:
                        break
                    divs[name] = round(d)
                else:
                    c.div = divs
                    if not c.check() and abs(c.fout("op") - want.get("op", c.fout("op"))) < 1e-6:
                        out.append(c)
    return out


def ladder(f_enc, n_max=1 << 24):
    """1-2-5 decimation steps N and the sample rate (MS/s) per channel (dual) and interleaved (2x)."""
    rows = []
    for dec in range(0, 8):
        for m in (1, 2, 5):
            n = m * 10 ** dec
            if n <= n_max:
                rows.append((n, f_enc / n, 2 * f_enc / n))
    return rows


# ---------------------------------------------------------------- CDC blocks
class CfgXfer(Elaboratable):
    """src -> dst, `width` bits. `din` must stay stable only while `put` is high; puts >= 4 dst clocks apart."""

    def __init__(self, width, src="sck", dst="cap"):
        self.width, self.src, self.dst = width, src, dst
        self.din = Signal(width); self.put = Signal()
        self.dout = Signal(width); self.dstb = Signal()

    def elaborate(self, platform):
        m = Module()
        hold = Signal(self.width); req = Signal(); req_s = Signal(); prev = Signal()
        m.d[self.src] += [hold.eq(Mux(self.put, self.din, hold)), req.eq(req ^ self.put)]
        m.submodules.sync = FFSynchronizer(req, req_s, o_domain=self.dst, stages=2)
        m.d[self.dst] += [prev.eq(req_s), self.dstb.eq(req_s ^ prev)]
        with m.If(req_s ^ prev):
            m.d[self.dst] += self.dout.eq(hold)
        return m


class SnapXfer(Elaboratable):
    """cap -> sck snapshot: `snap_req` pulse (sck) copies `live` (cap) into `snap` (cap, then static).
    Read `snap` in a later SPI transaction; it only changes on a request."""

    def __init__(self, width, src="sck", dst="cap"):
        self.width, self.src, self.dst = width, src, dst
        self.snap_req = Signal(); self.live = Signal(width); self.snap = Signal(width)

    def elaborate(self, platform):
        m = Module()
        req = Signal(); req_s = Signal(); prev = Signal()
        m.d[self.src] += req.eq(req ^ self.snap_req)
        m.submodules.sync = FFSynchronizer(req, req_s, o_domain=self.dst, stages=2)
        m.d[self.dst] += prev.eq(req_s)
        with m.If(req_s ^ prev):
            m.d[self.dst] += self.snap.eq(self.live)
        return m


class LockMon(Elaboratable):
    """Crystal domain. `ok` follows lock (2 FF); `timeout` sets if lock stays low for `limit` clocks, cleared by lock."""

    def __init__(self, limit, dom="xtal"):
        self.limit, self.dom = limit, dom
        self.lock = Signal(); self.ok = Signal(); self.timeout = Signal(); self.lost = Signal()

    def elaborate(self, platform):
        m = Module()
        d = m.d[self.dom]
        cnt = Signal(range(self.limit + 1)); seen = Signal()
        m.submodules.sync = FFSynchronizer(self.lock, self.ok, o_domain=self.dom, stages=2)
        with m.If(self.ok):
            d += [cnt.eq(0), self.timeout.eq(0), seen.eq(1)]
        with m.Else():
            with m.If(cnt != self.limit):
                d += cnt.eq(cnt + 1)
            with m.Else():
                d += self.timeout.eq(1)
            with m.If(seen):
                d += self.lost.eq(1)       # sticky: lock dropped after it was up
        return m


class ClockPlan(Elaboratable):
    """PLL + ENCA / ENCB. Creates domain `cap` (CLKOS, reset held until lock). Pads: enca, encb."""

    def __init__(self, cfg=PLAN_125, hw=True):
        self.cfg, self.hw = cfg, hw
        self.clk_in = Signal()
        self.en_a = Signal(init=1); self.en_b = Signal(init=1)       # cap domain, from CfgXfer
        self.phase_sel = Signal(2); self.phase_dir = Signal(); self.phase_pulse = Signal()
        self.enca = Signal(); self.encb = Signal()
        self.clkop = Signal(); self.clkos = Signal(); self.clkos2 = Signal()
        self.lock = Signal()
        self.cap_rst = Signal()

    def elaborate(self, platform):
        m = Module()
        c = self.cfg
        m.domains.cap = ClockDomain()
        ena_r = Signal(init=1); enb_r = Signal(init=1)
        pstep = Signal()
        m.d.cap += [ena_r.eq(self.en_a), enb_r.eq(self.en_b), pstep.eq(self.phase_pulse)]
        if self.hw:
            clkfb = Signal()
            m.submodules.pll = Instance(
                "EHXPLLJ", p_CLKI_DIV=c.clki, p_CLKFB_DIV=c.clkfb,
                p_CLKOP_DIV=c.div["op"], p_CLKOS_DIV=c.div["os"], p_CLKOS2_DIV=c.div["os2"], p_CLKOS3_DIV=c.div["os3"],
                p_CLKOP_ENABLE="ENABLED", p_CLKOS_ENABLE="ENABLED", p_CLKOS2_ENABLE="ENABLED", p_CLKOS3_ENABLE="ENABLED",
                p_CLKOP_CPHASE=c.div["op"] - 1, p_CLKOS_CPHASE=c.div["os"] - 1,
                p_CLKOS2_CPHASE=c.div["os2"] - 1, p_CLKOS3_CPHASE=c.div["os3"] - 1,
                p_CLKOP_FPHASE=0, p_CLKOS_FPHASE=0, p_CLKOS2_FPHASE=0, p_CLKOS3_FPHASE=0,
                p_FEEDBK_PATH="INT_DIVD", p_STDBY_ENABLE="DISABLED", p_PLLRST_ENA="DISABLED",
                p_MRST_ENA="DISABLED", p_DPHASE_SOURCE="ENABLED", p_PLL_LOCK_MODE=0, p_INTFB_WAKE="DISABLED",
                i_CLKI=self.clk_in, i_CLKFB=clkfb, o_CLKINTFB=clkfb,
                i_PHASESEL1=self.phase_sel[1], i_PHASESEL0=self.phase_sel[0], i_PHASEDIR=self.phase_dir,
                i_PHASESTEP=pstep, i_LOADREG=0, i_STDBY=0, i_PLLWAKESYNC=0, i_RST=0, i_RESETM=0,
                i_RESETC=0, i_RESETD=0, i_ENCLKOP=1, i_ENCLKOS=1, i_ENCLKOS2=1, i_ENCLKOS3=1,
                o_CLKOP=self.clkop, o_CLKOS=self.clkos, o_CLKOS2=self.clkos2, o_LOCK=self.lock)
            m.d.comb += ClockSignal("cap").eq(self.clkos)
            # ODDRXE: D0 first. ENCA 0,1 / ENCB 1,0 is the opposite of the benched aw2_top.v (ENCB shares the DAC clock net); see awto-2000#316.
            m.submodules.oddr_a = Instance("ODDRXE", i_D0=0, i_D1=1, i_SCLK=self.clkos, i_RST=~ena_r, o_Q=self.enca)
            m.submodules.oddr_b = Instance("ODDRXE", i_D0=1, i_D1=0, i_SCLK=self.clkos, i_RST=~enb_r, o_Q=self.encb)
        else:
            m.d.comb += [self.enca.eq(ClockSignal("cap") & ena_r), self.encb.eq(~ClockSignal("cap") & enb_r)]
        rs = Signal()
        m.d.comb += rs.eq(~self.lock)
        m.submodules.rst = ResetSynchronizer(rs, domain="cap", stages=2)
        m.d.comb += self.cap_rst.eq(ResetSignal("cap"))
        return m


if __name__ == "__main__":
    from clkplan_sim import simulate
    raise SystemExit(0 if simulate() else 1)
