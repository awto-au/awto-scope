#!/usr/bin/env python3
"""CPU-side decode of a region slot (reference for the MCU): ring order, trigger position."""


def ring_words(mem, hdr, dstart, dlen, raw=True):
    """Slot data words oldest first. Raw: whole 4-word groups only (the partial group at the write pointer
    and the group it overwrote are dropped); digital words are self-contained."""
    ring = [mem[dstart + i] for i in range(dlen)]
    e = hdr["end_wp"] - dstart
    if not hdr["wrapped"]:
        return ring[:e & ~3 if raw else e]
    if not raw:
        return ring[e:] + ring[:e]
    start = (e + 3) & ~3
    stop = e & ~3
    return ring[start:] + ring[:stop]


def raw_trigger_pos(hdr, dstart, dlen, nwords):
    """Raw: index of the trigger sample in the decoded (oldest-first) stream, or None if overwritten."""
    off = (hdr["trig_wp"] - dstart) & ~3
    e = hdr["end_wp"] - dstart
    start = ((e + 3) & ~3) % dlen if hdr["wrapped"] else 0
    pos = (off - start) % dlen
    if pos >= nwords:
        return None
    return pos // 4 * 9 + hdr["trig_off"]


def dig_trigger_pos(hdr, words, dstart, partial=0):
    """Digital: trigger bit index in the decoded stream (unwrapped slot)."""
    import dig_enc
    j = hdr["trig_wp"] - dstart
    if j >= len(words):
        return None
    return sum(dig_enc.word_len(w) for w in words[:j]) + hdr["trig_off"]
