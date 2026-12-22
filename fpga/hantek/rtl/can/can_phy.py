"""CAN physical-layer measurements (Amaranth, bus domain). The MCU turns codes into volts and compares with ISO 11898-2.

- Snapshot: 512 x (A, B) samples, one every (div + 1) bus clocks (16 ns), written continuously once armed. A dominant edge
  (recessive-to-dominant of the Schmitt output) stops it after post = 384 samples (128 before the edge); `force` triggers at once.
  The MCU measures levels, min / max, overshoot, rise / fall time, skew, common mode, edge spacing from the waveform.
"""
from amaranth import Elaboratable, Module, Signal, Cat, Mux
from amaranth.lib.memory import Memory

SNAP_DEPTH = 512
SNAP_POST = 384


class CanPhy(Elaboratable):
    def __init__(self):
        self.a = Signal(8); self.b = Signal(8); self.dom = Signal(); self.smp = Signal()
        self.snap_arm = Signal(); self.snap_force = Signal(); self.snap_div = Signal(4)
        self.snap_busy = Signal(); self.snap_done = Signal(); self.snap_wp = Signal(9)
        self.snap_addr = Signal(9); self.snap_data = Signal(16)

    def elaborate(self, platform):
        m = Module()
        mem = Memory(shape=16, depth=SNAP_DEPTH, init=[])
        m.submodules.snap = mem
        wr = mem.write_port(domain="bus"); rd = mem.read_port(domain="bus")
        m.d.comb += [rd.addr.eq(self.snap_addr), self.snap_data.eq(rd.data)]
        div = Signal(12); tick = Signal(); post = Signal(9); trig = Signal(); sprev = Signal()
        m.d.comb += tick.eq(div == 0)
        m.d.bus += div.eq(Mux(tick, (1 << self.snap_div) - 1, div - 1))
        m.d.comb += [wr.addr.eq(self.snap_wp), wr.data.eq(Cat(self.b, self.a)), wr.en.eq(self.snap_busy & tick)]
        m.d.bus += sprev.eq(self.dom)
        with m.If(self.snap_arm):
            m.d.bus += [self.snap_busy.eq(1), self.snap_done.eq(0), trig.eq(0), self.snap_wp.eq(0)]
        with m.Elif(self.snap_busy):
            with m.If(tick):
                m.d.bus += self.snap_wp.eq(self.snap_wp + 1)
                with m.If(trig):
                    m.d.bus += post.eq(post - 1)
                    with m.If(post == 1):
                        m.d.bus += [self.snap_busy.eq(0), self.snap_done.eq(1)]
            with m.If(~trig & ((self.dom & ~sprev) | self.snap_force)):
                m.d.bus += [trig.eq(1), post.eq(SNAP_POST)]
        return m
