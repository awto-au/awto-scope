"""Test & Diag: pure-Python reference models of each block (the sims compare against these)."""


def pack_value(a, b, ev):
    """18-bit capture value: [7:0] A (earlier sample), [15:8] B, [16] 0 (clip is computed by the MCU), [17] event."""
    return a | b << 8 | (ev & 1) << 17


def unpack_value(v):
    return {"a": v & 0xFF, "b": v >> 8 & 0xFF, "ev": v >> 17 & 1}


def word_bytes(lanes):
    """72-bit word (lane 0 in the low bits) -> 9 bytes, byte 0 = bits 7:0."""
    w = sum(v << (18 * i) for i, v in enumerate(lanes))
    return [w >> (8 * i) & 0xFF for i in range(9)]


def capture_words(vals, depth=512, once=False):
    """Words in memory after len(vals) clocks: list of 4-lane lists (None = never written). Also returns wp."""
    mem = [[None] * 4 for _ in range(depth)]
    wp = 0
    full = False
    for i, v in enumerate(vals):
        if full:
            break
        mem[wp][i % 4] = v
        if i % 4 == 3:
            wp += 1
            if wp == depth:
                if once:
                    full = True
                    wp = depth
                else:
                    wp = 0
    return mem, wp, full


def awg_ticks(samples, div, n_out):
    """DAC value on each of n_out consecutive bus clocks, from the first tick: sample k is held for div + 1 clocks, loop at len."""
    out = []
    i = 0
    while len(out) < n_out:
        out += [samples[i % len(samples)]] * (div + 1)
        i += 1
    return out[:n_out]
