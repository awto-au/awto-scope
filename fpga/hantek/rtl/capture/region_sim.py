#!/usr/bin/env python3
"""Self-check of region.py: raw segments, roll, digital trigger position, arbiter depth. Log: tmp/logs/capture_region.log"""
import random
import sys
from pathlib import Path

from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import meta  # noqa: E402
import raw_pack  # noqa: E402
from region import DONE, HDR, POOL_WORDS, Top  # noqa: E402
from region_ref import dig_trigger_pos, raw_trigger_pos, ring_words  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_region.log"

def read_mem(ctx, top, lo, hi):
    return {a: ctx.get(top.mem.data[a]) for a in range(lo, hi)}


def cfg_region(ctx, r, base, dlen, nseg, roll=0, enc=0, rate_sel=3, n_m1=0, dmode=0, shift=0, il=0):
    ctx.set(r.base, base)
    ctx.set(r.dlen, dlen)
    ctx.set(r.stride, dlen + HDR)
    ctx.set(r.nseg_m1, nseg - 1)
    ctx.set(r.roll, roll)
    ctx.set(r.enc, enc)
    ctx.set(r.rate_sel, rate_sel)
    ctx.set(r.n_m1, n_m1)
    ctx.set(r.dmode, dmode)
    ctx.set(r.shift, shift)
    ctx.set(r.il, il)


def run_sim(top, tb):
    sim = Simulator(top)
    sim.add_clock(1e-8)
    sim.add_testbench(tb)
    sim.run()


def words_in(nb):
    return 4 * (nb // 9) + (0 if nb % 9 < 3 else 1 if nb % 9 < 5 else 2 if nb % 9 < 7 else 3)


def _raw_tb(top, n, nseg, nsamp_slot, pre, post, gap, bases, dlen, streams, out):
    async def tb(ctx):
        for c in range(n):
            cfg_region(ctx, top.reg[c], bases[c], dlen, nseg, enc=0, rate_sel=c + 2, n_m1=7 + c, dmode=1, shift=3)
        for c in range(n):
            ctx.set(top.reg[c].arm, 1)
        await ctx.tick()
        for c in range(n):
            ctx.set(top.reg[c].arm, 0)
        trig_ts = [[] for _ in range(n)]
        g = random.Random(2)
        for i in range(nseg * nsamp_slot):
            slot_i = i % nsamp_slot
            for c in range(n):
                ctx.set(top.x[c], streams[c][i])
                ctx.set(top.stb[c], 1)
                ctx.set(top.reg[c].trig, int(slot_i == pre))
                ctx.set(top.reg[c].post_done, int(slot_i == pre + post))
                if slot_i == pre:
                    assert ctx.get(top.reg[c].trig_en), f"trig_en low ch{c} slot {i // nsamp_slot}"
                    trig_ts[c].append(ctx.get(top.tb.ts))
            await ctx.tick()
            for c in range(n):
                ctx.set(top.stb[c], 0)
                ctx.set(top.reg[c].trig, 0)
                ctx.set(top.reg[c].post_done, 0)
            for _ in range(g.randint(0, 2) if gap else 0):
                await ctx.tick()
        for _ in range(60):
            await ctx.tick()
        out["mem"] = read_mem(ctx, top, 0, POOL_WORDS)
        out["ts"] = trig_ts
        out["status"] = [(ctx.get(top.reg[c].state), ctx.get(top.reg[c].adrop), ctx.get(top.reg[c].lost),
                          ctx.get(top.reg[c].hdr_busy)) for c in range(n)]
    return tb


def _check_raw_slot(mem, ts, c, s, sb, dlen, nseg, xs, pre):
    errs = []
    ds = sb + HDR
    hw = [mem[sb + k] for k in range(HDR)]
    if not meta.check_header(hw):
        errs.append(f"ch{c} seg{s} header CRC")
        return errs
    h = meta.parse_header(hw)
    tw = words_in(len(xs))
    nb = pre
    want_twp = ds + words_in(nb) % dlen
    exp = dict(fmt=1, ch=c, enc=0, dmode=1, il=0, roll=0, tv=1, real=1, partial=0, trig_phase=0, wrapped=int(tw >= dlen), overrun=0, adrop=0,
               lost=0, rate_sel=c + 2, n_m1=7 + c, shift=3, seg_idx=s, nseg_m1=nseg - 1, trig_wp=want_twp,
               trig_off=nb % 9, end_wp=ds + tw % dlen, ts=ts)
    for k, v in exp.items():
        if h[k] != v:
            errs.append(f"ch{c} seg{s} {k}: got {h[k]} want {v}")
    ws = ring_words(mem, h, ds, dlen)
    dec = raw_pack.unpack(ws)
    want = raw_pack.unpack(raw_pack.pack(xs)[-len(ws):]) if ws else []
    if dec != want:
        errs.append(f"ch{c} seg{s} decoded samples differ")
    tp = raw_trigger_pos(h, ds, dlen, len(ws))
    if tp is not None:
        full = len(ws) // 4 * 9
        tsamp = pre - (len(xs) // 9 * 9 - full)       # trigger index within the decoded stream
        if tp != tsamp or dec[tp] != xs[pre]:
            errs.append(f"ch{c} seg{s} trigger pos {tp} want {tsamp}")
    elif pre >= len(xs) // 9 * 9 - (dlen // 4 * 9):
        errs.append(f"ch{c} seg{s} trigger pos missing")
    return errs


def test_raw_segments(rng, nseg, dlen, nsamp_slot, pre, post, gap, two_ch):
    """Raw capture, nseg segments; model of memory image + decoded samples vs HDL; optional second channel."""
    kinds = ("raw", "raw") if two_ch else ("raw",)
    top = Top(kinds)
    n = len(kinds)
    nsamp_slot = pre + post + 1          # a slot ends at post_done; the next one starts with the next sample
    bases = [8, 8 + nseg * (dlen + HDR) + 20][:n]
    streams = [[rng.randrange(256) for _ in range(nseg * nsamp_slot)] for _ in range(n)]
    out = {}
    run_sim(top, _raw_tb(top, n, nseg, nsamp_slot, pre, post, gap, bases, dlen, streams, out))
    mem, errs = out["mem"], []
    for c in range(n):
        if out["status"][c] != (DONE, 0, 0, 0):
            errs.append(f"ch{c} status {out['status'][c]}")
        for s in range(nseg):
            xs = streams[c][s * nsamp_slot:s * nsamp_slot + pre + post + 1]
            errs += _check_raw_slot(mem, out["ts"][c][s], c, s, bases[c] + s * (dlen + HDR), dlen, nseg, xs, pre)
    return errs


def test_roll(rng, slow):
    top = Top(("raw",))
    dlen, base = 64, 16
    total = 9 * 100
    xs = [rng.randrange(256) for _ in range(total)]
    allw = raw_pack.pack(xs)
    out = {"got": [], "log": []}

    async def tb(ctx):
        r = top.reg[0]
        cfg_region(ctx, r, base, dlen, 1, roll=1)
        ctx.set(r.arm, 1)
        await ctx.tick()
        ctx.set(r.arm, 0)
        acked = 0
        every = 150 if slow else 25
        for i, v in enumerate(xs):
            ctx.set(top.x[0], v)
            ctx.set(top.stb[0], 1)
            await ctx.tick()
            ctx.set(top.stb[0], 0)
            ctx.set(r.rd_ack, 0)
            if i % every == every - 1:
                wp, fill, lost = ctx.get(r.wp), ctx.get(r.fill), ctx.get(r.lost)
                n = max(0, fill - 3)       # newest words may still be in the arbiter FIFO
                ds = base + HDR
                rp = (wp - ds - fill) % dlen
                g0 = acked + lost
                for k in range(n):
                    ctx.set(top.rd_addr, ds + (rp + k) % dlen)
                    await ctx.tick()
                    await ctx.tick()
                    out["got"].append((g0 + k, ctx.get(top.rd_data)))
                if n:
                    ctx.set(r.rd_ack, 1)
                    ctx.set(r.rd_n, n)
                    await ctx.tick()
                    ctx.set(r.rd_ack, 0)
                    acked += n
        for _ in range(10):
            await ctx.tick()
        out["ovr"], out["lost"] = ctx.get(r.overrun), ctx.get(r.lost)
        out["fill"] = ctx.get(r.fill)
        ctx.set(r.stop, 1)
        await ctx.tick()
        ctx.set(r.stop, 0)
        for _ in range(40):
            await ctx.tick()
        out["state"] = ctx.get(r.state)
        out["hdr"] = [ctx.get(top.mem.data[base + k]) for k in range(HDR)]

    run_sim(top, tb)
    errs = []
    bad = [(g, w) for g, w in out["got"] if g >= len(allw) or allw[g] != w]
    if bad:
        errs.append(f"roll: {len(bad)} words differ from the written stream, first {bad[0]}")
    if not slow and (out["ovr"] or out["lost"]):
        errs.append(f"roll fast CPU: overrun={out['ovr']} lost={out['lost']}")
    if slow and not (out["ovr"] and out["lost"]):
        errs.append("roll slow CPU: overrun not flagged")
    if out["state"] != DONE or not meta.check_header(out["hdr"]):
        errs.append("roll stop: no DONE / bad header")
    else:
        h = meta.parse_header(out["hdr"])
        if h["tv"] or not h["roll"] or h["overrun"] != out["ovr"] or h["lost"] != out["lost"]:
            errs.append(f"roll header flags {h}")
    return errs, len(out["got"]), out["lost"]


def test_digital(rng, kind):
    import dig_enc
    top = Top(("dig",))
    base, dlen = 8, 256
    bit = 25 if kind == "can25" else 7

    def nrz(n):
        lv = []
        while len(lv) < n:
            lv += [rng.choice((80, 176))] * bit
        return [min(255, max(0, round(v + rng.gauss(0, 0.7)))) for v in lv[:n]]
    pre, post = 700 + rng.randrange(20), 400
    xs = nrz(pre + post + 1)
    model = dig_enc.encode(xs, 120, 136, trig_at=pre, flush=True)
    ref = [w for w, *_ in model.words]
    out = {}

    async def tb(ctx):
        r = top.reg[0]
        cfg_region(ctx, r, base, dlen, 1, enc=1)
        ctx.set(top.lo, 120)
        ctx.set(top.hi, 136)
        ctx.set(r.arm, 1)
        await ctx.tick()
        ctx.set(r.arm, 0)
        for i, v in enumerate(xs):
            ctx.set(top.x[0], v)
            ctx.set(top.stb[0], 1)
            ctx.set(r.trig, int(i == pre))
            await ctx.tick()
            ctx.set(top.stb[0], 0)
            ctx.set(r.trig, 0)
            for _ in range(rng.randint(0, 2)):
                await ctx.tick()
        ctx.set(top.flush[0], 1)       # engine FLUSH, then DONE two clocks later
        await ctx.tick()
        ctx.set(top.flush[0], 0)
        await ctx.tick()
        ctx.set(r.post_done, 1)
        await ctx.tick()
        ctx.set(r.post_done, 0)
        for _ in range(60):
            await ctx.tick()
        out["mem"] = read_mem(ctx, top, 0, base + HDR + dlen)

    run_sim(top, tb)
    errs = []
    mem = out["mem"]
    hw = [mem[base + k] for k in range(HDR)]
    if not meta.check_header(hw):
        return ["digital header CRC"], 0
    h = meta.parse_header(hw)
    ds = base + HDR
    stored = [mem[ds + i] for i in range(h["end_wp"] - ds)]
    if model.partial and stored and ref:        # bits outside the valid samples of a partial LIT are undefined
        mk = dig_enc.lit_mask(model.partial)
        stored[-1] &= mk
        ref[-1] &= mk
    if stored != ref:
        errs.append(f"digital stored words differ from the model ({len(stored)} vs {len(ref)})")
    if h["partial"] != model.partial:
        errs.append(f"partial {h['partial']} want {model.partial}")
    tp = dig_trigger_pos(h, stored, ds)
    if tp != pre:
        errs.append(f"digital trigger bit index {tp} want {pre} (off {h['trig_off']} wp {h['trig_wp'] - ds})")
    if not h["tv"]:
        errs.append("tv not set")
    return errs, len(stored)


def arb_depth_check():
    """Both channels raw at full rate, segmented, channel B delayed 0..8 samples: dropped words per FIFO depth,
    and clocks the header of channel A stays busy."""
    res = {}
    for depth in (1, 2):
        out = {"adrop": 0, "lost": 0, "hdr": 0}
        for off in range(9):
            top = Top(("raw", "raw"), depth=depth)

            async def tb(ctx):
                for c in range(2):
                    cfg_region(ctx, top.reg[c], 8 + c * 1200, 400, 2)
                    ctx.set(top.reg[c].arm, 1)
                await ctx.tick()
                for c in range(2):
                    ctx.set(top.reg[c].arm, 0)
                busy = 0
                for i in range(9 * 120):
                    for c in range(2):
                        j = i - (off if c else 0)
                        ctx.set(top.x[c], j & 255)
                        ctx.set(top.stb[c], int(j >= 0))
                        ctx.set(top.reg[c].trig, int(j >= 0 and j % (9 * 60) == 300))
                        ctx.set(top.reg[c].post_done, int(j >= 0 and j % (9 * 60) == 500))
                    await ctx.tick()
                    busy += ctx.get(top.reg[0].hdr_busy)
                out["adrop"] += sum(ctx.get(top.reg[c].adrop) for c in range(2))
                out["lost"] += sum(ctx.get(top.reg[c].lost) for c in range(2))
                out["hdr"] = max(out["hdr"], busy // 2)

            run_sim(top, tb)
        res[depth] = out
    return res


def dig2_check(rng):
    """Two digital channels, worst-case word patterns, offsets 0..16 between them: stored words match the model."""
    import dig_enc
    errs = []
    for off in range(0, 17, 4):
        for name, f in (("toggle", lambda i: 80 if i % 2 else 176), ("random", lambda i: rng.choice((80, 176)))):
            top = Top(("dig", "dig"), depth=1)
            n = 600
            xs = [[f(i) for i in range(n)] for _ in range(2)]
            out = {}

            async def tb(ctx):
                ctx.set(top.lo, 120)
                ctx.set(top.hi, 136)
                for c in range(2):
                    cfg_region(ctx, top.reg[c], 8 + c * 700, 600, 1, enc=1)
                    ctx.set(top.reg[c].arm, 1)
                await ctx.tick()
                for c in range(2):
                    ctx.set(top.reg[c].arm, 0)
                for i in range(n + off):
                    for c in range(2):
                        j = i - (off if c else 0)
                        ctx.set(top.x[c], xs[c][j] if 0 <= j < n else 128)
                        ctx.set(top.stb[c], int(0 <= j < n))
                    await ctx.tick()
                for _ in range(10):
                    await ctx.tick()
                out["adrop"] = [ctx.get(top.reg[c].adrop) for c in range(2)]
                out["wp"] = [ctx.get(top.reg[c].wp) for c in range(2)]
                out["mem"] = read_mem(ctx, top, 0, 1400)

            run_sim(top, tb)
            for c in range(2):
                ref = [w for w, *_ in dig_enc.encode(xs[c], 120, 136, flush=False).words]
                ds = 8 + c * 700 + HDR
                got = [out["mem"][ds + i] for i in range(out["wp"][c] - ds)]
                if out["adrop"][c] or got != ref:
                    errs.append(f"dig2 {name} off={off} ch{c}: adrop={out['adrop'][c]} words {len(got)}/{len(ref)}")
    return errs


def main():
    rng = random.Random(325)
    lines, ok = [], True

    def rec(name, errs, extra=""):
        nonlocal ok
        ok &= not errs
        lines.append(f"{name}: {'PASS' if not errs else 'FAIL'} {extra}")
        lines.extend("    " + e for e in errs[:8])

    for nseg, dlen, ns, pre, post, gap, two in (
            (1, 40, 300, 100, 60, False, False),      # single capture, ring wraps (40 words = 90 samples < pre + post)
            (1, 400, 300, 100, 60, True, False),      # no wrap
            (4, 64, 400, 120, 90, False, False),      # segmented, wrap
            (3, 128, 400, 150, 80, True, False),
            (3, 100, 500, 330, 120, False, True),     # two channels, full rate, segmented: re-arm needs the header written
            (2, 180, 600, 330, 100, True, True)):
        e = test_raw_segments(rng, nseg, dlen, ns, pre, post, gap, two)
        rec(f"raw nseg={nseg} dlen={dlen} ch={'2' if two else '1'} gaps={int(gap)}", e)
    for slow in (False, True):
        e, nread, lost = test_roll(rng, slow)
        rec(f"roll {'slow' if slow else 'fast'} CPU", e, f"words read {nread}, lost {lost}")
    for kind in ("can25", "bit7"):
        for _ in range(2):
            e, nw = test_digital(rng, kind)
            rec(f"digital trigger position {kind}", e, f"stored words {nw}")
    e = dig2_check(rng)
    rec("two digital channels, toggle / random bits, FIFO depth 1", e)
    res = arb_depth_check()
    for d, o in res.items():
        lines.append(f"arbiter depth {d}, 2 ch full-rate raw + headers, B offset 0..8: dropped-word flags {o['adrop']}, "
                     f"lost {o['lost']}, ch A header busy up to {o['hdr']} clocks per 2 segments")
    ok &= res[2]["adrop"] == 0 and res[2]["lost"] == 0
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
