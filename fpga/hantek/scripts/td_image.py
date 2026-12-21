#!/usr/bin/env python3
"""Build the Test & Diag bitstream for embedding in the MCU image (awto-2000#328, CONFIG_AW2_DIAG_MODE).

  td_image.py --out FILE [--cache-dir DIR] [--kill]

- Runs run_testdiag_diamond_build.py when no cached image matches the hash of the sources, Diamond and Amaranth.
- The .bit header carries a build date; it is set to a fixed string so the same sources give the same bytes.
- Log: <repo>/tmp/logs/td_image.log. Diamond has its own 60 s stall guard (run_testdiag_diamond_build.py).
"""
import argparse
import hashlib
import importlib.metadata
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
FPGA = ROOT / "fpga" / "hantek"
DIAMOND = os.environ.get("DIAMOND", "/home/dan/lscc/diamond/3.14")
BUILD_LIMIT_S = 1200   # same backstop as the driver (a build takes ~30 s)
DATE_RE = re.compile(rb"(Date: )[^\x00]{24}(\x00)")
FIXED_DATE = b"Thu Jan  1 00:00:00 1970"   # 24 bytes, as Diamond writes


def sources() -> list[Path]:
    files = sorted((FPGA / "rtl" / "testdiag").glob("*.py")) + [FPGA / "rtl" / "afe_shift.py"]
    files += sorted((FPGA / "diamond" / "testdiag").glob("*"))
    files += [FPGA / "diamond" / "aw2" / "aw2_pins.py", FPGA / "diamond" / "aw2" / "spi_frontend_efb.v",
              HERE / "run_testdiag_diamond_build.py"]
    return files


def key() -> str:
    h = hashlib.sha256()
    for f in sources():
        h.update(f.relative_to(ROOT).as_posix().encode() + b"\0" + f.read_bytes())
    h.update(Path(DIAMOND).name.encode())
    h.update(importlib.metadata.version("amaranth").encode())
    return h.hexdigest()[:16]


def normalise(bit: bytes) -> bytes:
    out, n = DATE_RE.subn(lambda m: m.group(1) + FIXED_DATE + m.group(2), bit, count=1)
    if n != 1:
        raise SystemExit("td_image: no 'Date:' field in the .bit header")
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out")
    ap.add_argument("--cache-dir", default=str(Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "awto-scope" / "td_image"))
    ap.add_argument("--kill", action="store_true", help="kill running instances and exit")
    a = ap.parse_args()
    if a.kill:
        r = subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True)
        pids = [int(p) for p in r.stdout.split() if int(p) != os.getpid()]
        for pid in pids:
            os.kill(pid, signal.SIGTERM)
            print(f"killed PID {pid}")
        print("no running instances found" if not pids else "")
        return 0
    if not a.out:
        ap.error("--out is required")

    cache = Path(a.cache_dir) / f"td_{key()}.bit"
    if not cache.exists():
        cache.parent.mkdir(parents=True, exist_ok=True)
        log = ROOT / "tmp" / "logs" / "td_image.log"
        log.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="td_image_") as tmp:
            cmd = [sys.executable, str(HERE / "run_testdiag_diamond_build.py"), "--diamond", DIAMOND,
                   "--out", tmp, "--log", str(log)]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=BUILD_LIMIT_S)
            with open(log, "a") as lf:
                lf.write(r.stdout + r.stderr)
            bits = list(Path(tmp, "impl").glob("*.bit"))
            if r.returncode or len(bits) != 1:
                sys.stderr.write(f"td_image: Diamond build failed (rc {r.returncode}), log {log}\n")
                return 1
            data = normalise(bits[0].read_bytes())
        part = cache.with_suffix(".part")
        part.write_bytes(data)
        part.replace(cache)
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(cache, a.out)
    print(f"td_image: {a.out} {cache.stat().st_size} B (cache {cache.name})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
