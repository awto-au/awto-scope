#!/usr/bin/env python3
"""Overclock variant of aw2_top.v (awto-2000#374): PLL dividers for a target ENC (CLKOS) MHz, Diamond build.

  oc_variant.py --enc 150 [--op 2] [--os 4] [--build] [--out DIR]
VCO = 25 * CLKFB * CLKOP; CLKOS = VCO / os; bus clock (CLKOS2) = largest VCO/n <= 62.5 MHz (the benched bus rate).
Writes <out>/aw2_top_oc.v (+ build with run_aw2_diamond_build.py, AW2_TOP_V). Log: tmp/logs/oc_variant.log. --kill.
"""
import argparse
import os
import re
import signal
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
LOG = ROOT / "tmp/logs/oc_variant.log"
FVCO = (200.0, 800.0)      # DS-02056 Table 3.29
FOUT_MAX = 400.0
BUS_MAX = 62.5


def plan(enc, op=2, os_=None, clki=1):
    """Return dict of PLL dividers giving CLKOS == enc exactly, or raise."""
    for d_os in ([os_] if os_ else (4, 3, 5, 6, 2)):
        vco = enc * d_os
        clkfb = vco / (25.0 / clki * op)
        if abs(clkfb - round(clkfb)) < 1e-3 and 1 <= round(clkfb) <= 40 and FVCO[0] <= vco <= FVCO[1] and vco / op <= FOUT_MAX:
            clkfb = round(clkfb)
            os2 = next(n for n in range(1, 129) if vco / n <= BUS_MAX)
            return dict(clki=clki, clkfb=clkfb, op=op, os=d_os, os2=os2, os3=2, vco=vco, bus=vco / os2)
    raise SystemExit(f"no integer plan for ENC {enc} MHz")


def render(p):
    t = (ROOT / "fpga/hantek/diamond/aw2/aw2_top.v").read_text()
    t = t.replace(".CLKI_DIV(1), .CLKFB_DIV(10),", f".CLKI_DIV({p['clki']}), .CLKFB_DIV({p['clkfb']}),")
    t = t.replace(".CLKOP_DIV(2), .CLKOS_DIV(4), .CLKOS2_DIV(8), .CLKOS3_DIV(2),",
                  f".CLKOP_DIV({p['op']}), .CLKOS_DIV({p['os']}), .CLKOS2_DIV({p['os2']}), .CLKOS3_DIV({p['os3']}),")
    t = t.replace(".CLKOP_CPHASE(1), .CLKOS_CPHASE(3), .CLKOS2_CPHASE(7), .CLKOS3_CPHASE(1),",
                  f".CLKOP_CPHASE({p['op']-1}), .CLKOS_CPHASE({p['os']-1}), .CLKOS2_CPHASE({p['os2']-1}), .CLKOS3_CPHASE({p['os3']-1}),")
    f = lambda d: f"{p['vco']/d:.6f}"
    t = re.sub(r'FREQUENCY_PIN_CLKOP="[^"]*" FREQUENCY_PIN_CLKOS="[^"]*" FREQUENCY_PIN_CLKOS2="[^"]*" FREQUENCY_PIN_CLKOS3="[^"]*"',
               f'FREQUENCY_PIN_CLKOP="{f(p["op"])}" FREQUENCY_PIN_CLKOS="{f(p["os"])}" FREQUENCY_PIN_CLKOS2="{f(p["os2"])}" FREQUENCY_PIN_CLKOS3="{f(p["os3"])}"', t)
    t = t.replace('BUS_FROM_PLL ? "62.5" : "25"', f'BUS_FROM_PLL ? "{p["bus"]:.1f}" : "25"')
    return t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--enc", type=float)
    ap.add_argument("--op", type=int, default=2)
    ap.add_argument("--os", type=int)
    ap.add_argument("--clki", type=int, default=1)
    ap.add_argument("--tag", default="")
    ap.add_argument("--out")
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--par-cost")
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        for pid in [int(x) for x in r.stdout.split() if int(x) not in {os.getpid(), os.getppid()}]:
            os.kill(pid, signal.SIGTERM); print(f"killed PID {pid}")
        return 0
    p = plan(a.enc, a.op, a.os, a.clki)
    out = Path(a.out or ROOT / "tmp" / f"oc_enc{a.enc:g}{a.tag}")
    out.mkdir(parents=True, exist_ok=True)
    top = out / "aw2_top_oc.v"
    top.write_text(render(p))
    msg = f"ENC {a.enc:g}: {p} -> {top}"
    print(msg)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(msg + "\n")
    if a.build:
        env = dict(os.environ, AW2_TOP_V=str(top))
        cmd = [sys.executable, str(HERE / "run_aw2_diamond_build.py"), "--out", str(out), "--log", str(ROOT / "tmp/logs" / f"oc_build_{a.enc:g}{a.tag}.log")]
        if a.par_cost:
            cmd += ["--par-cost", a.par_cost]
        return subprocess.run(cmd, env=env).returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
