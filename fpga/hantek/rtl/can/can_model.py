"""CAN reference model (ISO 11898-1 classical CAN): frame builder with CRC-15 and bit stuffing, error injection,
and the expected record words of the CAN image (docs/hantek/fpga-can.md). Pure Python, used by the sims and the bench.
Bit values are logical: 0 = dominant, 1 = recessive.
"""
CRC15_POLY = 0x4599
REC_WORDS = 11
RATES = (1_000_000, 500_000, 250_000, 125_000)     # rate index 0..3
PERIOD_UNITS = (125, 250, 500, 1000)               # bit time in 8 ns units

# record flag bits (word 0)
F_EXT, F_RTR, F_DLC, F_CRC, F_STUFF, F_FORM, F_ACK, F_FD, F_RI, F_LOST, F_LOCK, F_VALID = 0, 1, 2, 6, 7, 8, 9, 10, 11, 13, 14, 15


def crc15(bits):
    crc = 0
    for b in bits:
        inv = ((crc >> 14) & 1) ^ b
        crc = (crc << 1) & 0x7FFF
        if inv:
            crc ^= CRC15_POLY
    return crc


def stuff(bits):
    out, last, run = [], None, 0
    for b in bits:
        out.append(b)
        run = run + 1 if b == last else 1
        last = b
        if run == 5:
            out.append(1 - b)
            last, run = 1 - b, 1
    return out


def frame_bits(ident, data=b"", ext=False, rtr=False, dlc=None, ack=True, bad_crc=False, stuff_err_at=None,
               form_err="", fd=False):
    """On-wire bits SOF..EOF (no idle). dlc defaults to len(data); rtr frames carry no data.
    ack: ACK slot dominant. bad_crc: flip a CRC bit. stuff_err_at: after stuffing, replace the stuff bit n (0-based)
    by a non-stuff bit. form_err: 'crcd' | 'ackd' | 'eof3' dominant in that bit. fd: FDF recessive (no data modelled)."""
    dlc = len(data) if dlc is None else dlc
    nbytes = 0 if rtr else min(dlc, 8)
    assert len(data) >= nbytes
    seq = [0]
    if ext:
        seq += [(ident >> i) & 1 for i in range(28, 17, -1)] + [1, 1]            # ID[28:18], SRR, IDE
        seq += [(ident >> i) & 1 for i in range(17, -1, -1)] + [int(rtr), 1 if fd else 0, 0]   # ID[17:0], RTR, r1(FDF), r0
    else:
        seq += [(ident >> i) & 1 for i in range(10, -1, -1)] + [int(rtr), 0, 1 if fd else 0]   # ID, RTR, IDE, r0(FDF)
    seq += [(dlc >> i) & 1 for i in range(3, -1, -1)]
    if fd:
        return stuff(seq) + [1] * 11
    for byte in data[:nbytes]:
        seq += [(byte >> i) & 1 for i in range(7, -1, -1)]
    crc = crc15(seq)
    crc_bits = [(crc >> i) & 1 for i in range(14, -1, -1)]
    if bad_crc:
        crc_bits[3] ^= 1
    wire = stuff(seq + crc_bits)
    if stuff_err_at is not None:
        # break the n-th stuff bit: find stuff-bit positions again and flip it
        pos, last, run, n = [], None, 0, 0
        for i, b in enumerate(wire):
            if run == 5:
                pos.append(i)
                last, run = b, 1
                continue
            run = run + 1 if b == last else 1
            last = b
        wire[pos[stuff_err_at]] ^= 1
    crcd = 0 if form_err == "crcd" else 1
    ackd = 0 if form_err == "ackd" else 1
    eof = [1] * 7
    if form_err == "eof3":
        eof[2] = 0
    return wire + [crcd, 0 if ack else 1, ackd] + eof


def expected_record(ident, data=b"", ext=False, rtr=False, dlc=None, ack=True, bad_crc=False, ri=0, ts=0, lost=False,
                    locked=True, fd=False, form=False, stuff_err=False):
    """Words 0..11 the FPGA stores for a frame (only the fields the sims compare)."""
    dlc = len(data) if dlc is None else dlc
    n = 0 if rtr else min(dlc, 8)
    w0 = (int(ext) << F_EXT | int(rtr) << F_RTR | dlc << F_DLC | int(bad_crc) << F_CRC | int(stuff_err) << F_STUFF
          | int(form) << F_FORM | int(not ack) << F_ACK | int(fd) << F_FD | ri << F_RI | int(lost) << F_LOST
          | int(locked) << F_LOCK | 1 << F_VALID)
    d = bytes(8 - n) + bytes(data[:n])      # right-aligned: byte i of n at 8 - n + i
    return [w0, ident & 0xFFFF, ident >> 16, ts & 0xFFFF, ts >> 16] + [d[2 * i] | d[2 * i + 1] << 8 for i in range(4)]


def wave_units(bits, rate_idx, idle_bits=0):
    """Bit list -> list of (level, units) runs; 8 ns units; recessive idle before."""
    p = PERIOD_UNITS[rate_idx]
    seq = [1] * idle_bits + list(bits)
    runs = []
    for b in seq:
        if runs and runs[-1][0] == b:
            runs[-1][1] += p
        else:
            runs.append([b, p])
    return runs


def can_levels(bit, kind="diff"):
    """Nominal ISO 11898-2 levels in volts: (CAN-H, CAN-L). Recessive 2.5/2.5, dominant 3.5/1.5."""
    return (2.5, 2.5) if bit else (3.5, 1.5)


def unpack_record(words):
    """Words 0..10 of a FIFO record -> (bits, info). Bits are the stored destuffed bits, SOF first."""
    w0 = words[0]
    nb = w0 & 0xFF
    info = dict(nbits=nb, viol_dom=w0 >> 8 & 1, overlong=w0 >> 9 & 1, lost=w0 >> 10 & 1, rate=w0 >> 11 & 3, valid=w0 >> 15,
                ts=words[1] | words[2] << 16)
    bits = []
    for i in range(nb):
        w = words[3 + i // 16]
        if i // 16 == (nb - 1) // 16 and nb % 16:       # last, partial word: bits sit in the top
            w >>= 16 - nb % 16
        bits.append(w >> (i % 16) & 1)
    return bits, info


def parse_bits(bits, viol_dom=0):
    """Field parse of destuffed bits (what code/lib/src/can_parse.c does): dict with ext, rtr, id, dlc, data and error flags."""
    r = dict(ok=False, ext=0, rtr=0, id=0, dlc=0, data=b"", crc_err=0, form_err=0, ack_err=0, stuff_err=0, fd=0, short=0)
    pos = [0]

    def take(n):
        if pos[0] + n > len(bits):
            raise IndexError
        v = 0
        for _ in range(n):
            v = v << 1 | bits[pos[0]]
            pos[0] += 1
        return v
    try:
        if take(1) != 0:
            r["form_err"] = 1
            return r
        idh = take(11)
        b1 = take(1)
        ide = take(1)
        if ide:
            idl = take(18)
            rtr = take(1)
            r["id"] = idh << 18 | idl
            take(1)                                 # r1 (FDF position): recessive = FD
            if bits[pos[0] - 1]:
                r["fd"] = 1
                return r
            take(1)
            r["ext"] = 1
        else:
            rtr = b1
            r["id"] = idh
            if take(1):                             # r0 position of a standard frame = FDF
                r["fd"] = 1
                return r
        r["rtr"] = rtr
        dlc = take(4)
        r["dlc"] = dlc
        n = 0 if rtr else min(dlc, 8)
        data = bytes(take(8) for _ in range(n))
        r["data"] = data
        crc_end = pos[0] + 15
        crc_bits = bits[:crc_end]
        if crc_end > len(bits):
            r["short"] = 1
            return r
        r["crc_err"] = int(crc15(crc_bits) != 0)    # CRC over SOF..CRC field is zero when it matches
        pos[0] = crc_end
        if take(1) != 1:
            r["form_err"] = 1
        if take(1) != 0:
            r["ack_err"] = 1
        if take(1) != 1:
            r["form_err"] = 1
        # EOF bits stored before the violation must be recessive
        if any(b == 0 for b in bits[pos[0]:]):
            r["form_err"] = 1
    except IndexError:
        r["short"] = 1
    r["stuff_err"] = int(viol_dom)
    r["ok"] = not (r["crc_err"] or r["form_err"] or r["short"] or r["stuff_err"])
    return r
