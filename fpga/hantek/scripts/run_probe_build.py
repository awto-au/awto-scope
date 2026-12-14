#!/usr/bin/env python3
"""Build the B3 probe with Diamond headless; kill on 60 s without output.

Outputs go to --out (default <awto-2000>/tmp/diamond_probe), log to --log.
"""
import argparse
import os
import select
import subprocess
import sys
import subprocess as _sp
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def repo_root() -> Path:
    """$AWTO_SCOPE_REPO, then git toplevel, then file-relative."""
    if os.environ.get("AWTO_SCOPE_REPO"):
        return Path(os.environ["AWTO_SCOPE_REPO"])
    r = _sp.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    return Path(r.stdout.strip()) if r.returncode == 0 else HERE.parents[2]


ROOT = repo_root()
TCL = HERE.parent / "diamond" / "probe" / "build.tcl"
STALL_S = 60  # no output line for 60 s = hung (Diamond emits progress per stage)
TOTAL_S = 900  # backstop, 3x a generous cold build for a 1200-LUT part


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--diamond", default=os.environ.get("DIAMOND", "/home/dan/lscc/diamond/3.14"))
    ap.add_argument("--out", default=str(ROOT / "tmp" / "diamond_probe"))
    ap.add_argument("--log", default=str(ROOT / "tmp" / "logs" / "diamond_probe_build.log"))
    ap.add_argument("--src", default="probe_top.v", help="source in diamond/probe/")
    ap.add_argument("--top", default="probe_top")
    ap.add_argument("--mode", default="", help="MODE localparam for probe_min.v")
    a = ap.parse_args()

    bindir = f"{a.diamond}/bin/lin64"
    env = dict(os.environ, PROBE_OUT=a.out, bindir=bindir, PROBE_SRC=a.src, PROBE_TOP=a.top, PROBE_MODE=a.mode)
    # diamond_env sets FOUNDRY, LM_LICENSE_FILE, library paths; source it in a shell
    cmd = f'source {bindir}/diamond_env && exec diamondc {TCL}'
    Path(a.log).parent.mkdir(parents=True, exist_ok=True)
    Path(a.out).mkdir(parents=True, exist_ok=True)
    p = subprocess.Popen(["bash", "-c", cmd], cwd=a.out, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    start = last = time.time()
    last_line = ""
    with open(a.log, "wb") as log:
        while True:
            r, _, _ = select.select([p.stdout], [], [], 5)
            now = time.time()
            if r:
                line = p.stdout.readline()
                if not line:
                    break
                log.write(line); log.flush()
                sys.stdout.buffer.write(line); sys.stdout.flush()
                last, last_line = now, line.decode(errors="replace").strip()
            if now - last > STALL_S or now - start > TOTAL_S:
                p.kill()
                msg = (f"STALL/TIMEOUT: silent {now - last:.0f}s (limit {STALL_S}s), total "
                       f"{now - start:.0f}s (limit {TOTAL_S}s), loadavg {os.getloadavg()}, "
                       f"last line: {last_line}\n")
                log.write(msg.encode()); sys.stderr.write(msg)
                return 2
    return p.wait()


if __name__ == "__main__":
    sys.exit(main())
