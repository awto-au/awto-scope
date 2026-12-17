#!/usr/bin/env python3
"""Place-and-route spi_slave on LCMXO2-1200HC and report Fmax per clock (awto-2000#322).

- Wrapper keeps only the 4 SPI pads + clk + 1 parity output; window port and registers are folded inside.
- Constraints: sck 48 MHz (MCU /2), clk 48 MHz (fabric clock floor from the read-latency budget).
- I/O unconstrained, so these are fabric timings, not a board fit (tSTCO is a pad figure, not covered).
Log: <repo>/tmp/logs/spi_slave_fit.log. `--kill` stops a running copy.
"""
import argparse
import os
from functools import reduce
from operator import xor
import re
import signal
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CAP = HERE.parent / "rtl" / "capture"
OUT = ROOT / "tmp" / "capture_synth"
LOG = ROOT / "tmp" / "logs" / "spi_slave_fit.log"
sys.path.insert(0, str(CAP))
sys.path.insert(0, str(HERE))
DEVICE = "LCMXO2-1200HC-4TG100C"
STALL_S, LIMIT_S = 60, 300   # nextpnr on this block places in seconds


def wrapper():
    from amaranth import Cat, Elaboratable, Module, Signal
    import spi_slave

    class Fit(Elaboratable):
        def __init__(self):
            self.sck, self.cs_n, self.mosi = Signal(), Signal(init=1), Signal()
            self.miso, self.miso_oe, self.par = Signal(), Signal(), Signal()

        def elaborate(self, platform):
            m = Module()
            t = m.submodules.t = spi_slave.SpiTop()
            m.d.comb += [t.sck.eq(self.sck), t.cs_n.eq(self.cs_n), t.mosi.eq(self.mosi),
                         self.miso.eq(t.miso), self.miso_oe.eq(t.miso_oe)]
            lfsr = Signal(32, init=1)
            m.d.sync += lfsr.eq(Cat(lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0], lfsr[:31]))
            m.d.sync += [t.ext_rd_ack.eq(t.ext_rd_req), t.ext_rd_data.eq(lfsr)]
            bits = [*t.regs.q.values(), t.ext_addr, t.ext_wdata, t.ext_wr_stb]
            m.d.sync += self.par.eq(reduce(xor, [b.xor() for b in bits]))
            return m

    return Fit()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        pids = [int(p) for p in r.stdout.split() if int(p) != os.getpid()]
        for pid in pids:
            os.kill(pid, signal.SIGTERM)
            print(f"killed PID {pid}")
        if not pids:
            print("no running instances found")
        return 0
    from amaranth.back import verilog
    OUT.mkdir(parents=True, exist_ok=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    f = wrapper()
    (OUT / "spi_fit.v").write_text(verilog.convert(f, name="spi_fit", ports=[f.sck, f.cs_n, f.mosi, f.miso, f.miso_oe, f.par]))
    import capture_synth as cs
    lines = []
    with LOG.open("w") as log:
        cs.run(["yosys", "-p", f"read_verilog {OUT / 'spi_fit.v'}; synth_lattice -family xo2 -top spi_fit -json {OUT / 'spi_fit.json'}"],
               log, OUT / "spi_fit.yosys.log")
        for seed in (1, 2, 3):
            try:
                buf = cs.run(["yowasp-nextpnr-machxo2", "--device", DEVICE, "--json", str(OUT / "spi_fit.json"),
                              "--freq", "48", "--timing-allow-fail", "--seed", str(seed)], log, OUT / f"spi_fit_pnr{seed}.log")
            except RuntimeError as exc:      # nextpnr 0.11 sometimes fails dedicated clock routing for a seed
                lines.append(f"seed {seed}: no route ({exc})")
                continue
            fm = re.findall(r"Max frequency for clock\s+'([^']+)': ([\d.]+) MHz", buf)
            lines.append(f"seed {seed}: " + ", ".join(
                f"{'clk' if n.startswith('clk') else 'sck'} {float(v):.1f} MHz" for n, v in fm[-2:]))
    print("\n".join(lines))
    with LOG.open("a") as log:
        log.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
