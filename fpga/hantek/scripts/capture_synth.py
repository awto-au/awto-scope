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

sys.path.insert(0, str(CAP))


def blocks():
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
    yield "dig_enc", verilog.convert(g, name="dig_enc", ports=[g.x, g.stb, g.lo, g.hi, g.word, g.word_stb])
    p = rice_enc.BitPack()
    yield "bitpack", verilog.convert(p, name="bitpack", ports=[
        p.code, p.code_len, p.code_stb, p.flush, p.word, p.word_stb])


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
        for name, v in blocks():
            src = OUT / f"{name}.v"
            src.write_text(v)
            for tag, extra in (("", []), ("-nobram", ["-nobram"])):
                if tag and "rice_enc" not in name:
                    continue
                stat = run(["yosys", "-p", f"read_verilog {src}; synth_lattice -family xo2 -top {name} "
                            + " ".join(extra)], log, OUT / f"{name}{tag}.yosys.log")
                c = cells(stat)
                lutram = sum(n for k, n in c.items() if "PR16X4" in k)
                ebr = sum(n for k, n in c.items() if re.search(r"(DP8K|PDPW8K|SP8K)", k))
                ff = sum(n for k, n in c.items() if re.match(r"(FD1|TRELLIS_FF|FACADE_FF)", k))
                rows.append((name + tag, c.get("LUT4", 0), ff, c.get("CCU2C", 0) + c.get("CCU2D", 0), lutram, ebr))
    lines = ["| block | LUT4 | FF | CCU2 | LUT-RAM (16x4) | EBR |", "|---|---|---|---|---|---|"]
    lines += [f"| {r[0]} | {r[1]} | {r[2]} | {r[3]} | {r[4]} | {r[5]} |" for r in rows]
    lines.append(f"(budget LCMXO2-1200: {LUT_BUDGET} LUT4, 7 EBR; CCU2 = 2 LUT4 each)")
    print("\n".join(lines))
    with LOG.open("a") as log:
        log.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
