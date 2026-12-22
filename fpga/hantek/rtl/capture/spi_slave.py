#!/usr/bin/env python3
"""SPI-v3 slave for the new capture gateware (awto-2000#322). Spec: docs/hantek/fpga-spi-v3.md.

- Mode 0, MSB first, 48 MHz SCK. Whole link state machine clocked by SCK (domain `sck`, async-reset by nCS).
- MISO is launched on the SCK rising edge ONE BIT AHEAD: the bit the master samples at edge n+1 leaves at edge n,
  so MISO has a full period for tSTCO instead of a half.
- Frames are 32-bit words; CRC-32/MPEG-2 over the response (read) or over the master's words (write).
- Fabric side (`sync`): register file from spi_regmap.TABLE + a window port (`ext_*`) for memories.
Self-check: python3 spi_slave.py  (log <repo>/tmp/logs/capture_spi_slave.log)
"""
import sys
from pathlib import Path
from types import SimpleNamespace

from amaranth import ClockDomain, ClockSignal, Cat, Const, Elaboratable, Module, Mux, ResetSignal, Signal

sys.path.insert(0, str(Path(__file__).resolve().parent))
import spi_regmap as rm  # noqa: E402

CMD_WRITE, CMD_READ = 0x02, 0x03
POLY, INIT = 0x04C11DB7, 0xFFFFFFFF
HDR, ECHO, DATA, CRCW, DONE, IGN = range(6)
# Window source contract: ack within EXT_LAT_MAX fabric clocks of the request pulse (EBR read 2 + arbiter
# slack); timeout = 1.25x so a late source is reported, not waited on.
EXT_LAT_MAX = 8
EXT_TIMEOUT = 10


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

        k = SimpleNamespace(e=e, ph=ph, wr_mode=wr_mode, nleft=nleft, crc=crc, pois=pois, crc_bad=crc_bad,
                            miso_q=miso_q, sh=sh, hdr=hdr, dat=dat, s=s, mosi=mosi, last=last, full=full, cmd=cmd,
                            f_addr=f_addr, f_len=f_len, ready=ready, nw=nw, cbit=cbit, cen=cen, crst=crst,
                            crc_n=crc_n, shift_out=shift_out, bad2=bad2)
        with m.Switch(ph):
            with m.Case(HDR):
                self._ph_hdr(m, k)
            with m.Case(ECHO):
                self._ph_echo(m, k)
            with m.Case(DATA):
                self._ph_data(m, k)
            with m.Case(CRCW):
                self._ph_crcw(m, k)
            with m.Default():
                s += miso_q.eq(0)
        return m

    def _ph_hdr(self, m, k):
        e, ph, wr_mode, nleft = k.e, k.ph, k.wr_mode, k.nleft
        miso_q, hdr, s, last = k.miso_q, k.hdr, k.s, k.last
        full, cmd, f_addr, f_len = k.full, k.cmd, k.f_addr, k.f_len
        cbit, cen, crst = k.cbit, k.cen, k.crst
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

    def _ph_echo(self, m, k):
        ph, wr_mode, nleft, pois = k.ph, k.wr_mode, k.nleft, k.pois
        miso_q, sh, hdr, dat = k.miso_q, k.sh, k.hdr, k.dat
        s, mosi, last, ready = k.s, k.mosi, k.last, k.ready
        nw, cbit, cen, crc_n = k.nw, k.cbit, k.cen, k.crc_n
        bad2 = k.bad2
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

    def _ph_data(self, m, k):
        ph, nleft, crc, pois = k.ph, k.nleft, k.crc, k.pois
        miso_q, sh, s, last = k.miso_q, k.sh, k.s, k.last
        ready, nw, cbit, cen = k.ready, k.nw, k.cbit, k.cen
        bad2 = k.bad2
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

    def _ph_crcw(self, m, k):
        ph, wr_mode, crc, crc_bad = k.ph, k.wr_mode, k.crc, k.crc_bad
        miso_q, s, mosi, last = k.miso_q, k.s, k.mosi, k.last
        shift_out = k.shift_out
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


def sync2(m, sig, name):
    a, b = Signal(name=name + "_s1"), Signal(name=name + "_s2")
    m.d.sync += [a.eq(sig), b.eq(a)]
    return b


def inside(a, wins):
    # windows are power-of-two sized and aligned (spi_regmap.check): compare the high bits only
    t = Const(0, 1)
    for b, n in wins:
        k = n.bit_length() - 1
        t = t | (a[k:] == (b >> k))
    return t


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
        g = SimpleNamespace()
        self._crossings(m, g)
        self._link(m, g)
        return m

    def _crossings(self, m, g):
        c, rf = self.core, self.regs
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
        vars(g).update(req=req, wrs=wrs, cre=cre, lte=lte, sts=sts, dns=dns, csa=csa,
                       wr_prev=wr_prev, cre_prev=cre_prev, lte_prev=lte_prev, st_prev=st_prev,
                       dn_prev=dn_prev, csb=csb, csc=csc, wins_rd=wins_rd, wins_wr=wins_wr)

    def _link(self, m, g):
        req, wrs, cre, lte = g.req, g.wrs, g.cre, g.lte
        sts, dns, csb, csc = g.sts, g.dns, g.csb, g.csc
        wr_prev, cre_prev, lte_prev, st_prev = g.wr_prev, g.cre_prev, g.lte_prev, g.st_prev
        dn_prev, wins_rd, wins_wr = g.dn_prev, g.wins_rd, g.wins_wr
        c, rf = self.core, self.regs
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


if __name__ == "__main__":
    from spi_slave_sim import main
    raise SystemExit(main())
