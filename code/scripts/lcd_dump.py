#!/usr/bin/env python3
"""Screenshot the 2D82 LCD: send `lcd dump` on a shell port, write a 24-bit BMP.

- Firmware reads the panel GRAM back (no framebuffer): see `lcd dump` in a2k_board/src/lcd_shell.c.
- Lines `LCDD <y> <x> <RGB565 hex>`, ended by `LCDD END <crc32>`; a CRC mismatch retries.
- Usage: code/scripts/lcd_dump.py --port /dev/ttyACM4 [--out shot.bmp] [--rect x y w h]
- Log: tmp/logs/lcd_dump.log; default output tmp/lcd/<YYYYMMDD-HHMMSS>.bmp.
"""
import argparse
import datetime
import os
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

import serial

W, H = 320, 240
# Firmware waits up to 116 ms for a render to finish before the first line (lvgl_task.c);
# x1.25 plus USB polling.
FIRST_LINE_S = 0.2
# Line gaps come from USB CDC shell pacing, not the GRAM read (48 reads x 470 ns per line);
# x1.25 of the worst gap measured on the bench (awto-2000#274).
LINE_GAP_S = 0.038
RETRIES = 2


def repo_root() -> Path:
    env = os.environ.get("AWTO_SCOPE_REPO")
    if env and Path(env).is_dir():
        return Path(env).resolve()
    here = Path(__file__).resolve().parent
    try:
        out = subprocess.run(["git", "-C", str(here), "rev-parse", "--show-toplevel"],
                             capture_output=True, text=True, timeout=0.25)
        if out.returncode == 0 and out.stdout.strip():
            return Path(out.stdout.strip())
    except (OSError, subprocess.SubprocessError):
        pass
    return here.parents[1]


REPO = repo_root()
LOG = REPO / "tmp" / "logs" / "lcd_dump.log"


def log(msg: str) -> None:
    line = f"{datetime.datetime.now().astimezone().isoformat(timespec='seconds')} {msg}"
    print(line, flush=True)
    with open(LOG, "a") as f:
        f.write(line + "\n")


def dump_once(port: serial.Serial, rect):
    """One `lcd dump`; returns ({(x, y): rgb565}, stats) or raises RuntimeError."""
    port.reset_input_buffer()
    cmd = "lcd dump" + ("" if rect is None else " " + " ".join(map(str, rect)))
    port.write((cmd + "\r\n").encode())
    px, crc, buf = {}, 0, b""
    t0 = last = time.monotonic()
    begun, max_gap = False, 0.0
    while True:
        limit = LINE_GAP_S if begun else FIRST_LINE_S
        chunk = port.read(4096)
        now = time.monotonic()
        if chunk:
            buf += chunk
        elif now - last > limit:
            raise RuntimeError(f"no LCDD line for {now - last:.3f} s (limit {limit} s), "
                               f"{len(px)} px so far")
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            text = raw.decode(errors="replace")
            i = text.find("LCDD ")
            if i < 0:
                continue
            f = text[i:].split()
            max_gap = max(max_gap, now - last) if begun else max_gap
            last = now
            if f[1] == "BEGIN":
                begun = True
                x0, y0, w, h = map(int, f[2:6])
            elif f[1] == "FAIL":
                raise RuntimeError(f"firmware: {text[i:]}")
            elif f[1] == "END":
                if not begun:
                    raise RuntimeError("END before BEGIN")
                want = int(f[2], 16)
                if len(px) != w * h:
                    rows = sorted({y for y in range(y0, y0 + h) for x in range(x0, x0 + w)
                                   if (x, y) not in px})
                    raise RuntimeError(f"{len(px)} px, expected {w * h}; rows missing "
                                       f"{rows[:3]}..{rows[-3:]} ({len(rows)})")
                if crc != want:
                    raise RuntimeError(f"crc {crc:08x} != firmware {want:08x}")
                return (x0, y0, w, h), px, now - t0, max_gap
            elif begun and len(f) == 4:
                y, x, hx = int(f[1]), int(f[2]), f[3]
                vals = [int(hx[k:k + 4], 16) for k in range(0, len(hx), 4)]
                crc = zlib.crc32(struct.pack(f"<{len(vals)}H", *vals), crc)
                for k, v in enumerate(vals):
                    px[(x + k, y)] = v


def write_bmp(path: Path, rect, px) -> None:
    x0, y0, w, h = rect
    stride = (w * 3 + 3) & ~3
    rows = []
    for y in range(y0 + h - 1, y0 - 1, -1):      # BMP rows are bottom-up
        row = bytearray()
        for x in range(x0, x0 + w):
            v = px[(x, y)]
            r, g, b = (v >> 11) & 0x1F, (v >> 5) & 0x3F, v & 0x1F
            row += bytes(((b << 3) | (b >> 2), (g << 2) | (g >> 4), (r << 3) | (r >> 2)))
        rows.append(bytes(row) + b"\0" * (stride - len(row)))
    data = b"".join(rows)
    hdr = struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54)
    dib = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(data), 2835, 2835, 0, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(hdr + dib + data)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", required=True, help="shell port, e.g. /dev/ttyACM4 or /dev/ttyUSB4")
    ap.add_argument("--baud", type=int, default=6000000, help="UART console only")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--rect", type=int, nargs=4, metavar=("X", "Y", "W", "H"))
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    out = a.out or REPO / "tmp" / "lcd" / f"{datetime.datetime.now():%Y%m%d-%H%M%S}.bmp"

    with serial.Serial(a.port, a.baud, timeout=0.01) as port:
        for attempt in range(RETRIES + 1):
            try:
                rect, px, secs, gap = dump_once(port, a.rect)
                break
            except RuntimeError as e:
                log(f"attempt {attempt + 1}: {e}")
        else:
            log(f"FAIL after {RETRIES + 1} attempts")
            return 1
    write_bmp(out, rect, px)
    log(f"{out} {rect[2]}x{rect[3]} in {secs:.2f} s, max line gap {gap * 1000:.1f} ms")
    return 0


if __name__ == "__main__":
    sys.exit(main())
