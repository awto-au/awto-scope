#!/usr/bin/env python3
"""Resource count per capture-pipeline block: Amaranth -> Verilog -> yosys synth_lattice -family xo2 (awto-2000#316).

Prints LUT4 / FF / CCU2 / LUT-RAM / EBR per block vs the LCMXO2-1200 budget (1,280 LUT4, 7 EBR).
Work files: <repo>/tmp/capture_synth/. Log: <repo>/tmp/logs/capture_synth.log. `--kill` stops a running copy.
"""
import argparse
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CAP = HERE.parent / "rtl" / "capture"
OUT = ROOT / "tmp" / "capture_synth"
LOG = ROOT / "tmp" / "logs" / "capture_synth.log"
STALL_S = 60          # yosys prints continuously; 60 s of silence = hung (host-tool stall rule)
LIMIT_S = 600         # backstop: a block synthesises in seconds
LUT_BUDGET = 1280
EBR_BUDGET = 7
# Blocks in the capture design: (row name, instances, what). Rice / bitpack are superseded (Dan 2026-12-17), not counted.
DESIGN = [
    ("decim", 2, "decimator per channel (#189)"),
    ("trigger", 1, "trigger engine (#323)"),
    ("dig_enc", 2, "digital-mode encoder per channel"),
    ("raw_pack", 2, "raw 9 -> 4 word packer per channel"),
    ("region", 2, "ring / segments / roll / header per channel"),
    ("write_arb", 1, "pool write arbiter, FIFO depth 1"),
    ("pool_mem", 1, "pool, 3584 x 18 b"),
    ("timebase", 1, "40-bit timebase"),
    ("freq_gate", 1, "shared frequency gate"),
    ("freq_cnt", 2, "reciprocal frequency counter per channel"),
]
PENDING = [("SPI slave + register map", "#322"), ("clock / interleave merge / front-end 595", "#324")]

sys.path.insert(0, str(CAP))


STUBS = """(* blackbox *) module ODDRXE(input D0, D1, SCLK, RST, output Q);
endmodule
(* blackbox *) module EHXPLLJ(input CLKI, CLKFB, PHASESEL1, PHASESEL0, PHASEDIR, PHASESTEP, LOADREG, STDBY,
  PLLWAKESYNC, RST, RESETM, RESETC, RESETD, ENCLKOP, ENCLKOS, ENCLKOS2, ENCLKOS3,
  output CLKOP, CLKOS, CLKOS2, CLKINTFB, LOCK);
  parameter CLKI_DIV = 1, CLKFB_DIV = 1, CLKOP_DIV = 1, CLKOS_DIV = 1, CLKOS2_DIV = 1, CLKOS3_DIV = 1;
  parameter CLKOP_ENABLE = "", CLKOS_ENABLE = "", CLKOS2_ENABLE = "", CLKOS3_ENABLE = "";
  parameter CLKOP_CPHASE = 0, CLKOS_CPHASE = 0, CLKOS2_CPHASE = 0, CLKOS3_CPHASE = 0;
  parameter CLKOP_FPHASE = 0, CLKOS_FPHASE = 0, CLKOS2_FPHASE = 0, CLKOS3_FPHASE = 0;
  parameter FEEDBK_PATH = "", STDBY_ENABLE = "", PLLRST_ENA = "", MRST_ENA = "", DPHASE_SOURCE = "";
  parameter PLL_LOCK_MODE = 0, INTFB_WAKE = "";
endmodule
"""


def _blocks_front():
    from amaranth.back import verilog
    import ilv_bal
    for tag, kw in (("", {}), ("_pp", dict(with_pp=True)), ("_pp_pair", dict(with_pp=True, with_pair=True))):
        b = ilv_bal.IlvBal(**kw)
        yield "ilv_bal" + tag, verilog.convert(b, name="ilv_bal" + tag, ports=[
            b.ilv, b.track, b.restart, b.one_shot, b.win_sel, b.mu, b.off_set, b.off_in, b.g_en, b.g_neg, b.g_s,
            b.a, b.b, b.stb, b.out_a, b.out_b, b.out_stb, b.pair_sum, b.pair_min, b.pair_max,
            b.skew_q2, b.mean_q2, b.bal_valid, b.pp_a, b.pp_b])
    import afe_ctl
    f = afe_ctl.AfeCtl()
    yield "afe_ctl", verilog.convert(f, name="afe_ctl", ports=[
        f.val1, f.wr1, f.val2, f.wr2, f.pulse, f.settle, f.half, f.raw_en, f.raw,
        f.ds, f.srclk, f.rclk1, f.rclk2, f.busy])
    import clkplan
    x = clkplan.CfgXfer(32)
    yield "cfg_xfer32", verilog.convert(x, name="cfg_xfer32", ports=[x.din, x.put, x.dout, x.dstb])
    x = clkplan.SnapXfer(32)
    yield "snap_xfer32", verilog.convert(x, name="snap_xfer32", ports=[x.snap_req, x.live, x.snap])
    x = clkplan.LockMon(546875)
    yield "lock_mon", verilog.convert(x, name="lock_mon", ports=[x.lock, x.ok, x.timeout, x.lost])
    x = clkplan.ClockPlan(hw=True)
    yield "clock_plan", verilog.convert(x, name="clock_plan", ports=[
        x.clk_in, x.en_a, x.en_b, x.phase_sel, x.phase_dir, x.phase_pulse, x.enca, x.encb, x.lock])


def _blocks_enc():
    from amaranth.back import verilog
    import decim
    import rice_enc
    d = decim.Decim()
    yield "decim", verilog.convert(d, name="decim", ports=[d.x, d.stb, d.mode, d.n_m1, d.shift, d.out, d.out_stb])
    for K in (64, 256):
        e = rice_enc.RiceEnc(K)
        yield f"rice_enc_k{K}", verilog.convert(e, name=f"rice_enc_k{K}", ports=[
            e.x, e.stb, e.force_raw, e.code, e.code_len, e.code_stb])
    import dig_enc
    g = dig_enc.DigEnc()
    yield "dig_enc", verilog.convert(g, name="dig_enc", ports=[
        g.x, g.stb, g.lo, g.hi, g.trig, g.flush, g.clr, g.word, g.word_stb, g.hit, g.trig_off, g.trig_at_start,
        g.partial])
    import trigger
    t = trigger.Trigger()
    yield "trigger", verilog.convert(t, name="trigger", ports=[
        t.xa, t.xb, t.stb, t.cnt_stb, t.phase, t.src, t.slope, t.level, t.lo, t.hi, t.pre, t.post,
        t.auto_en, t.auto_to, t.arm, t.force, t.stop, t.fire, t.cap_en, t.wr_en, t.flush, t.state,
        t.trig_valid, t.trig_real, t.trig_phase, t.done])
    c = trigger.CaptureDig()
    yield "capture_dig", verilog.convert(c, name="capture_dig", ports=[
        c.trig.xa, c.trig.xb, c.trig.stb, c.trig.phase, c.trig.src, c.trig.slope, c.trig.level, c.trig.lo, c.trig.hi,
        c.trig.pre, c.trig.post, c.trig.auto_en, c.trig.auto_to, c.trig.arm, c.trig.force, c.trig.stop,
        c.dig.lo, c.dig.hi, c.trig.cap_en, c.trig.wr_en, c.trig.state, c.trig.trig_valid, c.trig.trig_real,
        c.trig.trig_phase, c.trig.done, c.dig.word, c.dig.word_stb, c.dig.hit, c.dig.trig_off,
        c.dig.trig_at_start, c.dig.partial])


def _blocks_link():
    from amaranth.back import verilog
    import rice_enc
    import spi_slave
    t = spi_slave.SpiTop()
    spi_ports = [t.sck, t.cs_n, t.mosi, t.miso, t.miso_oe, t.ext_rd_req, t.ext_addr, t.ext_rd_ack,
                 t.ext_rd_data, t.ext_wr_stb, t.ext_wdata, *t.regs.q.values(), *t.regs.ro.values()]
    yield "spi_slave", verilog.convert(t, name="spi_slave", ports=spi_ports)
    k = spi_slave.SpiCore()
    yield "spi_core", verilog.convert(k, name="spi_core", ports=[
        k.sck, k.cs_n, k.mosi, k.miso, k.miso_oe, k.addr, k.dat, k.req_tog, k.wr_tog, k.crcerr_tog, k.late_tog,
        k.start_tog, k.done_tog, k.hold, k.hold_bad, k.ack_tog])
    p = rice_enc.BitPack()
    yield "bitpack", verilog.convert(p, name="bitpack", ports=[
        p.code, p.code_len, p.code_stb, p.flush, p.word, p.word_stb])
    import freqcnt
    import raw_pack
    import region
    r = raw_pack.RawPack()
    yield "raw_pack", verilog.convert(r, name="raw_pack", ports=ports_of(r))
    g = region.Region()
    yield "region", verilog.convert(g, name="region", ports=ports_of(g))
    for tag, kw in (("nocrc", dict(crc=False)), ("nocrc_noroll", dict(crc=False, roll=False))):
        v = region.Region(0, **kw)
        yield f"region_{tag}", verilog.convert(v, name=f"region_{tag}", ports=ports_of(v))
    a = region.WriteArb(2, 1)
    yield "write_arb", verilog.convert(a, name="write_arb", ports=ports_of(a))
    pm = region.PoolMem()
    yield "pool_mem", verilog.convert(pm, name="pool_mem", ports=ports_of(pm))
    t = freqcnt.Timebase()
    yield "timebase", verilog.convert(t, name="timebase", ports=[t.ts])
    f = freqcnt.FreqGate()
    yield "freq_gate", verilog.convert(f, name="freq_gate", ports=ports_of(f))
    c = freqcnt.FreqCnt()
    yield "freq_cnt", verilog.convert(c, name="freq_cnt", ports=ports_of(c))


def blocks():
    yield from _blocks_front()
    yield from _blocks_enc()
    yield from _blocks_link()


def ports_of(obj):
    """All Signal attributes (and lists of them) of a block, as Verilog ports."""
    from amaranth import Signal
    out = []
    for v in vars(obj).values():
        if isinstance(v, Signal):
            out.append(v)
        elif isinstance(v, list) and v and all(isinstance(e, Signal) for e in v):
            out += v
    return out


FM = {}


def fmax_blocks():
    """Single-clock blocks wrapped for P&R: inputs from one shift register, outputs XOR-reduced to one pin."""
    from amaranth import Cat, Elaboratable, Module, Signal
    from amaranth.back import verilog

    class Wrap(Elaboratable):
        def __init__(self, dut, ins, outs):
            self.dut, self.ins, self.outs = dut, ins, outs
            self.sin = Signal(); self.sout = Signal()

        def elaborate(self, platform):
            m = Module()
            m.submodules.dut = self.dut
            n = sum(len(x) for x in self.ins)
            sr = Signal(n)
            m.d.sync += sr.eq(Cat(self.sin, sr[:-1]))
            o = 0
            for x in self.ins:
                m.d.comb += x.eq(sr[o:o + len(x)])
                o += len(x)
            bits = [b for x in self.outs for b in [x[i] for i in range(len(x))]]
            lvl = bits
            while len(lvl) > 1:                                   # registered XOR tree, 4 per LUT
                nxt = []
                for k in range(0, len(lvl), 4):
                    r = Signal()
                    t = lvl[k]
                    for b in lvl[k + 1:k + 4]:
                        t = t ^ b
                    m.d.sync += r.eq(t)
                    nxt.append(r)
                lvl = nxt
            m.d.comb += self.sout.eq(lvl[0])
            return m

    import afe_ctl
    import decim
    import dig_enc
    import ilv_bal
    for tag, kw in (("", {}), ("_pp", dict(with_pp=True)), ("_pp_pair", dict(with_pp=True, with_pair=True))):
        b = ilv_bal.IlvBal(**kw)
        ins = [b.ilv, b.track, b.restart, b.one_shot, b.win_sel, b.mu, b.off_set, b.off_in, b.g_en, b.g_neg, b.g_s, b.a, b.b, b.stb]
        outs = [b.out_a, b.out_b, b.out_stb, b.pair_sum, b.pair_min, b.pair_max, b.skew_q2, b.mean_q2, b.bal_valid, b.pp_a, b.pp_b]
        w = Wrap(b, ins, outs)
        yield "ilv_bal" + tag, verilog.convert(w, name="ilv_bal" + tag + "_fm", ports=[w.sin, w.sout])
    f = afe_ctl.AfeCtl()
    w = Wrap(f, [f.val1, f.wr1, f.val2, f.wr2, f.pulse, f.settle, f.half, f.raw_en, f.raw],
             [f.ds, f.srclk, f.rclk1, f.rclk2, f.busy])
    yield "afe_ctl", verilog.convert(w, name="afe_ctl_fm", ports=[w.sin, w.sout])
    d = decim.Decim()
    w = Wrap(d, [d.x, d.stb, d.mode, d.n_m1, d.shift], [d.out, d.out_stb])
    yield "decim", verilog.convert(w, name="decim_fm", ports=[w.sin, w.sout])
    g = dig_enc.DigEnc()
    w = Wrap(g, [g.x, g.stb, g.lo, g.hi], [g.word, g.word_stb])
    yield "dig_enc", verilog.convert(w, name="dig_enc_fm", ports=[w.sin, w.sout])


def run(cmd, log, out_file):
    """Run with output to out_file; stall timeout = file not growing for STALL_S."""
    t0 = time.monotonic()
    with out_file.open("w") as fh:
        proc = subprocess.Popen(cmd, stdout=fh, stderr=subprocess.STDOUT)
        last, size = time.monotonic(), 0
        while proc.poll() is None:
            time.sleep(0.5)
            now = out_file.stat().st_size
            if now != size:
                size, last = now, time.monotonic()
            elif time.monotonic() - last > STALL_S or time.monotonic() - t0 > LIMIT_S:
                proc.kill()
                tail = out_file.read_text().strip().splitlines()[-1:] or ["<no output>"]
                raise RuntimeError(f"{cmd[0]} hung: silent {time.monotonic() - last:.0f} s, "
                                   f"elapsed {time.monotonic() - t0:.0f} s, last line: {tail[0]}, "
                                   f"loadavg {os.getloadavg()}")
    buf = out_file.read_text()
    log.write(buf)
    if proc.returncode:
        raise RuntimeError(f"{cmd[0]} exit {proc.returncode}: see {out_file}")
    return buf


DEVICE = "LCMXO2-1200HC-4TG100C"


def nextpnr_cmd():
    import shutil
    for exe in ("nextpnr-machxo2", "yowasp-nextpnr-machxo2"):
        if shutil.which(exe):
            return exe
    raise RuntimeError("no nextpnr-machxo2 (pip install yowasp-nextpnr-machxo2)")


def cells(stat):
    """Cell counts from the last yosys `stat` block."""
    sec = stat[stat.rfind("Number of cells"):] if "Number of cells" in stat else stat[stat.rfind("cells"):]
    out = {}
    for ln in sec.splitlines()[1:60]:
        m = re.match(r"\s+(\d+)\s+(\S+)\s*$", ln) or re.match(r"\s+(\S+)\s+(\d+)\s*$", ln)
        if not m:
            continue
        a, b = m.groups()
        n, name = (int(a), b) if a.isdigit() else (int(b), a)
        out[name] = n
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kill", action="store_true")
    ap.add_argument("--fmax", action="store_true", help="also place and route single-clock blocks at 125 MHz (nextpnr, seed 1)")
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
    OUT.mkdir(parents=True, exist_ok=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    with LOG.open("w") as log:
        if a.fmax:
            for name, v in fmax_blocks():
                src = OUT / f"{name}_fm.v"
                src.write_text(v)
                js = OUT / f"{name}_fm.json"
                run(["yosys", "-p", f"read_verilog {src}; synth_lattice -family xo2 -top {name}_fm -json {js}"],
                    log, OUT / f"{name}_fm.yosys.log")
                for seed in (1, 2, 3, 4, 5):       # nextpnr-machxo2 0.11.1 can fail dedicated clock routing on a seed
                    try:
                        npr = run([nextpnr_cmd(), "--device", DEVICE, "--json", str(js), "--freq", "125",
                                   "--timing-allow-fail", "--seed", str(seed)], log, OUT / f"{name}_fm.nextpnr.log")
                        break
                    except RuntimeError as e:
                        log.write(f"{name} seed {seed}: {e}\n")
                else:
                    raise RuntimeError(f"{name}: no nextpnr seed routed")
                mm = re.findall(r"Max frequency for clock\s+'?[^':]+'?: ([\d.]+) MHz", npr)
                FM[name] = f"{mm[-1]} (seed {seed})" if mm else "n/a"
        for name, v in blocks():
            src = OUT / f"{name}.v"
            src.write_text(v)
            for tag, extra in (("", []), ("-nobram", ["-nobram"])):
                if tag and "rice_enc" not in name:
                    continue
                stub = OUT / "stubs.v"
                stub.write_text(STUBS)
                stat = run(["yosys", "-p", f"read_verilog {stub}; read_verilog {src}; synth_lattice -family xo2 -top {name} "
                            + " ".join(extra)], log, OUT / f"{name}{tag}.yosys.log")
                c = cells(stat)
                lutram = sum(n for k, n in c.items() if "PR16X4" in k)
                ebr = sum(n for k, n in c.items() if re.search(r"(DP8K|PDPW8K|SP8K)", k))
                ff = sum(n for k, n in c.items() if re.match(r"(FD1|TRELLIS_FF|FACADE_FF)", k))
                rows.append((name + tag, c.get("LUT4", 0), ff, c.get("CCU2C", 0) + c.get("CCU2D", 0), lutram, ebr, FM.get(name + tag, "")))
    lines = ["| block | LUT4 | FF | CCU2 | LUT-RAM (16x4) | EBR | Fmax MHz (P&R, I/O unconstrained) |", "|---|---|---|---|---|---|---|"]
    lines += [f"| {r[0]} | {r[1]} | {r[2]} | {r[3]} | {r[4]} | {r[5]} | {r[6]} |" for r in rows]
    lines.append(f"(budget LCMXO2-1200: {LUT_BUDGET} LUT4, 7 EBR; CCU2 = 2 LUT4 each)")
    by = {r[0]: r for r in rows}
    lines += ["", "Whole design, blocks that exist (LUT4 eq = LUT4 + 2 x CCU2; slices >= max(LUT4 eq, FF) / 2, 640 available):", "",
              "| block | n | LUT4 eq each | FF each | EBR each | LUT4 eq total | FF total | what |", "|---|---|---|---|---|---|---|---|"]
    tl = tf = te = 0
    for name, n, what in DESIGN:
        r = by[name]
        eq = r[1] + 2 * r[3] + 4 * r[4]       # a 16x4 LUT-RAM (DPR16X4) uses 4 LUT4 of the slice it sits in
        lines.append(f"| {name} | {n} | {eq} | {r[2]} | {r[5]} | {eq * n} | {r[2] * n} | {what} |")
        tl, tf, te = tl + eq * n, tf + r[2] * n, te + r[5] * n
    lines.append(f"| **total (existing blocks)** | | | | | **{tl}** | **{tf}** | EBR {te} of {EBR_BUDGET}; "
                 f"LUT4 {tl} of {LUT_BUDGET} ({100 * tl / LUT_BUDGET:.0f} %), left {LUT_BUDGET - tl} |")
    lines.append("")
    lines.append("Not built yet (no counts): " + "; ".join(f"{n} ({i})" for n, i in PENDING))
    print("\n".join(lines))
    with LOG.open("a") as log:
        log.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
