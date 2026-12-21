#!/usr/bin/env python3
"""Bench: scope VPP vs AWG amplitude and V/div, aw2 image against the V07 backend (awto-2000#326).

  amp_bench.py --tag aw2 [--vdivs 1,0.5] [--amps 0.4,0.8,...]   aw2 image loaded (`fpga load sram --yes`)
  amp_bench.py --tag v07                                        after `fpga load v07-refresh`

- AWG sine (default 250 Hz) into CH1, 1 ms/div; per (V/div, amplitude): n :MEAS VPP / FREQ readings and the
  frame code spread (raw codes, 256 bytes of :WAV:DATA?).
- AWG steps that are not linear show as plateaus in VPP over the amplitude sweep.
- Shell/SCPI go through scpi_cdc.py of the awto-2000 checkout. Log: <repo>/tmp/logs/amp_bench.log
"""
import argparse
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = Path(subprocess.run(["git", "-C", str(HERE), "rev-parse", "--show-toplevel"],
                           capture_output=True, text=True).stdout.strip() or HERE.parents[2])
LOG = ROOT / "tmp" / "logs" / "amp_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCPI = HOST / "vendors/hantek/2d82/scripts/scpi_cdc.py"
# longest call: settle queries 3 s reply wait each x 1.25 + interpreter start
CALL_S = 40
SETTLE_S = 1.5   # relays idle + 2 captures after an AWG / V/div change
READ_S = 1.0


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def scpi(*cmds):
    r = subprocess.run([sys.executable, str(SCPI), "--reply-s", "3", *cmds], capture_output=True, text=True, timeout=CALL_S)
    return [m.group(1).strip() for m in re.finditer(r"<< (.*?)  \(", r.stdout + r.stderr)]


def frame_codes():
    import serial
    sys.path.insert(0, str(SCPI.parent))
    import scpi_cdc   # port by USB id; ttyACM numbers reorder on a hub cycle
    with serial.Serial(scpi_cdc.scpi_port(), timeout=0.2) as ser:
        ser.reset_input_buffer()
        ser.write(b":WAV:SOUR CHAN1\n:WAV:DATA?\n")
        buf, t0 = b"", time.monotonic()
        while time.monotonic() - t0 < READ_S:
            buf += ser.read(512)
            i = buf.find(b"#")
            if i >= 0 and len(buf) > i + 2:
                nd = int(chr(buf[i + 1]))
                n = int(buf[i + 2:i + 2 + nd])
                if len(buf) >= i + 2 + nd + n:
                    return list(buf[i + 2 + nd:i + 2 + nd + n])
    return []


def kill_others():
    me, mine, p = os.getpid(), set(), os.getpid()
    while p:   # own process tree is excluded
        mine.add(p)
        c = subprocess.run(["pgrep", "-P", str(p)], capture_output=True, text=True).stdout.split()
        p = int(c[0]) if c else 0
    pids = [int(x) for x in subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True,
                                           text=True).stdout.split() if int(x) not in mine]
    for pid in pids:
        os.kill(pid, signal.SIGTERM)
        print(f"killed PID {pid}")
    if not pids:
        print("no running instances found")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--tag", choices=("aw2", "v07"), default="aw2")
    ap.add_argument("--vdivs", default="1")
    ap.add_argument("--amps", default="0.4,0.8,1.2,1.6,2.0,2.4,3.2")
    ap.add_argument("--freq", type=float, default=250.0)
    ap.add_argument("--tb", type=float, default=1e-3)
    ap.add_argument("--n", type=int, default=3)
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        kill_others()
        return 0
    scpi(":OUTP ON", ":SOUR:FUNC SIN", f":SOUR:FREQ {a.freq:g}", f":TIM:SCAL {a.tb:g}", ":RUN")
    for vd in a.vdivs.split(","):
        scpi(f":CHAN1:SCAL {vd}")
        for amp in a.amps.split(","):
            scpi(f":SOUR:VOLT {amp}")
            time.sleep(SETTLE_S)
            for i in range(a.n):
                vpp, freq = (scpi(":MEAS:ITEM? VPP,CHAN1", ":MEAS:ITEM? FREQ,CHAN1") + ["?"] * 2)[:2]
                c = frame_codes()
                sp = (max(c) - min(c), min(c), max(c)) if c else (0, 0, 0)
                log(f"{a.tag} {vd} V/div AWG {amp} Vpp {a.freq:g} Hz #{i}: VPP {vpp} V, FREQ {freq} Hz; codes spread {sp[0]} [{sp[1]}..{sp[2]}]")
    scpi(":OUTP OFF")
    return 0


if __name__ == "__main__":
    sys.exit(main())
