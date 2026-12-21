"""Test & Diag blocks (Amaranth): RawCapture, SamplePlayer.

Clocks: `sync` = ADC encode clock (125 MHz): RawCapture write side only. Everything else runs in `bus`
(62.5 MHz, the SPI front-end clock): EBR clock-to-out is 5.2 ns, so EBR read + logic does not close at 125 MHz.
"""
from amaranth import Elaboratable, Module, Signal, Cat, Mux, Const, signed
from amaranth.lib.memory import Memory

CAP_DEPTH = 512     # words; one word = 4 lanes x 18 bit = 72 bit, one lane per EBR (512 x 18)
AWG_DEPTH = 2048    # 12-bit samples; 3 EBR (the 7 minus the 4 capture lanes)


class RawCapture(Elaboratable):
    """Raw capture, no decimation, no trigger: lane k of word w = clock 4w+k.

    Value (18 bit) = A[7:0] | B[7:0] << 8 | ev << 17 (td_models.pack_value); bit 16 = 0 (clip is computed by the MCU).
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

        v = Signal(18); wv = Signal(); phase = Signal(2)
        m.d.sync += [v.eq(Cat(self.a, self.b, Const(0, 1), self.ev)), wv.eq(self.running)]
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


class SamplePlayer(Elaboratable):
    """Sample playback AWG: DAC samples 0..last (12 bit) in EBR, played in a loop, one sample every `div` + 1 bus clocks.

    The MCU writes the samples and computes the waveform. div >= 1 (EBR read takes two clocks): max 31.25 MS/s at 62.5 MHz.
    start: restart at sample 0. stop: freeze (dac holds the last sample, or the dc value when dc_en).
    ev: one-clock pulse when sample 0 is output (loop start marker for the capture). Bus domain only (EBR read path
    does not close at 125 MHz).
    """
    def __init__(self, depth=AWG_DEPTH):
        self.depth = depth
        self.aw = (depth - 1).bit_length()
        self.wr_addr = Signal(self.aw); self.wr_data = Signal(12); self.wr_en = Signal()   # bus domain
        self.start = Signal(); self.stop = Signal()
        self.last = Signal(self.aw)         # length - 1
        self.div = Signal(16)
        self.dc_en = Signal(); self.dc = Signal(12, init=0x800)
        self.dac = Signal(12, init=0x800)
        self.running = Signal(); self.ev = Signal()

    def elaborate(self, platform):
        m = Module()

        ptr = Signal(self.aw)               # next sample; rd_data = mem[ptr] two clocks after ptr changes
        # 3 x (2048 x 4): LSE maps one 2048 x 12 memory to 4 EBR
        mems = [Memory(shape=4, depth=self.depth, init=[]) for _ in range(3)]
        rd_data = Signal(12)
        for i, mm in enumerate(mems):
            m.submodules[f"nib{i}"] = mm
            wp = mm.write_port(domain="bus"); rp = mm.read_port(domain="bus")
            m.d.comb += [wp.addr.eq(self.wr_addr), wp.data.eq(self.wr_data[4 * i:4 * i + 4]), wp.en.eq(self.wr_en),
                         rp.addr.eq(ptr), rd_data[4 * i:4 * i + 4].eq(rp.data)]
        cnt = Signal(16)
        out_v = Signal(12, init=0x800)
        tick = Signal()
        m.d.comb += tick.eq(self.running & (cnt == 0))
        m.d.bus += self.ev.eq(tick & (ptr == 0))
        with m.If(self.stop):
            m.d.bus += self.running.eq(0)
        with m.Elif(self.start):
            m.d.bus += [self.running.eq(1), ptr.eq(0), cnt.eq(2)]
        with m.Elif(self.running):
            with m.If(tick):
                m.d.bus += [cnt.eq(self.div), out_v.eq(rd_data), ptr.eq(Mux(ptr == self.last, 0, ptr + 1))]
            with m.Else():
                m.d.bus += cnt.eq(cnt - 1)
        m.d.comb += self.dac.eq(Mux(self.dc_en & ~self.running, self.dc, out_v))
        return m
