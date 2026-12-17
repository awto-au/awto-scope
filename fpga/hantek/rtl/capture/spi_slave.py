#!/usr/bin/env python3
"""SPI-v3 slave for the new capture gateware (awto-2000#322). Spec: docs/hantek/fpga-spi-v3.md.

- Mode 0, MSB first, 48 MHz SCK. Whole link state machine clocked by SCK (domain `sck`, async-reset by nCS).
- MISO is launched on the SCK rising edge ONE BIT AHEAD: the bit the master samples at edge n+1 leaves at edge n,
  so MISO has a full period for tSTCO instead of a half.
- Frames are 32-bit words; CRC-32/MPEG-2 over the response (read) or over the master's words (write).
- Fabric side (`sync`): register file from spi_regmap.TABLE + a window port (`ext_*`) for memories.
Self-check: python3 spi_slave.py  (log <repo>/tmp/logs/capture_spi_slave.log)
"""
import random
import sys
from pathlib import Path

from amaranth import ClockDomain, ClockSignal, Cat, Const, Elaboratable, Module, Mux, ResetSignal, Signal
from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import spi_regmap as rm  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_spi_slave.log"

CMD_WRITE, CMD_READ = 0x02, 0x03
POLY, INIT = 0x04C11DB7, 0xFFFFFFFF
HDR, ECHO, DATA, CRCW, DONE, IGN = range(6)
# Window source contract: ack within EXT_LAT_MAX fabric clocks of the request pulse (EBR read 2 + arbiter
# slack); timeout = 1.25x so a late source is reported, not waited on.
EXT_LAT_MAX = 8
EXT_TIMEOUT = 10


# ---------------------------------------------------------------- model
def crc32(data, crc=INIT):
    """CRC-32/MPEG-2 over bytes, MSB first, no xorout. Appending the CRC big-endian gives 0."""
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ POLY) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def hdr_bytes(cmd, addr, n_m1):
    return bytes([cmd, addr >> 8, addr & 0xFF, n_m1])


def read_request(addr, nwords):
    """MOSI bytes for a read of nwords (1..256); the response fills the same clocks."""
    return hdr_bytes(CMD_READ, addr, nwords - 1) + bytes(4 + 4 * nwords + 4)


def read_expect(addr, words):
    """MISO bytes the slave must produce: 4 idle, echo, data, CRC."""
    body = hdr_bytes(CMD_READ, addr, len(words) - 1) + b"".join(w.to_bytes(4, "big") for w in words)
    return bytes(4) + body + crc32(body).to_bytes(4, "big")


def write_request(addr, data):
    h = hdr_bytes(CMD_WRITE, addr, 0) + data.to_bytes(4, "big")
    return h + crc32(h).to_bytes(4, "big")


def write_expect(addr, data):
    """MISO bytes: 4 idle, H0 echo, slave CRC over (H0, D0)."""
    h = hdr_bytes(CMD_WRITE, addr, 0) + data.to_bytes(4, "big")
    return bytes(4) + h[:4] + crc32(h).to_bytes(4, "big")


def check_read(rx, addr, nwords):
    """Master-side check of a read response; returns (ok, words)."""
    echo = rx[4:8] == hdr_bytes(CMD_READ, addr, nwords - 1)
    resid = crc32(rx[4:]) == 0
    words = [int.from_bytes(rx[8 + 4 * i:12 + 4 * i], "big") for i in range(nwords)]
    return echo and resid, words


# ---------------------------------------------------------------- RTL
def upd(c, b):
    """One CRC bit step."""
    sh = Cat(Const(0, 1), c[:31])
    return Mux(c[31] ^ b, sh ^ POLY, sh)


class RegFile(Elaboratable):
    """Register file generated from spi_regmap.TABLE (impl rows only)."""

    def __init__(self):
        self.q, self.ro, self.wp, self.wp_d = {}, {}, {}, {}
        for x in rm.TABLE:
            if not x.impl:
                continue
            n = x.name.lower()
            if x.access == rm.RW:
                self.q[x.name] = Signal(x.width, init=x.reset, name=n, reset_less=True)
            elif x.access == rm.RO and x.const is None:
                self.ro[x.name] = Signal(x.width, name=n)
            elif x.access == rm.WP:
                self.wp[x.name] = Signal(name=n + "_stb")
                self.wp_d[x.name] = Signal(x.width, name=n + "_d", reset_less=True)
        self.wr_stb = Signal()
        self.wr_addr = Signal(16)
        self.wr_data = Signal(32)
        self.wr_hit = Signal()
        self.rd_addr = Signal(16)
        self.rd_val = Signal(32)
        self.rd_hit = Signal()

    def elaborate(self, platform):
        m = Module()
        for k in self.wp:
            m.d.sync += self.wp[k].eq(0)
        impl = [x for x in rm.TABLE if x.impl]
        pages = {}
        for x in impl:
            pages.setdefault(x.addr >> 8, []).append(x)

        def decode(addr, rows):
            """Yield (row, hit) with the page compare shared by all rows of a page."""
            for pg, xs in pages.items():
                wo = max(x.addr & 0xFF for x in xs).bit_length()
                ph = Signal()
                m.d.comb += ph.eq((addr[8:16] == pg) & (addr[wo:8] == 0))
                for x in xs:
                    if x in rows:
                        h = Signal()
                        m.d.comb += h.eq(ph & (addr[:wo] == (x.addr & 0xFF)))
                        yield x, h

        wr_rows = [x for x in impl if x.access in (rm.RW, rm.WP)]
        rd_rows = [x for x in impl if x.access != rm.WP]
        for x, h in decode(self.wr_addr, wr_rows):
            with m.If(h):
                m.d.comb += self.wr_hit.eq(1)
                with m.If(self.wr_stb):
                    if x.access == rm.RW:
                        m.d.sync += self.q[x.name].eq(self.wr_data[:x.width])
                    else:
                        m.d.sync += [self.wp[x.name].eq(1), self.wp_d[x.name].eq(self.wr_data[:x.width])]
        terms, hits = [], []
        for x, h in decode(self.rd_addr, rd_rows):
            v = Const(x.const, 32) if x.const is not None else self.q.get(x.name, self.ro.get(x.name))
            terms.append(Mux(h, v, 0))
            hits.append(h)
        acc = Const(0, 32)
        for t in terms:
            acc = acc | t
        m.d.comb += self.rd_val.eq(acc)
        hit = Const(0, 1)
        for h in hits:
            hit = hit | h
        m.d.comb += self.rd_hit.eq(hit)
        return m


class SpiCore(Elaboratable):
    """SCK-domain link layer. Quasi-static buses cross to `sync`; single bits cross as toggles."""

    def __init__(self):
        self.sck = Signal()
        self.cs_n = Signal(init=1)
        self.mosi = Signal()
        self.miso = Signal()
        self.miso_oe = Signal()
        # toward fabric (sck domain, read in sync through 2-FF synchronisers)
        self.addr = Signal(16, reset_less=True)
        self.dat = Signal(32, reset_less=True)     # write data, stable until the next frame
        self.req_tog = Signal(reset_less=True)
        self.wr_tog = Signal(reset_less=True)
        self.crcerr_tog = Signal(reset_less=True)
        self.late_tog = Signal(reset_less=True)
        self.start_tog = Signal(reset_less=True)
        self.done_tog = Signal(reset_less=True)
        # from fabric (sync domain)
        self.hold = Signal(32)
        self.hold_bad = Signal()
        self.ack_tog = Signal()

    def elaborate(self, platform):
        m = Module()
        cd = ClockDomain("sck", async_reset=True)
        m.domains.sck = cd
        m.d.comb += [cd.clk.eq(self.sck), cd.rst.eq(self.cs_n), self.miso_oe.eq(~self.cs_n)]
        s = m.d.sck
        mosi = self.mosi

        e = Signal(5)
        ph = Signal(3)
        wr_mode = Signal()
        nleft = Signal(8)
        crc = Signal(32, init=INIT)
        pois = Signal()
        crc_bad = Signal()
        miso_q = Signal()
        sh = Signal(32, reset_less=True)
        hdr, dat = Signal(32, reset_less=True), self.dat
        ack1, ack2, bad1, bad2 = (Signal(reset_less=True) for _ in range(4))
        m.d.comb += self.miso.eq(miso_q)
        s += [ack1.eq(self.ack_tog), ack2.eq(ack1), bad1.eq(self.hold_bad), bad2.eq(bad1), e.eq(e + 1)]

        last = e == 31
        full = Cat(mosi, hdr[:31])
        cmd, f_addr, f_len = full[24:32], full[8:24], full[0:8]
        ready = (ack2 == self.req_tog) & ~bad2
        nw = self.hold              # not ready: stale word is sent, the poisoned CRC makes the master reject it
        # one CRC step per edge: the input bit and the restart are selected, not duplicated.
        # cbit = crc[31] gives fb = 0, i.e. a plain shift (used to send the CRC word MSB first).
        cbit, cen, crst = Signal(), Signal(), Signal()
        crc_n = upd(Mux(crst, INIT, crc), cbit)
        m.d.comb += [cbit.eq(mosi), cen.eq(0), crst.eq(0)]
        with m.If(cen):
            s += crc.eq(crc_n)
        shift_out = [cbit.eq(crc[31]), cen.eq(1)]

        with m.Switch(ph):
            with m.Case(HDR):
                with m.If(e == 0):
                    s += self.start_tog.eq(~self.start_tog)
                s += hdr.eq(full)
                m.d.comb += cen.eq(1)
                with m.If(last):
                    ok_rd = cmd == CMD_READ
                    ok_wr = (cmd == CMD_WRITE) & (f_len == 0)
                    s += [self.addr.eq(f_addr), nleft.eq(f_len), wr_mode.eq(cmd == CMD_WRITE), miso_q.eq(hdr[30])]
                    with m.If(ok_rd):
                        m.d.comb += [crst.eq(1), cbit.eq(hdr[30])]
                        s += [ph.eq(ECHO), self.req_tog.eq(~self.req_tog)]
                    with m.Elif(ok_wr):
                        s += ph.eq(ECHO)
                    with m.Else():
                        s += [ph.eq(IGN), miso_q.eq(0)]
            with m.Case(ECHO):
                # echo of H0: hdr rotates out, bit k of the word is hdr[30] after k-1 shifts
                s += [hdr.eq(hdr << 1), miso_q.eq(hdr[30])]
                m.d.comb += cen.eq(1)
                with m.If(wr_mode):
                    s += dat.eq(Cat(mosi, dat[:31]))
                with m.Else():
                    m.d.comb += cbit.eq(hdr[30])
                with m.If(last):
                    with m.If(wr_mode):
                        s += [miso_q.eq(crc_n[31]), ph.eq(CRCW)]
                    with m.Else():
                        m.d.comb += cbit.eq(nw[31])
                        s += [miso_q.eq(nw[31]), sh.eq(nw << 1), ph.eq(DATA), pois.eq(~ready)]
                        with m.If(~ready & ~bad2):
                            s += self.late_tog.eq(~self.late_tog)
                        with m.If(nleft != 0):
                            s += [self.addr.eq(self.addr + 1), self.req_tog.eq(~self.req_tog)]
            with m.Case(DATA):
                m.d.comb += [cen.eq(1), cbit.eq(sh[31])]
                s += [miso_q.eq(sh[31]), sh.eq(sh << 1)]
                with m.If(last):
                    with m.If(nleft == 0):
                        m.d.comb += cen.eq(0)
                        s += [miso_q.eq(crc[31] ^ pois), ph.eq(CRCW)]
                    with m.Else():
                        m.d.comb += cbit.eq(nw[31])
                        s += [miso_q.eq(nw[31]), sh.eq(nw << 1), nleft.eq(nleft - 1), pois.eq(pois | ~ready)]
                        with m.If(~ready & ~pois & ~bad2):
                            s += self.late_tog.eq(~self.late_tog)
                        with m.If(nleft != 1):
                            s += [self.addr.eq(self.addr + 1), self.req_tog.eq(~self.req_tog)]
            with m.Case(CRCW):
                # CRC word leaves from crc itself (shift); a write also compares each master bit with it
                m.d.comb += shift_out
                s += miso_q.eq(crc[30])
                with m.If(wr_mode):
                    s += crc_bad.eq(crc_bad | (mosi != miso_q))
                with m.If(last):
                    s += [miso_q.eq(0), ph.eq(DONE), self.done_tog.eq(~self.done_tog)]
                    with m.If(wr_mode):
                        with m.If(~crc_bad & (mosi == miso_q)):
                            s += self.wr_tog.eq(~self.wr_tog)
                        with m.Else():
                            s += self.crcerr_tog.eq(~self.crcerr_tog)
            with m.Default():
                s += miso_q.eq(0)
        return m


def sync2(m, sig, name):
    a, b = Signal(name=name + "_s1"), Signal(name=name + "_s2")
    m.d.sync += [a.eq(sig), b.eq(a)]
    return b


class SpiTop(Elaboratable):
    """Pads + link layer + register file + window port + error counters."""

    def __init__(self):
        self.core = SpiCore()
        self.regs = RegFile()
        # window port (owner decodes ext_addr against spi_regmap.WINDOWS)
        self.ext_rd_req = Signal()
        self.ext_addr = Signal(16)
        self.ext_rd_ack = Signal()
        self.ext_rd_data = Signal(32)
        self.ext_wr_stb = Signal()
        self.ext_wdata = Signal(32)
        for n in ("sck", "cs_n", "mosi", "miso", "miso_oe"):
            setattr(self, n, getattr(self.core, n))

    def elaborate(self, platform):
        m = Module()
        c, rf = self.core, self.regs
        m.submodules.core = c
        m.submodules.regs = rf

        req = sync2(m, c.req_tog, "req")
        wrs = sync2(m, c.wr_tog, "wr")
        cre = sync2(m, c.crcerr_tog, "crcerr")
        lte = sync2(m, c.late_tog, "late")
        sts = sync2(m, c.start_tog, "start")
        dns = sync2(m, c.done_tog, "done")
        csa = sync2(m, c.cs_n, "cs")
        wr_prev, cre_prev, lte_prev = Signal(), Signal(), Signal()
        st_prev, dn_prev, csb, csc = Signal(), Signal(), Signal(), Signal()
        m.d.sync += [wr_prev.eq(wrs), cre_prev.eq(cre), lte_prev.eq(lte), csb.eq(csa), csc.eq(csb)]

        wins_rd = [(w.base, w.words) for w in rm.WINDOWS if "R" in w.access]
        wins_wr = [(w.base, w.words) for w in rm.WINDOWS if "W" in w.access]

        def inside(a, wins):
            # windows are power-of-two sized and aligned (spi_regmap.check): compare the high bits only
            t = Const(0, 1)
            for b, n in wins:
                k = n.bit_length() - 1
                t = t | (a[k:] == (b >> k))
            return t

        # ---- reads
        cur = c.addr             # stable until the next request, >= 31 SCK periods away
        want = Signal()
        cnt = Signal(range(EXT_TIMEOUT + 2))
        ev_badaddr, ev_rdto = Signal(), Signal()
        m.d.comb += [rf.rd_addr.eq(cur), self.ext_addr.eq(Mux(self.ext_wr_stb, c.addr, cur))]
        m.d.sync += [self.ext_rd_req.eq(0), self.ext_wr_stb.eq(0)]
        m.d.comb += [ev_badaddr.eq(0), ev_rdto.eq(0)]
        with m.FSM():
            with m.State("IDLE"):
                with m.If(req != c.ack_tog):
                    m.d.sync += want.eq(req)
                    m.next = "DEC"
            with m.State("DEC"):
                with m.If(inside(cur, wins_rd)):
                    m.d.sync += [self.ext_rd_req.eq(1), cnt.eq(0)]
                    m.next = "WAIT"
                with m.Else():
                    m.d.sync += [c.hold.eq(rf.rd_val | self.ext_rd_data), c.hold_bad.eq(0)]
                    m.d.comb += ev_badaddr.eq(~rf.rd_hit)
                    m.next = "ACK"
            with m.State("WAIT"):
                m.d.sync += cnt.eq(cnt + 1)
                with m.If(self.ext_rd_ack):
                    m.d.sync += [c.hold.eq(rf.rd_val | self.ext_rd_data), c.hold_bad.eq(0)]
                    m.next = "ACK"
                with m.Elif(cnt == EXT_TIMEOUT):
                    m.d.sync += [c.hold.eq(rf.rd_val | self.ext_rd_data), c.hold_bad.eq(1)]
                    m.d.comb += ev_rdto.eq(1)
                    m.next = "ACK"
            with m.State("ACK"):
                m.d.sync += c.ack_tog.eq(want)
                m.next = "IDLE"

        # ---- writes (commit pulse from the link layer, CRC already checked)
        wgo = wrs != wr_prev
        m.d.comb += [rf.wr_stb.eq(wgo & ~inside(c.addr, wins_wr)), rf.wr_addr.eq(c.addr), rf.wr_data.eq(c.dat)]
        w_win = wgo & inside(c.addr, wins_wr)
        m.d.sync += self.ext_wr_stb.eq(w_win)
        m.d.comb += self.ext_wdata.eq(c.dat)
        ev_badw = wgo & ~inside(c.addr, wins_wr) & ~rf.wr_hit

        # ---- frame bookkeeping and error counters
        cs_rise = csb & ~csc
        started = sts != st_prev
        done = dns != dn_prev
        ev_short = cs_rise & started & ~done
        with m.If(cs_rise):
            m.d.sync += [st_prev.eq(sts), dn_prev.eq(dns)]
        clr = rf.wp["CLR_ERRS"]
        cnts = {}
        for name, ev in (("wrcrc", cre != cre_prev), ("frame", ev_short | ev_badaddr | ev_badw),
                         ("late", (lte != lte_prev) | ev_rdto)):
            q = Signal(8, name=name + "_cnt")
            with m.If(clr):
                m.d.sync += q.eq(0)
            with m.Elif(ev & (q != 255)):
                m.d.sync += q.eq(q + 1)
            cnts[name] = q
        m.d.comb += rf.ro["ERRS"].eq(Cat(cnts["wrcrc"], cnts["frame"], cnts["late"]))
        return m


# ---------------------------------------------------------------- simulation
P_SCK = 1 / 48e6
TCO_MAX = 14e-9        # MachXO2 tSTCO upper bound (awto-2000#317)


class Bench:
    """Mode-0 master at SCK = 48 MHz against SpiTop; fabric clock chosen per run."""

    def __init__(self, fclk_hz, seed=1):
        self.dut = SpiTop()
        self.fp = 1 / fclk_hz
        self.rng = random.Random(seed)
        self.ext_lat = 3
        self.pool = {}
        self.edges = []          # (time, 'r'|'f')
        self.launch_viol = 0
        self.samples = 0
        self.t = 0.0

    def poolword(self, a):
        return (a * 0x9E3779B1 + 0x1234567) & 0xFFFFFFFF

    async def ext(self, ctx):
        d = self.dut
        while True:
            await ctx.tick("sync")
            if ctx.get(d.ext_rd_req):
                a = ctx.get(d.ext_addr)
                for _ in range(self.ext_lat - 1):
                    await ctx.tick("sync")
                ctx.set(d.ext_rd_data, self.poolword(a))
                ctx.set(d.ext_rd_ack, 1)
                await ctx.tick("sync")
                ctx.set(d.ext_rd_ack, 0)
                ctx.set(d.ext_rd_data, 0)     # contract: data is zero unless acking

    async def xfer(self, ctx, tx, gap_max=0.0, watch=False):
        d = self.dut
        h = P_SCK / 2
        rx = bytearray()
        ctx.set(d.cs_n, 0)
        await ctx.delay(5 * P_SCK)           # CS setup: well under what a GPIO-driven CS gives
        launched = None
        for byte in tx:
            r = 0
            for i in range(8):
                ctx.set(d.mosi, (byte >> (7 - i)) & 1)
                await ctx.delay(h)
                v = ctx.get(d.miso)                   # sample just before the rising edge
                r = (r << 1) | v
                if watch and launched is not None and v != launched:
                    self.launch_viol += 1             # MISO moved between edges
                ctx.set(d.sck, 1)
                if watch:
                    await ctx.delay(1e-12)
                    launched = ctx.get(d.miso)        # value launched by this rising edge
                    await ctx.delay(h - 2e-12)
                    pre_fall = ctx.get(d.miso)
                    ctx.set(d.sck, 0)
                    await ctx.delay(1e-12)
                    self.samples += 1
                    if pre_fall != launched or ctx.get(d.miso) != launched:
                        self.launch_viol += 1         # MISO moved around the falling edge
                else:
                    await ctx.delay(h)
                    ctx.set(d.sck, 0)
            rx.append(r)
            if gap_max:
                await ctx.delay(self.rng.uniform(0, gap_max))
        await ctx.delay(h)
        ctx.set(d.cs_n, 1)
        await ctx.delay(8 * self.fp + 40e-9)   # CS-high gap: >= 6 fabric clocks + margin
        return bytes(rx)


def run_sim(fclk_hz, scenario, seed=1):
    b = Bench(fclk_hz, seed)
    sim = Simulator(b.dut)
    sim.add_clock(b.fp, domain="sync")
    res = {}

    async def tb(ctx):
        await scenario(b, ctx, res)

    sim.add_testbench(tb)

    async def ext(ctx):
        await b.ext(ctx)

    sim.add_testbench(ext, background=True)
    sim.run()
    return b, res


async def scn_main(b, ctx, res):
    d = b.dut
    fails = []

    async def rd(addr, n, **kw):
        rx = await b.xfer(ctx, read_request(addr, n), **kw)
        return rx

    # read constants: ID, VERSION, CAPS in one frame
    rx = await rd(0x1000, 3, watch=True)
    ok, w = check_read(rx, 0x1000, 3)
    if not ok or w != [rm.ID_VALUE, rm.VERSION, rm.CAPS]:
        fails.append(f"sys read {ok} {[hex(x) for x in w]}")
    if rx != read_expect(0x1000, [rm.ID_VALUE, rm.VERSION, rm.CAPS]):
        fails.append("sys read differs from model bytes")
    # write scratch, read back
    rx = await b.xfer(ctx, write_request(0x1003, 0xF00D), watch=True)
    if rx != write_expect(0x1003, 0xF00D):
        fails.append(f"write echo/crc {rx.hex()} vs {write_expect(0x1003, 0xF00D).hex()}")
    ok, w = check_read(await rd(0x1003, 1), 0x1003, 1)
    if not ok or w != [0xF00D]:
        fails.append(f"scratch readback {ok} {w}")
    # bad CRC write: no commit
    bad = bytearray(write_request(0x1003, 0x11111111))
    bad[9] ^= 0x01
    await b.xfer(ctx, bytes(bad))
    ok, w = check_read(await rd(0x1003, 1), 0x1003, 1)
    if not ok or w != [0xF00D]:
        fails.append("bad-CRC write was committed")
    # write with len != 0 and unknown command: ignored, MISO idle
    h = bytearray(write_request(0x1003, 0x22222222))
    h[3] = 1
    rx = await b.xfer(ctx, bytes(h))
    if any(rx):
        fails.append("MISO not idle on bad len")
    rx = await b.xfer(ctx, bytes([0x77, 0x10, 0x03, 0]) + bytes(12))
    if any(rx):
        fails.append("MISO not idle on unknown cmd")
    ok, w = check_read(await rd(0x1003, 1), 0x1003, 1)
    if not ok or w != [0xF00D]:
        fails.append("ignored write changed SCRATCH")
    # write to a reserved/unmapped address, read of one
    await b.xfer(ctx, write_request(0x1100, 1))
    await rd(0x1100, 1)
    # window reads: 1 word, 16 words, 256 words with inter-byte gaps
    for n, gap in ((1, 0.0), (16, 0.0), (256, 0.0), (64, 60e-9)):
        a = b.rng.randrange(0, 0x1000 - n)
        rx = await rd(a, n, gap_max=gap, watch=(n <= 16))
        ok, w = check_read(rx, a, n)
        if not ok or w != [b.poolword(a + i) for i in range(n)]:
            fails.append(f"window read n={n} gap={gap}: ok={ok}")
        if rx != read_expect(a, [b.poolword(a + i) for i in range(n)]) and gap == 0.0:
            fails.append(f"window read n={n} differs from model bytes")
    # late source: latency over the timeout -> CRC must fail, late counter counts
    b.ext_lat = EXT_TIMEOUT + 4
    ok, _ = check_read(await rd(0x0010, 4), 0x0010, 4)
    if ok:
        fails.append("late window read passed CRC")
    b.ext_lat = 3
    ok, w = check_read(await rd(0x1004, 1), 0x1004, 1)
    errs = w[0]
    res["errs"] = errs
    if not ok or (errs & 0xFF) != 1 or ((errs >> 8) & 0xFF) != 4 or (errs >> 16) != 4:
        fails.append(f"ERRS counters {errs:#08x}")
    await b.xfer(ctx, write_request(0x1005, 1))
    ok, w = check_read(await rd(0x1004, 1), 0x1004, 1)
    if w[0] != 0:
        fails.append(f"CLR_ERRS left {w[0]:#x}")
    # back-to-back frames at the minimum CS gap, config registers
    for ch, base in ((1, 0x1200), (2, 0x1300)):
        await b.xfer(ctx, write_request(base + 1, 0x00ABCDEF))
        await b.xfer(ctx, write_request(base + 2, 0x00007F20))
    ok, w = check_read(await rd(0x1201, 1), 0x1201, 1)
    ok2, w2 = check_read(await rd(0x1302, 1), 0x1302, 1)
    if not (ok and ok2) or w != [0xABCDEF] or w2 != [0x7F20]:
        fails.append(f"channel regs {w} {w2}")
    res["fails"] = fails
    res["viol"] = b.launch_viol
    res["samples"] = b.samples


def main():
    lines, ok = [], True
    chk = crc32(b"123456789")
    lines.append(f"CRC-32/MPEG-2 check 0x{chk:08X} (expect 0x0376E6E7): {'PASS' if chk == 0x0376E6E7 else 'FAIL'}")
    ok &= chk == 0x0376E6E7
    rm.check()
    lines.append(f"SCK period {P_SCK * 1e9:.4f} ns, half {P_SCK * 5e8:.4f} ns")
    for f in (30e6, 40e6, 48e6, 50e6, 77e6, 100e6, 133e6, 200e6):
        b, res = run_sim(f, scn_main, seed=int(f))
        bad = res["fails"] + ([f"MISO changed off the rising edge {res['viol']}x"] if res["viol"] else [])
        ok &= not bad
        lines.append(f"fabric {f / 1e6:6.1f} MHz: {'PASS' if not bad else 'FAIL ' + '; '.join(bad)}"
                     f" (bit-timing samples {res['samples']}, ERRS before clear {res['errs']:#08x})")
    h = P_SCK / 2
    lines += [
        "MISO timing at the master pin (budget before MCU setup and board delay):",
        f"  falling-edge launch: half period {h * 1e9:.2f} ns - tSTCO max {TCO_MAX * 1e9:.0f} ns = {(h - TCO_MAX) * 1e9:+.2f} ns",
        f"  early rising-edge launch: period {P_SCK * 1e9:.2f} ns - tSTCO max {TCO_MAX * 1e9:.0f} ns = {(P_SCK - TCO_MAX) * 1e9:+.2f} ns",
        f"read latency budget: {28 * P_SCK * 1e9:.0f} ns (28 SCK periods); worst fabric path 3+1+1+{EXT_TIMEOUT + 1}+1 = {7 + EXT_TIMEOUT} clocks"
        f" = {(7 + EXT_TIMEOUT) / 30e6 * 1e9:.0f} ns at 30 MHz (minimum fabric clock)",
    ]
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
