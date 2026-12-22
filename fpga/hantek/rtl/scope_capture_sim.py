#!/usr/bin/env python3
"""Self-checks for scope_capture.py: ring/trigger, dual, digital run-length cases; emits scope_capture.v."""
import os
from amaranth.sim import Simulator
from amaranth.back import verilog
from scope_capture import ScopeCapture, EDGE_RISING, EDGE_FALLING, EDGE_ANY

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # fpga/hantek/
LOG = os.path.join(REPO, "tmp", "scope_capture.log")

# ─────────────────────────────────────────────────────────────────────────
def run_case(edge_at, post, depth=256, early=range(10, 20), edge=EDGE_RISING):
    """Step at sample edge_at; `early` pulse lands inside the fill hold-off (must not trigger)."""
    dut = ScopeCapture(depth=depth)
    lo_v, hi_v = (60, 200) if edge != EDGE_FALLING else (200, 60)
    def x(i):
        if i in early:
            return hi_v
        return lo_v if i < edge_at else hi_v
    res = {"trig": None}

    async def tb(ctx):
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post)
        ctx.set(dut.a, x(0)); ctx.set(dut.b, x(1))
        ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()           # post_delay -> need -> fl take 2 clocks; the bus writes them long before arm
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, (edge_at + 2 * depth) // 2):
            ctx.set(dut.a, x(2 * k)); ctx.set(dut.b, x(2 * k + 1))
            await ctx.tick()
            if ctx.get(dut.triggered) and res["trig"] is None:
                res["trig"] = 2 * k
            if ctx.get(dut.frozen) and res["trig"] is not None:
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return res


def run_dual(k1, k2, tsel, post, depth=256, edge=EDGE_RISING, dig=False):
    """Dual: a = CH1 steps at pair k1, b = CH2 steps at pair k2; trigger on tsel. Returns wp / ring."""
    dut = ScopeCapture(depth=depth)
    lo_v, hi_v = (60, 200) if edge != EDGE_FALLING else (200, 60)
    def x(k, k_step):
        return lo_v if k < k_step else hi_v
    res = {}

    async def tb(ctx):
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8); ctx.set(dut.dual, 1); ctx.set(dut.tsel, tsel)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post); ctx.set(dut.dig, int(dig))
        ctx.set(dut.a, x(0, k1)); ctx.set(dut.b, x(0, k2)); ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, max(k1, k2) + depth):
            ctx.set(dut.a, x(k, k1)); ctx.set(dut.b, x(k, k2))
            await ctx.tick()
            if ctx.get(dut.frozen) and ctx.get(dut.triggered):
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    return res


def dual_check(out):
    ok = True
    DEPTH = 256
    # (k1, k2, tsel, post, edge): CH1 and CH2 step at different pairs; the trigger follows tsel, wp_trig is even
    for k1, k2, tsel, post, edge in [(300, 340, 0, 30, EDGE_RISING), (300, 340, 1, 30, EDGE_RISING), (340, 300, 0, 30, EDGE_RISING),
                                     (340, 300, 1, 30, EDGE_RISING), (300, 340, 1, 0, EDGE_RISING), (310, 305, 1, 60, EDGE_FALLING)]:
        r = run_dual(k1, k2, tsel, post, DEPTH, edge)
        ring = r["ring"]
        ks = k2 if tsel else k1
        trig_at = DEPTH - post - 2
        sel = ring[tsel::2]      # selected channel's bytes: the step sits at pair trig_at / 2
        lo_first = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
        ok_case = r["frozen"] and r["wp"] == 2 * ks % DEPTH and lo_first == [trig_at // 2]
        ok &= ok_case
        out(f"  dual CH1 step {k1} CH2 step {k2} trigger CH{tsel + 1} post {post:2}: wp_trig {r['wp']} (want {2 * ks % DEPTH}), "
            f"selected-channel step at pair {lo_first} (want [{trig_at // 2}])  {'PASS' if ok_case else 'FAIL'}")
    return ok


def schmitt_bits(xs, lo=120, hi=136):
    lvl, out = 0, []
    for x in xs:
        lvl = 1 if x >= hi else 0 if x < lo else lvl
        out.append(lvl)
    return out


def dig_decode(ring):
    """Ring bytes (oldest first) -> (bits, [clock index of each word start])."""
    bits, starts = [], []
    for k in range(0, len(ring), 2):
        w = ring[k] | ring[k + 1] << 8
        n = ((w & 0x7FF) + 1) << (3 * (w >> 11 & 7))
        starts.append(len(bits) // 2)
        bits += [w >> 14 & 1, w >> 15 & 1] * n
    return bits, starts


def run_dig(xs, post, edge=EDGE_RISING, depth=256, force=False, dual=False, tsel=0, dig_cap=1, fill=None):
    """Digital mode: feed pairs of xs, freeze, decode the ring. Returns dict with ring, wp, bits, word starts."""
    dut = ScopeCapture(depth=depth)
    res = {}

    async def tb(ctx):
        ctx.set(dut.dual, int(dual)); ctx.set(dut.tsel, tsel)
        ctx.set(dut.trig_level, 128); ctx.set(dut.trig_hyst, 8)
        ctx.set(dut.trig_edge, edge); ctx.set(dut.post_delay, post); ctx.set(dut.dig, 1); ctx.set(dut.force, int(force)); ctx.set(dut.dig_cap, dig_cap)
        if fill:
            ctx.set(dut.fill_len, fill); ctx.set(dut.fill_len_en, 1)
        ctx.set(dut.a, xs[0]); ctx.set(dut.b, xs[1])
        ctx.set(dut.stb, 0)
        for _ in range(4): await ctx.tick()
        ctx.set(dut.stb, 1); ctx.set(dut.arm, 1); await ctx.tick(); ctx.set(dut.arm, 0)
        for k in range(1, len(xs) // 2):
            ctx.set(dut.a, xs[2 * k]); ctx.set(dut.b, xs[2 * k + 1])
            await ctx.tick()
            if ctx.get(dut.frozen) and ctx.get(dut.triggered):
                break
        res["frozen"] = ctx.get(dut.frozen)
        wp = res["wp"] = ctx.get(dut.wp_trig)
        oldest = res["oldest"] = (wp + post + 2) % depth
        ring = []
        for i in range(depth):
            ctx.set(dut.rd_addr, (oldest + i) % depth); await ctx.tick()
            ring.append(ctx.get(dut.rd_data))
        res["ring"] = ring

    s = Simulator(dut); s.add_clock(8e-9); s.add_testbench(tb); s.run()
    ring = res["ring"][depth - fill:] if fill else res["ring"]   # only the filled tail is this capture's
    res["bits"], res["starts"] = dig_decode(ring)
    res["fill"] = fill
    return res


def run_list(bits):
    """Clock bit pairs -> [(sym, clocks)] merged runs."""
    out = []
    for i in range(0, len(bits) - 1, 2):
        sym = (bits[i], bits[i + 1])
        if out and out[-1][0] == sym:
            out[-1][1] += 1
        else:
            out.append([sym, 1])
    return out


def runs_match(ref, bits):
    """Clock offset of the decoded run list in the reference (interior runs equal, lengths within 1/256 + 4 clocks per word), else None."""
    rr, dr = run_list(ref), run_list(bits)
    starts, p = [], 0
    for _, n in rr:
        starts.append(p); p += n
    for i in range(len(rr) - len(dr) + 1):
        if all(rr[i + j][0] == dr[j][0] and (j in (0, len(dr) - 1) or abs(rr[i + j][1] - dr[j][1]) <= dr[j][1] // 128 + 4) for j in range(len(dr))):
            return 2 * (starts[i] + (rr[i][1] - dr[0][1]))
    return None


def dig_stimulus(rng, n, plateau=(4, 300), glitch=0.15, long_every=0):
    xs, lvl, cntp = [], 60, 0
    while len(xs) < n:
        cntp += 1
        lvl = 200 if lvl == 60 else 60
        L = rng.randint(*plateau)
        if long_every and cntp % long_every == long_every - 1:
            L = 40000          # > 2 x 16384 clocks: split by the run counter
        xs += [lvl + rng.randint(-3, 3) for _ in range(L)]
        if rng.random() < glitch:                       # 1..2 sample spike to the other level
            xs += [(260 - lvl) + rng.randint(-3, 3)] * rng.randint(1, 2)
    return xs[:n]


def dig_check(out, lines):
    import random
    rng = random.Random(316)
    ok = True
    cases = [("random 4..300", dict(), 30, EDGE_RISING), ("falling", dict(), 30, EDGE_FALLING), ("any edge", dict(), 30, EDGE_ANY),
             ("fast 2..6", dict(plateau=(2, 6)), 20, EDGE_RISING), ("post 0", dict(), 0, EDGE_RISING),
             ("long runs", dict(long_every=25), 4, EDGE_RISING),
             ("long cap 2", dict(plateau=(150000, 800000), glitch=0.0, cap=2), 0, EDGE_RISING)]   # cap 2 = 131072 clocks per word
    for name, kw, post, edge in cases:
        cap = kw.pop("cap", 1)
        xs = dig_stimulus(rng, 300000 if name == "long runs" else 3000000 if "cap" in name else 20000, **kw)
        ref = schmitt_bits(xs)
        r = run_dig(xs, post, edge, dig_cap=cap, fill=8 if cap > 1 else None)
        bits = r["bits"]
        off = None
        if "long" in name:   # words over 2048 clocks are rounded: compare run lengths, 1 / 128 + 4 clocks per word
            off = runs_match(ref, bits)
        else:
            for o in range(0, 2 * len(xs) // 2 - len(bits) + 1, 2):   # decoded stream starts on a clock boundary
                if ref[o:o + len(bits)] == bits:
                    off = o
                    break
        if off is None and "long" in name:
            out(f"    decoded runs {run_list(bits)}\n    ref runs {run_list(ref)[:20]}")
        wp = r["wp"]
        k_tr = ((wp - r["oldest"]) % 256 - (256 - r["fill"] if r["fill"] else 0)) // 2   # word index of the trigger word in the decoded tail
        t_clk = r["starts"][k_tr] if off is not None else None
        sel = {EDGE_RISING: (1,), EDGE_FALLING: (0,), EDGE_ANY: (0, 1)}[edge]
        edge_here = False
        if off is not None and "long" in name:   # lossy word lengths: the decoded stream itself must change symbol at the trigger word
            i = 2 * t_clk
            edge_here = i >= 2 and bits[i - 2:i] != bits[i:i + 2] and any(bits[i + j] != bits[i + j - 2] and bits[i + j] in sel for j in (0, 1))
        elif off is not None:
            c = off + 2 * t_clk
            prev = ref[c - 1] if c else 0
            edge_here = any(ref[c + j] != (ref[c + j - 1] if c + j else 0) and ref[c + j] in sel for j in (0, 1))
        ok_case = r["frozen"] and off is not None and edge_here and (wp & 1) == 0 and k_tr == (r["fill"] // 2 if r["fill"] else 128) - 1 - post // 2
        ok &= ok_case
        out(f"  digital {name:14s} post {post:2d}: words 128, decoded {len(bits) // 2} clocks match at clock {None if off is None else off // 2}, "
            f"trigger word {k_tr} starts on an edge {edge_here}, frozen {r['frozen']} wp {wp}  {'PASS' if ok_case else 'FAIL'}")
    return ok


def dig_dual_check(out):
    """Dual digital: the ring's symbol bits are CH1 / CH2 Schmitt states, trigger word on an edge of the selected channel."""
    import random
    rng = random.Random(338)
    ok = True
    for tsel in (0, 1):
        c1 = dig_stimulus(rng, 20000); c2 = dig_stimulus(rng, 20000, plateau=(10, 200))
        xs = [v for p in zip(c1, c2) for v in p]
        r = run_dig(xs, 30, EDGE_RISING, dual=True, tsel=tsel)
        bits = r["bits"]
        ref = [schmitt_bits(c1), schmitt_bits(c2)]
        n = len(bits) // 2
        off = next((o for o in range(0, len(c1) - n + 1) if ref[0][o:o + n] == bits[0::2] and ref[1][o:o + n] == bits[1::2]), None)
        wp = r["wp"]
        k_tr = ((wp - r["oldest"]) % 256) // 2
        edge_here = False
        if off is not None:
            c = off + r["starts"][k_tr]
            rr = ref[tsel]
            edge_here = c > 0 and rr[c] == 1 and rr[c - 1] == 0
        ok_case = r["frozen"] and off is not None and edge_here and (wp & 1) == 0
        ok &= ok_case
        out(f"  digital dual trigger CH{tsel + 1}: {n} clocks, both channels match at clock {off}, trigger word on a CH{tsel + 1} rising edge {edge_here}  {'PASS' if ok_case else 'FAIL'}")
    return ok


def simulate():
    lines = []
    def out(*a):
        s = " ".join(str(x) for x in a); print(s); lines.append(s)

    DEPTH = 256
    out("═"*70); out(" CAPTURE CORE (2 samples/clock) — self-check"); out("═"*70)
    allok = True
    # edge on slice a and on slice b; odd/even post (last pair writes 1 or 2 samples);
    # post 0; falling edge
    cases = [(300, 30, EDGE_RISING), (301, 30, EDGE_RISING), (300, 31, EDGE_RISING),
             (301, 31, EDGE_RISING), (300, 0, EDGE_RISING), (301, 0, EDGE_RISING),
             (301, 126, EDGE_RISING), (302, 126, EDGE_FALLING)]
    for edge_at, post, edge in cases:
        r = run_case(edge_at, post, DEPTH, edge=edge)
        ring = r["ring"]
        trig_at = DEPTH - post - 2
        steps = [i for i in range(1, DEPTH) if (ring[i - 1] < 128) != (ring[i] < 128)]
        ok = (r["frozen"] and r["wp"] == edge_at % DEPTH
              and steps == [trig_at])
        allok &= ok
        out(f"  edge {'rise' if edge == EDGE_RISING else 'fall'} at {edge_at} post {post:3}: "
            f"wp_trig {r['wp']:3} (want {edge_at % DEPTH}), ring step at {steps} "
            f"(want [{trig_at}])  {'PASS' if ok else 'FAIL'}")

    allok &= dual_check(out)
    allok &= dig_check(out, lines)
    allok &= dig_dual_check(out)

    vpath = os.path.join(os.path.dirname(__file__), "scope_capture.v")
    d2 = ScopeCapture(depth=DEPTH)
    v = verilog.convert(d2, name="scope_capture", ports=[
        d2.a, d2.b, d2.stb, d2.arm, d2.trig_level, d2.trig_hyst, d2.trig_edge,
        d2.post_delay, d2.armed, d2.triggered, d2.frozen, d2.wp_trig,
        d2.rd_addr, d2.rd_data])
    with open(vpath, "w") as fh: fh.write(v)
    out(""); out(f"── emitted {os.path.relpath(vpath, REPO)} ({v.count(chr(10))} lines) ──")

    out(""); out(f"OVERALL: {'PASS' if allok else 'FAIL'}")
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    with open(LOG, "w") as fh: fh.write("\n".join(lines) + "\n")
    return allok


if __name__ == "__main__":
    raise SystemExit(0 if simulate() else 1)
