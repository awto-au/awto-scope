"""Test & Diag blocks (Amaranth): RawCapture, AwgPlayer, Meter, SpiTest.

Clocks: `sync` = ADC encode clock (125 MHz): RawCapture write side only. Everything else runs in `bus`
(62.5 MHz, the SPI front-end clock): EBR clock-to-out is 5.2 ns, so EBR read + logic does not close at 125 MHz.
"""
from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const, signed
from amaranth.lib.memory import Memory

CAP_DEPTH = 512     # words; one word = 4 lanes x 18 bit = 72 bit, one lane per EBR (512 x 18)
AWG_DEPTH = 512


class RawCapture(Elaboratable):
    """Raw capture, no decimation, no trigger: lane k of word w = clock 4w+k.

    Value (18 bit) = A[7:0] | B[7:0] << 8 | clip << 16 | ev << 17 (td_models.pack_value).
    start: clears wp, runs. stop: freezes. once=1: stops when full (wp = depth); once=0: wraps (ring),
    wp = next word to write. Read: rd_addr (word, bus domain) -> rd_data (72 bit), valid 1 bus clock later.
    """
    def __init__(self, depth=CAP_DEPTH):
        self.depth = depth
        self.a = Signal(8); self.b = Signal(8); self.ev = Signal()
        self.start = Signal(); self.stop = Signal(); self.once = Signal()
        self.running = Signal(); self.full = Signal()
        self.wp = Signal(depth.bit_length())
        self.rd_addr = Signal((depth - 1).bit_length()); self.rd_data = Signal(72)

    def elaborate(self, platform):
        m = Module()
        n = self.depth
        aw = (n - 1).bit_length()
        mems = [Memory(shape=18, depth=n, init=[]) for _ in range(4)]
        for i, mm in enumerate(mems):
            m.submodules[f"lane{i}"] = mm
        wps = [mm.write_port(domain="sync") for mm in mems]
        rps = [mm.read_port(domain="bus") for mm in mems]
        m.d.comb += [r.addr.eq(self.rd_addr) for r in rps]
        m.d.comb += self.rd_data.eq(Cat(*[r.data for r in rps]))

        clip = (self.a == 0) | (self.a == 255) | (self.b == 0) | (self.b == 255)
        v = Signal(18); wv = Signal(); phase = Signal(2)
        m.d.sync += [v.eq(Cat(self.a, self.b, clip, self.ev)), wv.eq(self.running)]
        wr = Signal()
        m.d.comb += wr.eq(wv & ~self.full)
        for k, p in enumerate(wps):
            m.d.comb += [p.addr.eq(self.wp[:aw]), p.data.eq(v), p.en.eq(wr & (phase == k))]
        with m.If(self.start):
            m.d.sync += [self.running.eq(1), self.full.eq(0), self.wp.eq(0), phase.eq(0)]
        with m.Else():
            with m.If(self.stop):
                m.d.sync += self.running.eq(0)
            with m.If(wr):
                m.d.sync += phase.eq(phase + 1)
                with m.If(phase == 3):
                    with m.If(self.wp == n - 1):
                        with m.If(self.once):
                            m.d.sync += [self.running.eq(0), self.full.eq(1), self.wp.eq(n)]
                        with m.Else():
                            m.d.sync += self.wp.eq(0)
                    with m.Else():
                        m.d.sync += self.wp.eq(self.wp + 1)
        return m


class AwgPlayer(Elaboratable):
    """Entry-list AWG player, one EBR (512 x 18). Entry: [11:0] value, [13:12] opcode, [17:14] n.

    HOLD n: value for 2**n ticks. RAMP n: linear from the previous end value to `value`, reached when the
    entry ends (one adder per tick, Q15 exact). JUMP: value[8:0] = target, 2**n passes in total (value[11] = forever),
    one tick of hold. END: output = value, stop. A tick = 1 bus clock (16 ns). Runs in the bus domain (62.5 MHz): the EBR read path does not close at 125 MHz.
    """
    def __init__(self, depth=AWG_DEPTH):
        self.depth = depth
        self.aw = (depth - 1).bit_length()
        self.wr_addr = Signal(self.aw); self.wr_data = Signal(18); self.wr_en = Signal()   # bus domain
        self.start = Signal(); self.stop = Signal()
        self.start_entry = Signal(self.aw)
        self.dc_en = Signal(); self.dc = Signal(12, init=0x800)
        self.dac = Signal(12, init=0x800)
        self.running = Signal(); self.ended = Signal(); self.ev = Signal()

    def elaborate(self, platform):
        m = Module()
        mem = Memory(shape=18, depth=self.depth, init=[])
        m.submodules.mem = mem
        wp = mem.write_port(domain="bus"); rp = mem.read_port(domain="bus")
        m.d.comb += [wp.addr.eq(self.wr_addr), wp.data.eq(self.wr_data), wp.en.eq(self.wr_en)]

        e = rp.data
        e_v, e_op, e_n = e[:12], e[12:14], e[14:18]
        ptr = Signal(self.aw)               # index of the entry in rp.data
        warm = Signal()                     # one clock until rp.data holds the start entry
        pending = Signal()                  # an entry is running; rp.data holds the following one
        cnt = Signal(15)                    # ticks left in the running entry
        out_v = Signal(12, init=0x800); end_v = Signal(12)
        acc = Signal(signed(28)); step = Signal(signed(28))   # Q15 fixed point
        loop_act = Signal(); loop_rem = Signal(15)
        first = Signal()

        pm1 = Signal(15)
        m.d.comb += pm1.eq(Cat(*[e_n > i for i in range(15)]))   # 2**n - 1 as a thermometer code: no adder behind the EBR
        pm2 = Signal(15)
        m.d.comb += pm2.eq(Cat(*[(e_n > i) & (i >= 1) for i in range(15)]))   # 2**n - 2 (n >= 1)
        tk = Signal(); load = Signal(); taken = Signal(); nxt = Signal(self.aw)
        m.d.comb += tk.eq(1)                # one tick per bus clock
        m.d.comb += load.eq(self.running & ~warm & (~pending | (tk & (cnt == 0))))
        m.d.comb += taken.eq((e_op == 2) & (e_v[11] | Mux(loop_act, loop_rem != 0, e_n != 0)))
        m.d.comb += nxt.eq(Mux(taken, e_v[:self.aw], ptr + 1))
        m.d.comb += rp.addr.eq(Mux(load, nxt, ptr))

        m.d.bus += self.ev.eq(load & ((e_op == 2) | first))

        with m.If(self.stop):
            m.d.bus += [self.running.eq(0), warm.eq(0), pending.eq(0)]
        with m.Elif(self.start):
            m.d.bus += [self.running.eq(1), self.ended.eq(0), ptr.eq(self.start_entry), warm.eq(1), pending.eq(0),
                         loop_act.eq(0), first.eq(1), end_v.eq(self.dc), out_v.eq(self.dc)]
        with m.Elif(self.running & warm):
            m.d.bus += warm.eq(0)
        with m.Elif(load):
            m.d.bus += [ptr.eq(nxt), pending.eq(1), first.eq(0)]
            with m.Switch(e_op):
                with m.Case(0):   # HOLD
                    m.d.bus += [out_v.eq(e_v), end_v.eq(e_v), step.eq(0), cnt.eq(pm1)]
                with m.Case(1):   # RAMP
                    d = Signal(signed(14))
                    m.d.comb += d.eq(e_v - end_v)
                    m.d.bus += [out_v.eq(end_v), acc.eq(end_v << 15), step.eq(d << (~e_n)),
                                 end_v.eq(e_v), cnt.eq(pm1)]
                with m.Case(2):   # JUMP: one tick of hold
                    m.d.bus += [out_v.eq(end_v), cnt.eq(0), step.eq(0)]
                    with m.If(~e_v[11]):
                        m.d.bus += [loop_act.eq(taken),
                                     loop_rem.eq(Mux(taken, Mux(loop_act, loop_rem - 1, pm2), 0))]
                with m.Case(3):   # END
                    m.d.bus += [out_v.eq(e_v), end_v.eq(e_v), self.running.eq(0), self.ended.eq(1), pending.eq(0)]
        with m.Elif(self.running & pending & tk):
            nacc = Signal(signed(28))
            m.d.comb += nacc.eq(acc + step)
            m.d.bus += [cnt.eq(cnt - 1), acc.eq(nacc)]
            with m.If(step != 0):
                m.d.bus += out_v.eq(nacc[15:27])
        m.d.comb += self.dac.eq(Mux(self.dc_en & ~self.running, self.dc, out_v))
        return m


class Meter(Elaboratable):
    """Meter on one input (sel: 0 = A, 1 = B). start: gate `gate` bus clocks (62.5 MHz, one ADC sample each) (< 2**16), then `done`. Per sample: sum,
    sum of squares (x*x from an EBR ROM), min, max, Schmitt rising crossings (thr_lo / thr_hi). sum < 2**24,
    sumsq < 2**32; the sample count is the gate length. Results are read straight from the accumulators
    (stable from `done` to the next start); the MCU adds up repeated gates and does the settle waits."""
    def __init__(self):
        self.a = Signal(8); self.b = Signal(8); self.sel = Signal()
        self.start = Signal(); self.abort = Signal()
        self.gate = Signal(16)
        self.thr_lo = Signal(8); self.thr_hi = Signal(8)
        self.busy = Signal(); self.done = Signal()
        self.sum = Signal(24); self.sumsq = Signal(32)
        self.vmin = Signal(8, init=255); self.vmax = Signal(8); self.cross = Signal(16)

    def elaborate(self, platform):
        m = Module()
        rom = Memory(shape=16, depth=256, init=[i * i for i in range(256)])
        m.submodules.rom = rom
        rp = rom.read_port(domain="bus")
        x = Signal(8); x1 = Signal(8); g1 = Signal(); st = Signal()
        m.d.comb += [x.eq(Mux(self.sel, self.b, self.a)), rp.addr.eq(x)]
        ctr = Signal(16); flush = Signal(2); g = Signal()
        state = Signal(2)    # 0 idle, 1 delay, 2 gate, 3 flush
        m.d.comb += [self.busy.eq(state != 0), g.eq(state == 2)]
        m.d.bus += [x1.eq(x), g1.eq(g)]
        with m.If(self.start):
            m.d.bus += [self.sum.eq(0), self.sumsq.eq(0), self.vmin.eq(255), self.vmax.eq(0), self.cross.eq(0),
                         st.eq(0)]
        with m.Elif(g1):
            m.d.bus += [self.sum.eq(self.sum + x1), self.sumsq.eq(self.sumsq + rp.data)]
            with m.If(x1 < self.vmin):
                m.d.bus += self.vmin.eq(x1)
            with m.If(x1 > self.vmax):
                m.d.bus += self.vmax.eq(x1)
            with m.If(~st & (x1 >= self.thr_hi)):
                m.d.bus += [st.eq(1), self.cross.eq(self.cross + 1)]
            with m.If(st & (x1 <= self.thr_lo)):
                m.d.bus += st.eq(0)
        with m.If(self.abort):
            m.d.bus += state.eq(0)
        with m.Elif(self.start):
            m.d.bus += [self.done.eq(0), flush.eq(2), ctr.eq(self.gate), state.eq(Mux(self.gate == 0, 3, 2))]
        with m.Else():
            with m.Switch(state):
                with m.Case(2):
                    m.d.bus += ctr.eq(ctr - 1)
                    with m.If(ctr == 1):
                        m.d.bus += state.eq(3)
                with m.Case(3):
                    m.d.bus += flush.eq(flush - 1)
                    with m.If(flush == 0):
                        m.d.bus += [state.eq(0), self.done.eq(1)]
        return m


class SpiTest(Elaboratable):
    """SPI link test (bus domain), stream page. No CRC: frames end with [seq][sync = 0xA5].

    Write frames (MCU -> FPGA): data bytes are checked against the pattern; the last two bytes are [seq][sync]:
    sync must be 0xA5, seq must be previous + 1. Counts frames and data/sync/seq errors (8 bit, wrapping).
    Read frames (FPGA -> MCU): tx_len bytes = tx_len-2 pattern bytes, [tx_seq][0xA5], then 0x00; tx_len = 0:
    endless pattern. Pattern 0 PRBS8 (seed 0x5A), 1 counter from 0x5A, 2 alternate 55/AA, 3 = 1.
    All per-frame state resets at frame_end; pattern/tx_len take effect from the next frame.
    """
    SEED = 0x5A
    SYNC = 0xA5

    def __init__(self):
        self.wr_byte = Signal(); self.rx_data = Signal(8)     # a stream-page data byte was received
        self.rd_pop = Signal(); self.tx_data = Signal(8)      # next byte of a stream-page read
        self.frame_end = Signal()
        self.pattern = Signal(2); self.tx_len = Signal(10); self.clr = Signal()
        self.frames_rx = Signal(8); self.err_data = Signal(8)
        self.err_sync = Signal(8); self.err_seq = Signal(8); self.tx_seq = Signal(8)

    def elaborate(self, platform):
        m = Module()
        lfsr = self.pattern == 0

        def nextv(s):
            return Mux(lfsr, Cat(s[7] ^ s[5] ^ s[4] ^ s[3], s[:7]), s + 1)

        def val(s):
            return Mux(self.pattern == 2, Mux(s[0], 0xAA, 0x55), s)

        # ---- checker ----
        # one pattern state for both directions: a frame is either all writes (checker) or all reads (generator)
        pg = Signal(8, init=self.SEED)
        idx = Signal(2); d1 = Signal(8); d2 = Signal(8); touched = Signal()
        seq_last = Signal(8, init=0xFF)
        with m.If(self.clr):
            m.d.bus += [self.frames_rx.eq(0), self.err_data.eq(0), self.err_sync.eq(0), self.err_seq.eq(0),
                        seq_last.eq(0xFF)]
        with m.If(self.wr_byte):
            m.d.bus += [touched.eq(1), d1.eq(self.rx_data), d2.eq(d1)]
            with m.If(~idx.all()):
                m.d.bus += idx.eq(idx + 1)
            with m.If(idx[1]):                     # idx >= 2: d2 is a pattern byte
                with m.If(d2 != val(pg)):
                    m.d.bus += self.err_data.eq(self.err_data + 1)
                m.d.bus += pg.eq(nextv(pg))
        with m.If(self.frame_end):
            m.d.bus += [idx.eq(0), touched.eq(0)]
            with m.If(touched):
                m.d.bus += [self.frames_rx.eq(self.frames_rx + 1), seq_last.eq(d2)]
                with m.If(d1 != self.SYNC):
                    m.d.bus += self.err_sync.eq(self.err_sync + 1)
                with m.If(d2 != (seq_last + 1)[:8]):
                    m.d.bus += self.err_seq.eq(self.err_seq + 1)
        # ---- generator ----
        rem = Signal(10); act = Signal(); tpop = Signal()
        m.d.comb += self.tx_data.eq(Mux(act & (rem == 0), 0, Mux(act & (rem == 1), self.SYNC,
                                                                 Mux(act & (rem == 2), self.tx_seq, val(pg)))))
        with m.If(self.rd_pop):
            m.d.bus += [tpop.eq(1), pg.eq(nextv(pg))]
            with m.If(rem != 0):
                m.d.bus += rem.eq(rem - 1)
        with m.If(self.frame_end):
            m.d.bus += [rem.eq(self.tx_len), act.eq(self.tx_len != 0), pg.eq(self.SEED), tpop.eq(0)]
            with m.If(tpop):
                m.d.bus += self.tx_seq.eq(self.tx_seq + 1)
        with m.If(self.clr):
            m.d.bus += self.tx_seq.eq(0)
        return m
