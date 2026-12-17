#!/usr/bin/env python3
"""EBR pool allocation between channels and modes (awto-2000#325, #316): CPU-side planner + capacity table.

- Pool = linear word space, 512 words x 18 b per EBR. The write port addresses it linearly and the read mux picks the
  block from addr[11:9], so a region may start anywhere (multiple of 4) and span any number of EBR.
- Per channel: `base`, `nseg`, `stride` (slot = 12 header words + dlen data words, multiples of 4), written to Region.
- AWG table (optional): takes the top EBR; the capture pool is then blocks 0..5.
Self-check + table: python3 pool_alloc.py  (log <repo>/tmp/logs/capture_pool_alloc.log)
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
LOG = ROOT / "tmp" / "logs" / "capture_pool_alloc.log"
EBR_WORDS = 512
HDR = 12


def pool_words(awg=False):
    return (6 if awg else 7) * EBR_WORDS


def plan(chans, awg=False):
    """chans: list of (kind, nseg, weight). Returns per channel dict(base, stride, dlen, nseg, words, kind)."""
    total = pool_words(awg)
    wsum = sum(w for _, _, w in chans)
    out, base = [], 0
    for i, (kind, nseg, w) in enumerate(chans):
        share = total - base if i == len(chans) - 1 else total * w // wsum
        stride = (share // nseg) & ~3
        assert stride > HDR + 4, "slot too small"
        out.append(dict(kind=kind, nseg=nseg, base=base, stride=stride, dlen=stride - HDR, words=nseg * stride))
        base += nseg * stride
    assert base <= total
    return out


def samples(ch):
    """Raw: exact samples per slot. Digital: worst-case floor (3 words per 34 samples)."""
    d = ch["dlen"]
    return d // 4 * 9 if ch["kind"] == "raw" else d * 34 // 3


def check(plans, awg):
    spans = sorted((c["base"], c["base"] + c["words"]) for c in plans)
    assert all(b <= pool_words(awg) for _, b in spans)
    assert all(spans[i][1] <= spans[i + 1][0] for i in range(len(spans) - 1)), "regions overlap"
    for c in plans:
        assert c["base"] % 4 == 0 and c["stride"] % 4 == 0 and c["dlen"] % 4 == 0


SCEN = [
    ("1 ch raw, single capture", [("raw", 1, 1)], False),
    ("1 ch raw, 16 segments", [("raw", 16, 1)], False),
    ("1 ch raw, 64 segments", [("raw", 64, 1)], False),
    ("1 ch raw, roll", [("raw", 1, 1)], False),
    ("1 ch digital, single capture", [("dig", 1, 1)], False),
    ("2 ch raw, equal split", [("raw", 1, 1), ("raw", 1, 1)], False),
    ("2 ch raw, 3 : 1 split", [("raw", 1, 3), ("raw", 1, 1)], False),
    ("2 ch raw, 8 segments each", [("raw", 8, 1), ("raw", 8, 1)], False),
    ("ch A raw 3/4 + ch B digital 1/4", [("raw", 1, 3), ("dig", 1, 1)], False),
    ("2 ch digital, equal split", [("dig", 1, 1), ("dig", 1, 1)], False),
    ("2 ch raw, AWG table (6 EBR)", [("raw", 1, 1), ("raw", 1, 1)], True),
    ("1 ch raw, AWG table (6 EBR)", [("raw", 1, 1)], True),
]


def main():
    lines = ["| scenario | pool words | ch | base | nseg | stride | dlen | samples per slot |",
             "|---|---|---|---|---|---|---|---|"]
    for name, chans, awg in SCEN:
        plans = plan(chans, awg)
        check(plans, awg)
        for i, c in enumerate(plans):
            n = samples(c)
            lines.append(f"| {name if i == 0 else ''} | {pool_words(awg) if i == 0 else ''} | {'AB'[i]} {c['kind']} | "
                         f"{c['base']} | {c['nseg']} | {c['stride']} | {c['dlen']} | "
                         f"{n}{'' if c['kind'] == 'raw' else '+'} |")
    lines.append("")
    lines.append("Header overhead: 12 words per slot. Digital samples per slot is a worst-case floor "
                 "(a RUN word covers up to 65535 samples).")
    lines.append("ALL PASS (regions in range, 4-word aligned, no overlap)")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
