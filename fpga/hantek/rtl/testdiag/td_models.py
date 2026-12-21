"""Test & Diag: pure-Python reference models of each block (the sims compare against these)."""


def pack_value(a, b, ev):
    """18-bit capture value: [7:0] A (earlier sample), [15:8] B, [16] clip (A or B at 0x00/0xFF), [17] event."""
    clip = int(a in (0, 255) or b in (0, 255))
    return a | b << 8 | clip << 16 | (ev & 1) << 17


def unpack_value(v):
    return {"a": v & 0xFF, "b": v >> 8 & 0xFF, "clip": v >> 16 & 1, "ev": v >> 17 & 1}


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


# AWG entry: [11:0] value, [13:12] opcode, [17:14] exponent n (count = 2**n ticks)
HOLD, RAMP, JUMP, END = range(4)


def awg_entry(op, value, n=0):
    return value & 0xFFF | op << 12 | n << 14


def awg_model(entries, start=0, dc=0x800, max_ticks=100000):
    """Output value per tick. HOLD: value for 2**n ticks. RAMP: linear from the previous end value, equal to
    the target when the entry ends (Q15 acc += delta << (15 - n) per tick, exact, output acc >> 15).
    JUMP: value[8:0] = target entry, 2**n total passes (value[11] = forever), 1 tick hold. END: output value, stop."""
    out = []
    pc = start
    end_v = dc
    loop_act, loop_rem = False, 0
    while len(out) < max_ticks:
        e = entries[pc]
        v, op, n = e & 0xFFF, e >> 12 & 3, e >> 14 & 15
        if op == HOLD:
            out += [v] * (1 << n)
            end_v = v
            pc += 1
        elif op == RAMP:
            step = (v - end_v) << (15 - n)
            acc = end_v << 15
            for _ in range(1 << n):
                out.append(acc >> 15)
                acc += step
            end_v = v
            pc += 1
        elif op == JUMP:
            out.append(end_v)
            if v & 0x800:
                taken = True
            else:
                rem = loop_rem if loop_act else (1 << n) - 1
                taken = rem != 0
                loop_rem = rem - 1 if taken else 0
                loop_act = taken
            pc = (v & 0x1FF) if taken else pc + 1
        else:
            out.append(v)
            return out, True
    return out, False


def meter_model(xs, thr_lo, thr_hi):
    """(count, sum, sumsq, min, max, rising crossings of the Schmitt thr_lo/thr_hi)."""
    st = 0
    cross = 0
    for x in xs:
        if st == 0 and x >= thr_hi:
            st, cross = 1, cross + 1
        elif st == 1 and x <= thr_lo:
            st = 0
    return len(xs), sum(xs), sum(x * x for x in xs), min(xs), max(xs), cross


def stream_byte(pattern, i, seed=0x5A):
    """Byte i of a test stream. 0 PRBS8 (x^8+x^6+x^5+x^4+1, period 255), 1 and 3 incrementing, 2 alternate 55/AA."""
    if pattern == 0:
        s = seed or 1
        for _ in range(i):
            fb = (s >> 7 ^ s >> 5 ^ s >> 4 ^ s >> 3) & 1
            s = (s << 1 | fb) & 0xFF
        return s
    if pattern in (1, 3):
        return (seed + i) & 0xFF
    if pattern == 2:
        return 0x55 if (seed + i) % 2 == 0 else 0xAA
    return seed


def tx_frame(pattern, n, seq, sync=0xA5, seed=0x5A):
    """Frame of n bytes: n-2 pattern bytes, then [seq][sync]."""
    return [stream_byte(pattern, i, seed) for i in range(n - 2)] + [seq & 0xFF, sync]


def stream(pattern, n, seed=0x5A):
    s = seed or 1
    out = []
    for i in range(n):
        out.append(s if pattern == 0 else stream_byte(pattern, i, seed))
        fb = (s >> 7 ^ s >> 5 ^ s >> 4 ^ s >> 3) & 1
        s = (s << 1 | fb) & 0xFF
    return out
