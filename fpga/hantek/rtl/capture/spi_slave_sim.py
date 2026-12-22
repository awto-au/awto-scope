#!/usr/bin/env python3
"""Self-check of spi_slave.py: mode-0 master bench against SpiTop at several fabric clocks. Log: tmp/logs/capture_spi_slave.log"""
import random
import sys
from pathlib import Path

from amaranth.sim import Simulator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import spi_regmap as rm  # noqa: E402
from spi_slave import CMD_READ, CMD_WRITE, EXT_TIMEOUT, INIT, POLY, SpiTop  # noqa: E402

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_spi_slave.log"

# ---------------------------------------------------------------- host-side frame model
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
