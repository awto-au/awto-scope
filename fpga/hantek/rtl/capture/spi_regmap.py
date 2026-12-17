#!/usr/bin/env python3
"""SPI-v3 register map table (awto-2000#322). One row per register; blocks extend this table.

- Address = 32-bit word address (16 bits on the wire). Page = addr >> 8.
- impl=True rows are generated in hardware by spi_slave.RegFile; impl=False rows are reserved
  names (documented, read 0, writes ignored) until the owning block flips them.
- Access: RW stored; RO driven by the block (or `const`); WP write-pulse (one clock, data valid).
- Add a row: append to TABLE with the owner issue, set impl=True when the block is wired.
- Markdown for the doc: python3 spi_regmap.py --md
"""
import sys
from dataclasses import dataclass, replace

RW, RO, WP = "RW", "RO", "WP"

P_POOL = 0x00      # 0x00-0x0F capture pool window
P_SYS, P_CAP, P_CH1, P_CH2, P_TRIG, P_CLK, P_FE, P_AWG, P_META, P_FC, P_SEG, P_DBG = (
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1F)

ID_VALUE = 0x48543244        # "HT2D"
VERSION = 0x03000000         # [31:24] protocol major 3
CAPS = 0x00000003            # bit0 decim, bit1 digital mode


@dataclass(frozen=True)
class Reg:
    addr: int
    name: str
    access: str
    width: int = 32
    reset: int = 0
    impl: bool = False
    const: int = None
    owner: str = ""
    doc: str = ""
    v2: str = ""        # aw2_gateware / SPI-v2 byte address this replaces


@dataclass(frozen=True)
class Window:
    base: int
    words: int
    name: str
    access: str
    owner: str
    doc: str = ""


def r(page, off, name, access, width=32, reset=0, impl=False, const=None, owner="", doc=""):
    return Reg((page << 8) | off, name, access, width, reset, impl, const, owner, doc)


def chan(page, ch):
    o = "#316"
    return [
        r(page, 0, f"CH{ch}_ACQ_CFG", RW, 8, impl=True, owner=o,
          doc="[1:0] decim mode (0 SAMPLE 1 MINMAX 2 AVG 3 HIRES), [6:2] AVG/HIRES shift, [7] digital mode (dig_enc.py)"),
        r(page, 1, f"CH{ch}_DEC_N_M1", RW, 24, impl=True, owner=o, doc="window length - 1 (decim n_m1)"),
        r(page, 2, f"CH{ch}_DIG_THR", RW, 16, impl=True, owner=o, doc="[7:0] lo, [15:8] hi (dig_enc Schmitt)"),
        r(page, 3, f"CH{ch}_CAL_OFFS", RW, 16, owner="#324", doc="per-range offset (#189 cal), signed"),
        r(page, 4, f"CH{ch}_CAL_GAIN", RW, 16, owner="#324", doc="per-range gain (#189 cal)"),
    ]


TABLE = [
    # SYS
    r(P_SYS, 0, "ID", RO, impl=True, const=ID_VALUE, owner="#322", doc="0x48543244 'HT2D'"),
    r(P_SYS, 1, "VERSION", RO, impl=True, const=VERSION, owner="#322", doc="[31:24] protocol major, [23:0] gateware build"),
    r(P_SYS, 2, "CAPS", RO, impl=True, const=CAPS, owner="#322", doc="feature bits: 0 decim, 1 digital mode; blocks add bits"),
    r(P_SYS, 3, "SCRATCH", RW, 16, impl=True, owner="#322", doc="loopback test"),
    r(P_SYS, 4, "ERRS", RO, 24, impl=True, owner="#322", doc="saturating 8-bit counters: [7:0] write CRC, [15:8] frame/address, [23:16] read late/timeout"),
    r(P_SYS, 5, "CLR_ERRS", WP, 1, impl=True, owner="#322", doc="any write clears ERRS"),
    # CAPTURE control (shared by #323 trigger, #325 pool)
    r(P_CAP, 0, "CAP_CTRL", WP, 4, owner="#325", doc="bit0 arm, bit1 stop, bit2 force trigger, bit3 re-arm"),
    r(P_CAP, 1, "CAP_CFG", RW, 16, owner="#325", doc="mode single/normal/auto/roll, per-channel enable, region select"),
    r(P_CAP, 2, "CAP_STATUS", RO, 16, owner="#325", doc="armed, triggered, done, overrun, pre-fill done"),
    r(P_CAP, 3, "CAP_WP", RO, 16, owner="#325", doc="pool write pointer (words)"),
    r(P_CAP, 4, "CAP_TRIG_PTR", RO, 32, owner="#323", doc="trigger position: word + sub-sample index (raw resolution)"),
    r(P_CAP, 5, "CAP_POST", RW, 32, owner="#323", doc="post-trigger count"),
    r(P_CAP, 6, "CAP_RGN_BASE", RW, 16, owner="#325", doc="record region base (words)"),
    r(P_CAP, 7, "CAP_RGN_LEN", RW, 16, owner="#325", doc="record region length (words)"),
    r(P_CAP, 8, "CAP_RD_PTR", RW, 16, owner="#325", doc="roll mode read pointer; overrun flag in CAP_STATUS"),
    # per-channel acquisition
    *chan(P_CH1, 1),
    *chan(P_CH2, 2),
    # TRIGGER (#323)
    r(P_TRIG, 0, "TRIG_CFG", RW, 16, owner="#323", doc="source, edge/slope, mode (analog/digital)"),
    r(P_TRIG, 1, "TRIG_LEVEL", RW, 16, owner="#323"),
    r(P_TRIG, 2, "TRIG_HYST", RW, 16, owner="#323"),
    r(P_TRIG, 3, "TRIG_HOLDOFF", RW, 32, owner="#323"),
    r(P_TRIG, 4, "TRIG_AUTO_TO", RW, 32, owner="#323", doc="AUTO timeout"),
    r(P_TRIG, 5, "TRIG_DIG_PAT", RW, 16, owner="#323", doc="digital trigger pattern / edge"),
    # CLOCK (#324)
    r(P_CLK, 0, "CLK_CFG", RW, 16, owner="#324", doc="PLL / sample clock source"),
    r(P_CLK, 1, "CLK_STATUS", RO, 16, owner="#324", doc="PLL lock"),
    r(P_CLK, 2, "ILV_CFG", RW, 16, owner="#324", doc="interleave merge enable / order"),
    r(P_CLK, 3, "ILV_OFFS", RW, 16, owner="#324", doc="per-ADC offset match"),
    r(P_CLK, 4, "ILV_GAIN", RW, 16, owner="#324", doc="per-ADC gain match"),
    # FRONT END (#324)
    r(P_FE, 0, "FE_CH1", RW, 8, owner="#324", doc="CH1 74HC595 byte (U1), OEM REG 0x00 layout"),
    r(P_FE, 1, "FE_CH2", RW, 8, owner="#324", doc="CH2 74HC595 byte (U7), OEM REG 0x01 layout"),
    r(P_FE, 2, "FE_FAST", RW, 4, owner="#324", doc="FAST pins"),
    r(P_FE, 3, "FE_OFFS1", RW, 16, owner="#324", doc="CH1 offset PWM"),
    r(P_FE, 4, "FE_OFFS2", RW, 16, owner="#324", doc="CH2 offset PWM"),
    r(P_FE, 5, "FE_BUSY", RO, 1, owner="#324", doc="595 shift in progress"),
    r(P_FE, 6, "FE_DIV", RW, 8, owner="#324", doc="aw2_gateware: shift step = value + 1 fabric clocks"),
    r(P_FE, 7, "FE_CFG", RW, 2, owner="#324", doc="aw2_gateware: bit0 LSB first, bit1 invert byte"),
    r(P_FE, 8, "FE_RAW1", RW, 4, owner="#324", doc="aw2_gateware bench bit-bang CH1: [0] DS [1] RCLK [2] SRCLK [3] pads follow"),
    r(P_FE, 9, "FE_RAW2", RW, 4, owner="#324", doc="aw2_gateware bench bit-bang CH2"),
    # AWG
    r(P_AWG, 0, "AWG_CTRL", RW, 8, owner="#322", doc="enable, run, trigger source"),
    r(P_AWG, 1, "AWG_DIV", RW, 32, owner="#322", doc="sample-rate divider"),
    r(P_AWG, 2, "AWG_LEN", RW, 16, owner="#322", doc="table length (words)"),
    r(P_AWG, 3, "AWG_AMP", RW, 16, owner="#322"),
    r(P_AWG, 4, "AWG_OFFS", RW, 16, owner="#322"),
    # METADATA (#325): read-only record header
    r(P_META, 0, "META_CLK_SRC", RO, 8, owner="#325", doc="sample clock source"),
    r(P_META, 1, "META_N", RO, 32, owner="#325", doc="decimation window of this record"),
    r(P_META, 2, "META_MODE", RO, 16, owner="#325", doc="decimator + digital mode per channel"),
    r(P_META, 3, "META_TRIG_IDX", RO, 32, owner="#325", doc="trigger index in record"),
    r(P_META, 4, "META_START_BLK", RO, 16, owner="#325", doc="record start block"),
    # FREQUENCY COUNTER (#325)
    r(P_FC, 0, "FC_CTRL", RW, 8, owner="#325"),
    r(P_FC, 1, "FC_GATE", RW, 32, owner="#325", doc="gate time in clocks"),
    r(P_FC, 2, "FC_CNT1", RO, 32, owner="#325"),
    r(P_FC, 3, "FC_CNT2", RO, 32, owner="#325"),
    # SEGMENTED / ROLL (#325)
    r(P_SEG, 0, "SEG_COUNT", RW, 16, owner="#325"),
    r(P_SEG, 1, "SEG_CUR", RO, 16, owner="#325"),
    # DEBUG (from SPI-v2 0x1E/0x1F)
    r(P_DBG, 0, "PIN_STATUS", RO, 32, owner="#322", doc="I/O pad levels"),
    r(P_DBG, 1, "GPIO_DRIVE", RW, 32, owner="#322", doc="unknown-pin probing"),
    r(P_DBG, 2, "TEMP", RO, 16, owner="#322", doc="external I2C sensor"),
    r(P_DBG, 3, "USERCODE", RO, 32, owner="#322", doc="EFB WISHBONE"),
    r(P_DBG, 4, "IDENT", RO, 32, owner="#322", doc="aw2_gateware ident 'AW2G'"),
    r(P_DBG, 5, "DBG_WR", RO, 16, owner="#322", doc="aw2_gateware ring pair write address"),
]

WINDOWS = [
    Window(0x0000, 0x1000, "POOL", "RO", "#325", "capture pool as a bit-packed 32-bit word stream (18-bit pool words, MSB first)"),
    Window(0x2000, 0x0800, "AWG_MEM", "WO", "#322", "AWG sample table; streamed write (WRITE_STREAM, reserved)"),
]


# aw2_gateware (SPI-v2) byte addresses; merge path in docs/hantek/fpga-spi-v3.md
V2 = {
    "CAP_STATUS": "0x1C00", "CAP_CTRL": "0x1C01 arm, 0x1C08 force", "CAP_TRIG_PTR": "0x1C04 wp_trig",
    "TRIG_CFG": "0x1C10 edge", "TRIG_LEVEL": "0x1C11", "TRIG_HYST": "0x1C12", "CAP_POST": "0x1C18",
    "CH1_ACQ_CFG": "0x1C14 log2 decim (global)", "FE_CH1": "0x1D00", "FE_CH2": "0x1D01", "FE_DIV": "0x1D02",
    "FE_CFG": "0x1D03", "FE_RAW1": "0x1D04", "FE_RAW2": "0x1D05", "FE_OFFS1": "0x1D10-11", "FE_OFFS2": "0x1D12-13",
    "FE_FAST": "0x1D20", "VERSION": "0x1F08", "CLK_STATUS": "0x1F09 PLL lock", "IDENT": "0x1F10",
    "DBG_WR": "0x1F28", "ILV_OFFS": "0x1F04 measured offset",
}
TABLE = [replace(x, v2=V2.get(x.name, "")) for x in TABLE]


def by_name():
    return {x.name: x for x in TABLE}


def check():
    seen = {}
    for x in TABLE:
        assert x.addr not in seen, f"duplicate address {x.addr:#06x}: {x.name} / {seen[x.addr]}"
        seen[x.addr] = x.name
        assert x.width <= 32
        for w in WINDOWS:
            assert not (w.base <= x.addr < w.base + w.words), f"{x.name} inside window {w.name}"
    for w in WINDOWS:
        assert w.words & (w.words - 1) == 0 and w.base % w.words == 0, f"{w.name}: size must be a power of two, base aligned"
    for i, a in enumerate(WINDOWS):
        for b in WINDOWS[i + 1:]:
            assert a.base + a.words <= b.base or b.base + b.words <= a.base, f"windows {a.name}/{b.name} overlap"
    return True


def md():
    out = ["| Addr | Name | Acc | Bits | Impl | Owner | v2 address | Note |", "|---|---|---|---|---|---|---|---|"]
    for x in sorted(TABLE, key=lambda x: x.addr):
        out.append(f"| `0x{x.addr:04X}` | {x.name} | {x.access} | {x.width} | {'yes' if x.impl else 'reserved'} | {x.owner} | {x.v2} | {x.doc} |")
    out += ["", "| Window | Base | Words | Acc | Owner | Note |", "|---|---|---|---|---|---|"]
    for w in WINDOWS:
        out.append(f"| {w.name} | `0x{w.base:04X}` | {w.words} | {w.access} | {w.owner} | {w.doc} |")
    return "\n".join(out)


if __name__ == "__main__":
    check()
    if "--md" in sys.argv:
        print(md())
