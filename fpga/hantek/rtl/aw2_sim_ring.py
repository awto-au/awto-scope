#!/usr/bin/env python3
"""Full-depth ring and dual-channel self-checks of aw2_gateware (byte frontend)."""
from amaranth.sim import Simulator
from decimate import model
from aw2_gateware import Aw2Gateware, CMD_READ, CMD_WRITE, RING_DEPTH
from aw2_sim_bus import ByteBus


class RingSim:
    def __init__(self, depth):
        self.depth = depth
        self.dut = Aw2Gateware(depth=depth, frontend="byte")
        self.bus = ByteBus(self.dut)
        self.res = {}
        self.flags = {"go": False, "E": depth + 1000}

    def x(self, i):
        flags = self.flags
        hi = i >= flags["E"] or flags.get("G", -9) <= i < flags.get("G", -9) + 6
        return 200 + i % 50 if hi else 10 + i % 100

    async def feeder(self, ctx):
        dut, flags, depth = self.dut, self.flags, self.depth
        x = self.x
        i = 0
        while not flags.get("done"):
            if flags.get("sq"):          # digital: 7-sample plateaus 60 / 200
                i += 2
                ctx.set(dut.adc_a, 200 if ((i - 2) // 7) % 2 else 60); ctx.set(dut.adc_b, 200 if ((i - 1) // 7) % 2 else 60)
                await ctx.tick(); continue
            if flags["go"]:
                ctx.set(dut.adc_a, x(i)); ctx.set(dut.adc_b, x(i + 1)); i += 2
            else:
                i = 0
                ctx.set(dut.adc_a, 10); ctx.set(dut.adc_b, 11)
            await ctx.tick()
            if i > flags["E"] + 2 * depth:
                flags["go"] = False

    async def tb_steps(self, ctx):
        res, flags, frame, bus_tick, depth = self.res, self.flags, self.bus.frame, self.bus.tick, self.depth
        full = [(depth // 2 - 2, 0, None, None, 0), (depth // 2 - 3, 0, None, None, 0), (depth // 2 - 2, 1, None, None, 0),
                (depth // 2 - 3, 1, None, None, 0), (100, 1, None, None, 0), (0, 0, None, None, 0), (0, 1, None, None, 0)]
        # (post, edge lane, pre, glitch start, edge): the glitch edge comes before `pre` bytes are in the ring and must not trigger
        short = [(100, 0, 3000, 1000, 3500), (101, 1, 3001, 1000, 3501), (30, 1, 100, 10, 2000), (30, 0, 0, None, 200), (3070, 1, 100, 5, 300)]
        for post, odd_e, pre, G, E in full + short:
            flags["E"] = depth + 1000 + odd_e if pre is None else E + odd_e
            flags["G"] = G if G is not None else -9
            fw = None if pre is None else pre + post
            pre_w = [0, 0x00] if pre is None else [fw & 0xFF, 0x80 | fw >> 8]
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post & 0xFF), (0x1C19, post >> 8), (0x1C14, 0),
                           (0x1C1A, pre_w[0]), (0x1C1B, pre_w[1])):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["go"] = True
            while True:
                await bus_tick(ctx, 200)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["go"] = False
            wp = (await frame(ctx, CMD_READ, 0x1C04, reads=2))
            wp = wp[0] | wp[1] << 8
            oldest = (wp + post + 2) % depth
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[(post, odd_e, pre, G)] = (wp, oldest, ring, flags["E"])
            await bus_tick(ctx, 20)

    async def tb_digital(self, ctx):
        res, flags, frame, bus_tick, depth = self.res, self.flags, self.bus.frame, self.bus.tick, self.depth
        # digital mode: the ring holds run-length words of the Schmitt bits of a 14-sample square; pre None = whole ring
        post = 8
        for pre in (None, 64):
            pre_w = [0, 0] if pre is None else [pre + post, 0x80]
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post), (0x1C19, 0), (0x1C14, 0x20),
                           (0x1C1A, pre_w[0]), (0x1C1B, pre_w[1])):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["sq"] = True
            while True:
                await bus_tick(ctx, 400)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["sq"] = False
            wp = await frame(ctx, CMD_READ, 0x1C04, reads=2)
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[("dig", pre)] = (wp[0] | wp[1] << 8, ring, post)
        flags["done"] = True

    async def tb(self, ctx):
        dut, bus_tick = self.dut, self.bus.tick
        ctx.set(dut.pll_lock, 1)
        await bus_tick(ctx, 4)
        await self.tb_steps(ctx)
        await self.tb_digital(ctx)

    def run(self):
        s = Simulator(self.dut)
        s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
        s.add_testbench(self.tb); s.add_testbench(self.feeder); s.run()

    def check_samples(self):
        depth, res = self.depth, self.res
        allok = True
        for (post, odd_e, pre, G), (wp, oldest, ring, E) in [(k, v) for k, v in res.items() if k[0] != "dig"]:
            lin = [ring[(oldest + j) % depth] for j in range(depth)]
            t0 = E - (depth - post - 2)                    # sample index of the oldest ring byte
            want = [200 + i % 50 if i >= E or (G is not None and G <= i < G + 6) else 10 + i % 100 for i in range(t0, t0 + depth)]
            j0 = 0 if pre is None else depth - post - 2 - pre   # pre fill: older bytes are the previous capture's
            bad = [j for j in range(max(j0, 0), depth) if lin[j] != want[j]]
            ok = not bad                                   # wp_trig = E + idle pairs before the feed, mod depth
            allok &= ok
            print(f"  ring {depth}: post {post:5} edge lane {odd_e} pre {pre}: wp_trig {wp}, oldest {oldest}, mismatches {len(bad)}"
                  f"{' first ' + str([(j, lin[j], want[j]) for j in bad[:3]]) if bad else ''}  {'PASS' if ok else 'FAIL'}")
        return allok

    def check_digital(self):
        depth, res = self.depth, self.res
        allok = True
        for pre in (None, 64):
            wp, ring, post = res[("dig", pre)]
            o = (wp + post + 2) % depth
            lin = ring[o:] + ring[:o]
            j0 = 0 if pre is None else depth - post - 2 - pre
            bits = []
            for k in range(j0, depth - 1, 2):
                w = lin[k] | lin[k + 1] << 8
                bits += [w >> 14 & 1, w >> 15 & 1] * (((w & 0x7FF) + 1) << (3 * (w >> 11 & 7)))
            pat = [1 if (i // 7) % 2 else 0 for i in range(28 + len(bits))]
            ok = len(bits) > (depth - j0 - 6) and wp % 2 == 0 and any(pat[q:q + len(bits)] == bits for q in range(0, 28, 2))
            allok &= ok
            print(f"  ring {depth}: digital, post {post // 2} words, pre {pre}: wp_trig {wp}, {len(bits) // 2} clocks in {(depth - j0) // 2} words match the square  {'PASS' if ok else 'FAIL'}")
        return allok


def simulate_ring(depth=RING_DEPTH):
    """Full-depth byte-frontend ring: step capture at several post values, every ring byte checked.

    Sample i = 10 + i % 100 before the step at E, 200 + i % 50 from E on; oldest ring byte = sample E - (depth - post - 2),
    wp_trig = E mod depth, ring read in 256-byte pages through the byte port (page addressing as the MCU does)."""
    sim = RingSim(depth)
    sim.run()
    ok_samples = sim.check_samples()
    ok_digital = sim.check_digital()
    return ok_samples and ok_digital


class DualSim:
    # tsel, n, minmax, step clock (CH1; CH2 = + 50 << n)
    CASES = [(0, 0, 0, 300), (1, 0, 0, 300), (0, 0, 0, 360), (0, 2, 0, 700), (1, 2, 0, 700), (1, 3, 1, 700), (0, 1, 1, 700), (0, 2, 1, 701), (1, 2, 1, 703), (0, 1, 1, 705)]

    def __init__(self, depth, only=None):
        self.depth = depth
        self.dut = Aw2Gateware(depth=depth, frontend="byte")
        self.bus = ByteBus(self.dut)
        self.res = {}
        self.flags = {"go": False}
        self.cases = [c for c in self.CASES if c in only] if only else list(self.CASES)

    def ch1(self, k):
        flags = self.flags
        return 200 + k % 50 if k >= flags["E1"] else 10 + k % 100

    def ch2(self, k):
        flags = self.flags
        return 230 + k % 20 if k >= flags["E2"] else 30 + (3 * k) % 90

    async def feeder(self, ctx):
        dut, flags = self.dut, self.flags
        ch1, ch2 = self.ch1, self.ch2
        k = 0
        while not flags.get("done"):
            if flags["go"]:
                ctx.set(dut.adc_a, ch1(k)); ctx.set(dut.adc_b, ch2(k)); k += 1
                flags["k"] = k
            else:
                k = 0
                ctx.set(dut.adc_a, 10); ctx.set(dut.adc_b, 30)
            await ctx.tick()

    async def tb(self, ctx):
        dut, res, flags, frame, bus_tick, depth = self.dut, self.res, self.flags, self.bus.frame, self.bus.tick, self.depth
        cases = self.cases
        ctx.set(dut.pll_lock, 1)
        await bus_tick(ctx, 4)
        post = depth // 2 - 2
        for tsel, n, mm, E in cases:
            flags["E1"] = depth * (1 << n) + E
            flags["E2"] = flags["E1"] + (50 << n) if tsel == 0 else flags["E1"] - (50 << n)
            dec = n | mm << 4 | 1 << 6 | tsel << 7
            for reg, v in ((0x1C11, 128), (0x1C12, 8), (0x1C10, 0), (0x1C18, post & 0xFF), (0x1C19, post >> 8), (0x1C14, dec),
                           (0x1C1A, 0), (0x1C1B, 0)):
                await frame(ctx, CMD_WRITE, reg, data=[v])
            await frame(ctx, CMD_WRITE, 0x1C01, data=[1])
            await bus_tick(ctx, 8)
            flags["go"] = True
            while True:
                await bus_tick(ctx, 200)
                st = (await frame(ctx, CMD_READ, 0x1C00, reads=1))[0]
                if st & 0b100 and st & 0b010: break
            flags["go"] = False
            wp = await frame(ctx, CMD_READ, 0x1C04, reads=2)
            ring = []
            for pos in range(0, depth, 256):
                ring += await frame(ctx, CMD_READ, pos, reads=256)
            res[(tsel, n, mm, E)] = (wp[0] | wp[1] << 8, ring, dict(flags))
            await bus_tick(ctx, 20)
        flags["done"] = True

    def run(self):
        s = Simulator(self.dut)
        s.add_clock(8e-9, phase=4e-9); s.add_clock(16e-9, phase=4e-9, domain="bus")
        s.add_testbench(self.tb); s.add_testbench(self.feeder); s.run()

    def check(self):
        depth = self.depth
        allok = True
        for (tsel, n, mm, E), (wp, ring, fl) in self.res.items():
            post = depth // 2 - 2
            o = (wp + post + 2) % depth
            lin = ring[o:] + ring[:o]
            pairs = [(lin[i], lin[i + 1]) for i in range(0, depth, 2)]
            sel = [p[tsel] for p in pairs]
            trig_pair = (depth - post - 2) // 2
            if n == 0:
                ok, what = self.check_decim0(tsel, wp, fl, pairs, sel, trig_pair)
            else:
                ok, what = self.check_model(n, mm, fl, pairs, sel, trig_pair, o)
            allok &= ok
            print(f"  dual ring {depth}: trigger CH{tsel + 1}, {what}  {'PASS' if ok else 'FAIL'}")
        return allok

    def check_decim0(self, tsel, wp, fl, pairs, sel, trig_pair):
        E1, E2 = fl["E1"], fl["E2"]
        t0 = (E1 if tsel == 0 else E2) - trig_pair
        exp = [((200 + k % 50 if k >= E1 else 10 + k % 100), (230 + k % 20 if k >= E2 else 30 + (3 * k) % 90)) for k in range(t0, t0 + len(pairs))]
        bad = [i for i in range(len(pairs)) if pairs[i] != exp[i]]
        step = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
        ok = not bad and step == [trig_pair] and wp % 2 == 0
        what = f"decim 0: wp_trig {wp}, ring = CH1 / CH2 samples with {len(bad)} mismatches, selected-channel step at pair {step}"
        return ok, what

    def check_model(self, n, mm, fl, pairs, sel, trig_pair, o):
        depth = self.depth
        # clocks before / after the window: rebuild the stream the feeder produced and find the ring in the model
        ncl = max(fl["E1"], fl["E2"]) + 4 * depth * (1 << n)
        clocks = [((200 + k % 50 if k >= fl["E1"] else 10 + k % 100), (230 + k % 20 if k >= fl["E2"] else 30 + (3 * k) % 90)) for k in range(ncl)]
        found = None
        for ph in range(1 << n):
            full = model(clocks, n, bool(mm), ph, True)
            # locate the ring run in the model (pair sequence)
            seq = pairs[8:]
            head = seq[:6]
            for q in range(len(full) - len(seq)):
                if full[q:q + 6] == head and full[q:q + len(seq)] == seq:
                    found = (ph, q)
                    break
            if found:
                break
        step = [i for i in range(1, len(sel)) if (sel[i - 1] < 128) != (sel[i] < 128)]
        ok = found is not None and (not mm or found[1] % 2 == (o // 2) % 2) and bool(step) and (not mm or abs(step[0] - trig_pair) <= 1) and (mm or step == [trig_pair])
        what = f"n {n} {'MINMAX' if mm else 'SAMPLE'}: ring matches decimate.model at {found}{' (entry A on even ring pair addresses)' if mm else ''}, selected-channel step at pair {step[:2]} (trigger pair {trig_pair})"
        return ok, what


def simulate_dual(depth=RING_DEPTH, only=None):
    """Dual capture through the byte port (awto-2000#338): CH1 / CH2 steps at different clocks, trigger on either channel.

    decim 0: ring byte 2k = CH1 sample k, 2k + 1 = CH2 sample k, wp_trig = 2 x the selected channel's step clock.
    SAMPLE / MINMAX windows: the ring pairs follow decimate.model; the selected channel steps at the trigger pair."""
    sim = DualSim(depth, only)
    sim.run()
    return sim.check()
