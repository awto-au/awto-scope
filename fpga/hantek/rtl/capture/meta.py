#!/usr/bin/env python3
"""Per-capture metadata header: field layout, packer, CRC-16 (awto-2000#325, part of #316).

- 12 words x 18 b at the start of every slot. Words 0..10 carry the fields (LSB first, FIELDS order,
  unused bits 0); word 11 [15:0] = CRC-16/CCITT-FALSE over words 0..10, each word MSB first.
- Fields come from config registers (static while armed) or are latched by the region (events).
- Trigger sample index (stream order, decoded from the stored words) = start of the word at trig_wp + trig_off.
  Raw: the word is the group start (trig_wp & ~3) and trig_off = sample index in the group (stream index = group * 9 + trig_off).
Self-check: python3 meta.py  (log <repo>/tmp/logs/capture_meta.log)
"""
import random
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_meta.log"

HDR_WORDS = 12
DATA_WORDS = 11
FMT = 1
ENC_RAW, ENC_DIG = 0, 1
POLY, INIT = 0x1021, 0xFFFF

FIELDS = [               # (name, bits)
    ("fmt", 4),          # header format version
    ("ch", 1),
    ("enc", 2),          # ENC_RAW / ENC_DIG
    ("dmode", 2),        # decimator mode (decim.py)
    ("il", 1),           # channel is two interleaved ADCs
    ("roll", 1),
    ("tv", 1),           # 1 = a trigger fired; 0 = stopped without one, trig_* = 0 and ts = stop point
    ("real", 1),         # 1 = edge trigger; 0 = force / AUTO (#323 trig_real)
    ("wrapped", 1),      # ring wrapped in this slot (oldest data = end_wp), else oldest = slot data start
    ("overrun", 1),      # roll: unread words were overwritten
    ("adrop", 1),        # write arbiter dropped words
    ("lost", 8),         # words lost (overrun + arbiter), saturating
    ("partial", 5),      # digital: last word is a partial LIT of this many samples (0 = none)
    ("rate_sel", 4),     # ADC clock ladder index (#324)
    ("n_m1", 24),        # decimator window - 1
    ("shift", 5),        # decimator shift
    ("seg_idx", 8),
    ("nseg_m1", 8),
    ("trig_wp", 12),     # pool word address of the write pointer at the trigger
    ("trig_off", 16),    # raw: sample index in the group; digital: offset in the word (RUN: samples, LIT: bit)
    ("trig_phase", 24),  # raw-sample index inside the decimation window (trigger engine)
    ("end_wp", 12),      # write pointer when the slot closed
    ("ts", 40),          # timebase ticks at the trigger (stop point when tv = 0)
]
OFFS = {}
_o = 0
for _n, _w in FIELDS:
    OFFS[_n] = (_o, _w)
    _o += _w
BITS_USED = _o
assert BITS_USED <= DATA_WORDS * 18


def pack(f):
    v = 0
    for n, (o, w) in OFFS.items():
        x = f.get(n, 0)
        assert 0 <= x < (1 << w), (n, x)
        v |= x << o
    return v


def unpack(v):
    return {n: (v >> o) & ((1 << w) - 1) for n, (o, w) in OFFS.items()}


def crc_step(c, bit):
    top = (c >> 15) & 1
    c = (c << 1) & 0xFFFF
    return c ^ POLY if top ^ bit else c


def crc_word(c, w):
    for i in range(17, -1, -1):
        c = crc_step(c, (w >> i) & 1)
    return c


def crc_words(ws):
    c = INIT
    for w in ws:
        c = crc_word(c, w)
    return c


def header_words(f):
    v = pack(f)
    ws = [(v >> (18 * i)) & 0x3FFFF for i in range(DATA_WORDS)]
    return ws + [crc_words(ws)]


def check_header(ws):
    return len(ws) == HDR_WORDS and ws[11] == crc_words(ws[:11]) and (ws[11] >> 16) == 0


def parse_header(ws):
    assert check_header(ws), "header CRC mismatch"
    return unpack(sum(w << (18 * i) for i, w in enumerate(ws[:DATA_WORDS])))


def crc_matrix():
    """18-bit parallel update as GF(2) masks: new_crc[j] = parity(state & ms[j]) ^ parity(word & mw[j])."""
    ms, mw = [0] * 16, [0] * 16
    for i in range(16):
        out = crc_word(1 << i, 0) ^ crc_word(0, 0)
        for j in range(16):
            ms[j] |= ((out >> j) & 1) << i
    for i in range(18):
        out = crc_word(0, 1 << i)
        for j in range(16):
            mw[j] |= ((out >> j) & 1) << i
    return ms, mw


def main():
    lines, ok = [], True
    # CRC-16/CCITT-FALSE check value over bytes "123456789" = 0x29B1
    c = INIT
    for b in b"123456789":
        for i in range(7, -1, -1):
            c = crc_step(c, (b >> i) & 1)
    r = c == 0x29B1
    ok &= r
    lines.append(f"crc16 ccitt-false check value 0x{c:04X} {'PASS' if r else 'FAIL'}")
    rng = random.Random(325)
    f = {n: rng.getrandbits(w) for n, (o, w) in OFFS.items()}
    ws = header_words(f)
    r = parse_header(ws) == f
    ok &= r
    lines.append(f"pack/unpack round trip, {BITS_USED} of {DATA_WORDS * 18} bits used: {'PASS' if r else 'FAIL'}")
    # every single-bit flip in words 0..11 (CRC word included) is detected
    miss = 0
    for w in range(HDR_WORDS):
        for b in range(18 if w < 11 else 16):
            bad = list(ws)
            bad[w] ^= 1 << b
            miss += check_header(bad)
    ok &= miss == 0
    lines.append(f"single-bit flips undetected: {miss} of {11 * 18 + 16} {'PASS' if not miss else 'FAIL'}")
    # parallel matrix == serial
    ms, mw = crc_matrix()
    par = lambda x: bin(x).count("1") & 1
    r = True
    for _ in range(200):
        s, w = rng.getrandbits(16), rng.getrandbits(18)
        want = crc_word(s, w)
        got = sum((par(s & ms[j]) ^ par(w & mw[j])) << j for j in range(16))
        r &= want == got
    ok &= r
    lines.append(f"18-bit parallel CRC matrix == serial: {'PASS' if r else 'FAIL'}")
    lines.append("ALL PASS" if ok else "FAILURES")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
