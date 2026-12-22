#!/usr/bin/env python3
"""Pre-load lint for the Diamond-built aw2 image (Hantek 2D82, LCMXO2-1200HC).

Fails (exit 1) unless:
  - bitgen report: SLAVE_SPI_PORT=ENABLE, MASTER_SPI_PORT=DISABLE, CONFIGURATION=CFG
  - .prf SYSCONFIG agrees with the report; the .bit is the one the report names
  - stream: preamble found, VERIFY_ID = 0x012BA043, USERCODE as expected, <= 2175 pages (16 B)
  - every used pin is in the V07 iomap, every output pin is an iomap output,
    none of the reserved pins (11-26, power) are used; SPI pads 31/32/49 required (EFB user SPI)
SLAVE_SPI_PORT is read from Diamond's own bitgen report, not decoded from the bit.
  - every pad is a port in aw2_pins.py on its table pin; pin 2 is an output only through a tri-state buffer (OBZ)
Usage: lint_aw2_bitstream.py --iomap V07.iomap.tsv --impl DIR [--emit-load-bin OUT.bit]  (OUT = whole .bit, header included)
Log: tmp/logs/lint_aw2_bitstream.log (under the repo root)
"""
import argparse
import logging
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "diamond" / "aw2"))
import aw2_pins  # noqa: E402
PAGE_BYTES = 16
MAX_PAGES = 2175
IDCODE = bytes.fromhex("012ba043")
PREAMBLE = bytes.fromhex("ffffbdb3")
RESERVED_PINS = set(range(11, 27)) | {44, 46, 47, 48, 50}
SPI_PADS = {"spi_sck": 31, "spi_miso": 32, "spi_mosi": 49}  # EFB user SPI, hard-wired to the sysCONFIG SPI pins
PLL_REF_PINS = {1}  # iomap conn=hardip, input only


def repo_root() -> Path:
    if os.environ.get("AWTO_SCOPE_REPO"):
        return Path(os.environ["AWTO_SCOPE_REPO"])
    r = subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    return Path(r.stdout.strip()) if r.returncode == 0 else HERE.parents[2]


def load_iomap(path: Path) -> dict:
    rows = {}
    for line in path.read_text().splitlines()[1:]:
        f = line.split("\t")
        if len(f) >= 5 and f[0].isdigit():
            rows[int(f[0])] = {"dir": f[4], "conn": f[5] if len(f) > 5 else ""}
    return rows


def parse_pad(path: Path) -> dict:
    """port -> (pin, direction) from the 'Pinout by Port Name' table."""
    pins = {}
    sect = False
    for line in path.read_text().splitlines():
        if line.startswith("Pinout by Port Name"):
            sect = True
            continue
        if sect and line.startswith("Vccio"):
            break
        m = re.match(r"\|\s*(\S+)\s*\|\s*(\d+)/\d+\s*\|\s*(\w+?)_(IN|OUT|BIDI)\w*\s*\|", line)
        if sect and m:
            pins[m.group(1)] = (int(m.group(2)), m.group(4))
    return pins


def bgn_setting(text: str, key: str):
    m = re.search(rf"\|\s*{key}\s*\|\s*(\w+)\**\s*\|", text)
    return m.group(1) if m else None


# pad sites of the EFB/config pins (tile, site letter): 27, 31, 32, 49, 48
CFG_PAD_SITES = {"PB4": "C", "PB6": "CD", "PB20": "D", "PB18": "D"}
IGNORE_ENUM = ("PULLMODE", "SLEWRATE", "OPENDRAIN", "CLAMP", "DRIVE")  # electrical, not mux/polarity


def tile_enums(path: Path) -> dict:
    """tile -> set of 'enum:' lines from an ecpunpack .config."""
    out, cur = {}, None
    for line in path.read_text().splitlines():
        if line.startswith(".tile"):
            cur = line.split()[1].split(":")[0]
            out.setdefault(cur, set())
        elif cur and line.startswith("enum:"):
            out[cur].add(line)
    return out


def pad_mux_diff(ref: Path, got: Path) -> list:
    """IOLOGIC/PIO mux enums (TSMUX, INMUX, OUTMUX, BASE_TYPE...) of the config pads and SYSCONFIG vs the reference."""
    r, g = tile_enums(ref), tile_enums(got)
    diffs = []
    for tile, sites in CFG_PAD_SITES.items():
        for side, a, b in (("ref", r.get(tile, set()), g.get(tile, set())), ("got", g.get(tile, set()), r.get(tile, set()))):
            for l in sorted(a - b):
                name = l.split()[1]
                m = name.split(".")
                sel = m[0][-1] if m[0].startswith(("PIO", "IOLOGIC")) else ""
                if any(k in name for k in IGNORE_ENUM) or (sel and sel not in sites):
                    continue
                diffs.append(f"{tile} {side}-only {l}")
    for side, a, b in (("ref", r.get("PT5", set()), g.get("PT5", set())), ("got", g.get("PT5", set()), r.get("PT5", set()))):
        diffs += [f"PT5 {side}-only {l}" for l in sorted(a - b) if "SYSCONFIG" in l]
    return diffs


def check_pads(check, pad, iomap_path, impl):
    iomap = load_iomap(iomap_path)
    for port, (pin, d) in sorted(pad.items(), key=lambda kv: kv[1][0]):
        if port in SPI_PADS:
            check(SPI_PADS[port] == pin and d == "BIDI" and pin in iomap and iomap[pin]["conn"] == "hardip",
                  f"pin {pin:>2} {port:<10} {d:<4} EFB user SPI pad (iomap hardip)")
            continue
        ok = pin in iomap and pin not in RESERVED_PINS and (iomap[pin]["conn"] != "hardip" or (pin in PLL_REF_PINS and d == "IN"))
        if d in ("OUT", "BIDI"):
            ok = ok and iomap[pin]["dir"] == "out"
        check(ok, f"pin {pin:>2} {port:<10} {d:<4} (iomap dir {iomap.get(pin, {}).get('dir', '-')})")
    check(len(pad) > 0, f"{len(pad)} pad rows parsed")
    table = {p[0]: p[1] for p in aw2_pins.PINS} | {k: v[0] for k, v in aw2_pins.SPI_PADS.items()}
    for port, (pin, d) in sorted(pad.items(), key=lambda kv: kv[1][0]):
        check(table.get(port) == pin, f"pad {port} on pin {pin} matches aw2_pins.py (table {table.get(port)})")
    prim = Path(impl) / "aw2_top_prim.v"
    tri = prim.exists() and re.search(r"\bOBZ\s+pwm_ch2_pad\b", prim.read_text()) is not None
    check(tri or not any(pin == 2 and d in ("OUT", "BIDI") for pin, d in pad.values()),
          "pin 2 high-Z until enabled: OBZ tri-state buffer (awto-2000#27)")
    check(set(SPI_PADS) <= set(pad), "EFB SPI SCK/MISO/MOSI pads present (SPISCKI/MISOI/MOSII must not be tied off)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref-config", type=Path, help="ecpunpack .config of the reference image (private path only)")
    ap.add_argument("--got-config", type=Path, help="ecpunpack .config of this build (0x72 stripped)")
    ap.add_argument("--iomap", required=True, type=Path)
    ap.add_argument("--impl", required=True, type=Path, help="Diamond implementation dir")
    ap.add_argument("--usercode", default="AW2G")
    ap.add_argument("--emit-load-bin", type=Path, help="write the WHOLE Diamond .bit (header included) for SSPI load")
    a = ap.parse_args()

    log_path = repo_root() / "tmp" / "logs" / "lint_aw2_bitstream.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(level=logging.INFO, format="%(message)s",
                        handlers=[logging.FileHandler(log_path, mode="w"), logging.StreamHandler()])
    log = logging.getLogger("lint")
    fails = []

    def check(ok: bool, msg: str):
        log.info("%s  %s", "PASS" if ok else "FAIL", msg)
        if not ok:
            fails.append(msg)

    bits = sorted(a.impl.glob("*.bit"))
    check(len(bits) == 1, f"exactly one .bit in {a.impl}")
    if not bits:
        return 1
    bit = bits[0]
    stem = bit.stem
    bgn = (a.impl / f"{stem}.bgn").read_text()
    prf = (a.impl / f"{stem}.prf").read_text()
    pad = parse_pad(a.impl / f"{stem}.pad")

    check(f'Saving bit stream in "{bit.name}"' in bgn, "bitgen report names this .bit")
    for key, want in (("SLAVE_SPI_PORT", "ENABLE"), ("MASTER_SPI_PORT", "DISABLE"), ("CONFIGURATION", "CFG")):
        got = bgn_setting(bgn, key)
        check(got == want, f"bgn {key} = {got} (want {want})")
        m = re.search(rf"{key}=(\w+)", prf)
        check(m is not None and m.group(1) == want, f"prf SYSCONFIG {key} = {m.group(1) if m else None}")
    check("DRC detected 0 errors" in bgn, "bitgen DRC clean")

    data = bit.read_bytes()
    i = data.find(PREAMBLE)
    check(i > 0, "bitstream preamble FFFFBDB3 found")
    stream = data[i:] if i > 0 else b""
    pages = -(-len(stream) // PAGE_BYTES)
    check(pages <= MAX_PAGES, f"stream {len(stream)} B = {pages} pages (max {MAX_PAGES})")
    check(b"\xe2\x00\x00\x00" + IDCODE in stream, "VERIFY_ID = 0x012BA043 (LCMXO2-1200)")
    uc = a.usercode.encode("latin-1")
    check(b"\xc2\x80\x00\x00" + uc in stream, f"USERCODE = {uc.hex()}")
    check(b"LCMXO2-1200HC" in data[:i], "header part is LCMXO2-1200HC")

    check_pads(check, pad, a.iomap, a.impl)

    if a.ref_config and a.got_config:
        d = pad_mux_diff(a.ref_config, a.got_config)
        for x in d:
            log.info("DIFF  %s", x)
        check(not d, "config-pad mux enums (TSMUX/INMUX/OUTMUX/BASE_TYPE) + SYSCONFIG match the reference")

    if a.emit_load_bin and not fails:
        a.emit_load_bin.write_bytes(data)  # a stream cut to the preamble aborts with BSE ABRT
        log.info("wrote %s (%d B, whole .bit)", a.emit_load_bin, len(data))
    log.info("RESULT: %s", "FAIL (%d)" % len(fails) if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
