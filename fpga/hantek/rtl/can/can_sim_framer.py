#!/usr/bin/env python3
"""CanFramer sims against can_model: all four bit rates, 11/29-bit IDs, stuffing stress, RTR, DLC 0..15, oscillator offset,
minimum intermission, error injection (CRC, stuff, form, no ACK, FD), overflow counting. The stored destuffed bits are
parsed with can_model.parse_bits (the C parser, code/lib/src/can_parse.c, is checked against the same vectors).
  python3 can_sim_framer.py [--quick]      Log: <repo>/tmp/logs/can_sim_framer.log
"""
import argparse
import sys
from pathlib import Path

from amaranth import Elaboratable, Module, ClockDomain
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import can_model as M  # noqa: E402
from can_framer import CanFramer  # noqa: E402

LOG = Path(__file__).resolve().parents[4] / "tmp" / "logs" / "can_sim_framer.log"
results = []


class Wrap(Elaboratable):
    def __init__(self):
        self.dut = CanFramer()

    def elaborate(self, platform):
        m = Module()
        m.domains.bus = ClockDomain("bus")
        m.submodules.d = self.dut
        return m


def units_from(frames, ppm=0):
    """frames: list of (bits, rate_idx, idle_bits). Per-8ns-unit levels (1 = recessive)."""
    lv, frac = [], 0.0
    for bits, ri, idle in frames:
        p = M.PERIOD_UNITS[ri] * (1 + ppm * 1e-6)
        for b in [1] * idle + list(bits):
            frac += p
            n = int(frac)
            frac -= n
            lv += [b] * n
    return lv + [1] * 4000


def run(frames, rate=0, ppm=0, slot_free=lambda: 1, tail=3000):
    w = Wrap(); d = w.dut
    lv = units_from(frames, ppm)
    recs, mem, probes = [], {}, {}

    async def tb(ctx):
        ctx.set(d.rate, rate); ctx.set(d.slot_free, 1); ctx.set(d.ts_now, 0)
        for i in range(0, len(lv) + tail, 2):
            ctx.set(d.dom, 1 - lv[i] if i < len(lv) else 0)
            ctx.set(d.slot_free, slot_free())
            await ctx.tick("bus")
            if ctx.get(d.wen):
                mem[ctx.get(d.waddr)] = ctx.get(d.wdata)
            if ctx.get(d.commit):
                recs.append([mem.get(k, 0) for k in range(M.REC_WORDS)])
                mem.clear()
        probes.update(n_drop=ctx.get(d.n_drop))

    s = Simulator(w)
    s.add_clock(16e-9, domain="bus")
    s.add_testbench(tb)
    s.run()
    return recs, probes


def report(name, ok, info=""):
    line = f"{'PASS' if ok else 'FAIL'}  {name} {info}"
    print(line, flush=True)
    results.append((ok, line))
    return ok


def fields(p):
    return (p["ext"], p["rtr"], p["id"], p["dlc"], p["data"])


def exp_fields(f):
    n = 0 if f.get("rtr") else min(f.get("dlc", len(f.get("data", b""))) if f.get("dlc") is not None else len(f["data"]), 8)
    dlc = f["dlc"] if f.get("dlc") is not None else len(f["data"])
    return (int(f.get("ext", False)), int(f.get("rtr", False)), f["ident"], dlc, bytes(f["data"][:n]) if not f.get("rtr") else b"")


def decode(recs):
    out = []
    for r in recs:
        bits, info = M.unpack_record(r)
        assert info["valid"], "record header without the valid bit"
        out.append((M.parse_bits(bits, info["viol_dom"]), info))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true")
    a = ap.parse_args()
    ok = True
    frames_ = [
        dict(ident=0x123, data=bytes([1, 2, 3, 4, 5, 6, 7, 8])),
        dict(ident=0x000, data=bytes([0] * 8)),
        dict(ident=0x7FF, data=bytes([0xFF] * 8)),
        dict(ident=0x555, data=b""),
        dict(ident=0x2AA, data=bytes([0xAA, 0x55])),
        dict(ident=0x1ABCDE01, data=bytes([0xDE, 0xAD, 0xBE, 0xEF]), ext=True),
        dict(ident=0x1FFFFFFF, data=bytes([0xFF] * 8), ext=True),
        dict(ident=0x00000000, data=bytes([0] * 8), ext=True),
        dict(ident=0x321, data=b"", rtr=True, dlc=4),
        dict(ident=0x0ABCDEF0, data=b"", rtr=True, dlc=0, ext=True),
        dict(ident=0x100, data=bytes(range(8)), dlc=12),
    ]
    rates = (0, 1, 2, 3) if not a.quick else (0, 3)
    for ri in rates:
        recs, pr = run([(M.frame_bits(**f), ri, 12) for f in frames_], rate=ri)
        dec = decode(recs)
        good = len(dec) == len(frames_) and all(p["ok"] and fields(p) == exp_fields(f) and i["rate"] == ri for (p, i), f in zip(dec, frames_))
        bad = [k for k, ((p, i), f) in enumerate(zip(dec, frames_)) if not (p["ok"] and fields(p) == exp_fields(f))]
        ok &= report(f"{M.RATES[ri] // 1000} kbit/s: {len(frames_)} frames (std/ext, stuffing stress, RTR, DLC>8)", good, f"got {len(dec)} bad {bad}")
        if not good and bad and len(dec) > bad[0]:
            print("   first bad", dec[bad[0]][0], exp_fields(frames_[bad[0]]))
    # minimum intermission: 3 bits between EOF and the next SOF
    ri = 1
    recs, pr = run([(M.frame_bits(**f), ri, 12 if k == 0 else 3) for k, f in enumerate(frames_[:6])], rate=ri)
    dec = decode(recs)
    ok &= report("back-to-back frames, intermission 3 bits", len(dec) == 6 and all(p["ok"] and fields(p) == exp_fields(f) for (p, i), f in zip(dec, frames_[:6])), f"got {len(dec)}")
    for ppm in (4500, -4500):
        recs, pr = run([(M.frame_bits(**f), 1, 12) for f in frames_[:3] + frames_[5:7]], rate=1, ppm=ppm)
        dec = decode(recs); fs = frames_[:3] + frames_[5:7]
        ok &= report(f"oscillator offset {ppm / 1e4:+.2f} % (limit 0.485 %)", len(dec) == 5 and all(p["ok"] and fields(p) == exp_fields(f) for (p, i), f in zip(dec, fs)), f"got {len(dec)}/5")
    base = dict(ident=0x3A5, data=bytes([0x11, 0x22, 0x33]))
    cases = [("bad CRC", dict(bad_crc=True), "crc_err", 0), ("no ACK", dict(ack=False), "ack_err", 0),
             ("CRC delimiter dominant", dict(form_err="crcd"), "form_err", 0), ("ACK delimiter dominant", dict(form_err="ackd"), "form_err", 0),
             ("EOF bit 3 dominant", dict(form_err="eof3"), "form_err", 0)]
    for name, fk, key, _ in cases:
        recs, pr = run([(M.frame_bits(**base), 1, 12), (M.frame_bits(**base, **fk), 1, 12), (M.frame_bits(**base), 1, 12)], rate=1)
        dec = decode(recs)
        p1 = dec[1][0] if len(dec) > 1 else {}
        good = len(dec) == 3 and dec[0][0]["ok"] and dec[2][0]["ok"] and p1.get(key) == 1 and fields(p1) == exp_fields(base)
        ok &= report(f"error injection: {name}", good, f"records {len(dec)} flag {key}={p1.get(key)} ok={p1.get('ok')}")
    sb = dict(ident=0x000, data=bytes([0, 0, 0]))
    recs, pr = run([(M.frame_bits(**sb), 1, 12), (M.frame_bits(**sb, stuff_err_at=1), 1, 12), (M.frame_bits(**sb), 1, 12)], rate=1)
    dec = decode(recs)
    ok &= report("error injection: stuff violation", len(dec) == 3 and dec[0][0]["ok"] and not dec[1][0]["ok"] and dec[2][0]["ok"], f"records {len(dec)} flags {[p['ok'] for p, i in dec]}")
    recs, pr = run([(M.frame_bits(ident=0x3A5, data=bytes([1]), fd=True), 1, 12), (M.frame_bits(**base), 1, 12)], rate=1)
    dec = decode(recs)
    ok &= report("CAN FD frame: FDF seen, next classic frame decodes", len(dec) == 2 and dec[0][0]["fd"] == 1 and dec[1][0]["ok"], f"records {len(dec)}")
    f = dict(ident=0x10, data=bytes([1]))
    recs, pr = run([(M.frame_bits(**f), 1, 12) for _ in range(6)], rate=1, slot_free=lambda: 0)
    ok &= report("FIFO full: every frame counted as dropped, none stored", pr["n_drop"] == 6 and len(recs) == 0, f"drop {pr['n_drop']} stored {len(recs)}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(l for _, l in results) + "\n")
    print("OVERALL:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
