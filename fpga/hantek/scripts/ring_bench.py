#!/usr/bin/env python3
"""Bench: aw2 6144-byte ring (image version >= 5), chunked frames, against the V07 backend (awto-2000#316).

  ring_bench.py --tag aw2    aw2 image loaded (`fpga load sram --yes`): SCPI frames, trigger position, digital mode
  ring_bench.py --tag v07    after `fpga load v07-refresh`: the same sine frames on the stock backend

- Sine at f_alias = 250 MHz / 256 (min/max sees the full swing), 1.6 Vpp: spread of the 256 frame bytes + VPP.
- Sine with 3 periods in the 12 divisions (250 Hz at 1 ms/div, 2.5 kHz at 100 us/div): :MEAS FREQ, VPP, spread.
- Sine frames also log bytes 124..131: the trigger window starts at byte 128.
- aw2 only: AWG square, 1 kHz at 1 ms/div, 10 kHz at 100 us/div: rising edge nearest the centre (frame byte 128 expected),
  then `fpga dig on`: known columns (not the mid code) and the same edge.
- `fpga ring`: whole-ring read time. Shell/SCPI go through uart_seq.py / scpi_cdc.py / wav_dump.py of the awto-2000 checkout.
- Log: <repo>/tmp/logs/ring_bench.log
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
LOG = ROOT / "tmp" / "logs" / "ring_bench.log"
HOST = Path(os.environ.get("AWTO_2000_REPO", "/mnt/2tb/git/awto-2000"))
SCR = HOST / "vendors/hantek/2d82/scripts"
F_ALIAS = 976562.5
TBS = ((1e-3, 250.0, 1000.0), (1e-4, 2500.0, 10000.0))   # s/div, sine Hz (3 periods in 12 div), square Hz (1.2 / 12 periods)
# one fresh frame <= 2 records of 25 ms + the ring read 7 ms + poll; uart_seq/scpi_cdc bound their own replies
CALL_S = 40
SETTLE_S = 1.5
READ_S = 1.0        # one fresh capture (<= 0.2 s here) plus a 256 B block over FS USB, as wav_dump.py
MID = 128           # A2K_ZERO_CODE: digital columns outside the words
KNOWN = 4           # |code - MID| above this = a known digital level (levels are trigger level +- 8)


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with open(LOG, "a") as fh:
        fh.write(line + "\n")


def run(script, *args):
    r = subprocess.run([sys.executable, str(SCR / script), *args], capture_output=True, text=True, timeout=CALL_S)
    return r.stdout + r.stderr


def scpi(*cmds):
    out = run("scpi_cdc.py", *cmds)
    return [m.group(1).strip() for m in re.finditer(r"<< (.*?)  \(", out)]


def shell(*cmds):
    return run("uart_seq.py", *cmds)


def frame_codes():
    """All 256 bytes of :WAV:DATA? (wav_dump.py prints only the first 96)."""
    import serial
    sys.path.insert(0, str(SCR))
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


def spread(c):
    return (max(c) - min(c), min(c), max(c)) if c else (0, 0, 0)


def rising_edges(c, mm):
    """Frame byte index of rising edges through the middle of the swing; mm: (min, max) pairs, edge = the pair that spans it."""
    lo, hi = min(c), max(c)
    mid = (lo + hi) / 2
    out = []
    if mm:
        for j in range(0, len(c) - 1, 2):
            if min(c[j], c[j + 1]) < mid - (hi - lo) / 6 and max(c[j], c[j + 1]) > mid + (hi - lo) / 6:
                out.append(j)
    else:
        out = [i for i in range(1, len(c)) if c[i - 1] < mid <= c[i]]
    return out


def edge_report(c, mm):
    e = rising_edges(c, mm)
    if not e:
        return "no rising edge"
    near = min(e, key=lambda i: abs(i - 128))
    return f"{len(e)} edges, nearest centre at byte {near} (offset {near - 128:+d})"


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
    ap.add_argument("--n", type=int, default=3)
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        kill_others()
        return 0
    aw2 = a.tag == "aw2"
    scpi(":OUTP ON", ":CHAN1:SCAL 1")
    for tb, f_sine, f_sq in TBS:
        us = f"{tb * 1e6:g} us/div"
        scpi(":SOUR:FUNC SIN", f":SOUR:FREQ {F_ALIAS}", ":SOUR:VOLT 1.6", f":TIM:SCAL {tb:g}", ":RUN")
        time.sleep(SETTLE_S)
        for i in range(a.n):
            vpp, = (scpi(":MEAS:ITEM? VPP,CHAN1") + ["?"])[:1]
            sp = spread(frame_codes())
            log(f"{a.tag} {us} sine f_alias frame {i}: VPP {vpp} V; codes spread {sp[0]} [{sp[1]}..{sp[2]}]")
        scpi(f":SOUR:FREQ {f_sine}")
        time.sleep(SETTLE_S)
        for i in range(a.n):
            vpp, freq = (scpi(":MEAS:ITEM? VPP,CHAN1", ":MEAS:ITEM? FREQ,CHAN1") + ["?"] * 2)[:2]
            c = frame_codes()
            sp = spread(c)
            log(f"{a.tag} {us} sine {f_sine:g} Hz frame {i}: VPP {vpp} V, FREQ {freq} Hz; codes spread {sp[0]} [{sp[1]}..{sp[2]}]; "
                f"bytes 124..131 {c[124:132]} (trigger at 128: level 128 + 8 hysteresis, rising)")
        if not aw2:
            continue
        scpi(":SOUR:FUNC SQU", f":SOUR:FREQ {f_sq}")
        time.sleep(SETTLE_S)
        for i in range(a.n):
            c = frame_codes()
            log(f"{a.tag} {us} square {f_sq:g} Hz frame {i}: spread {spread(c)[0]}, {edge_report(c, True)}")
        shell("fpga dig on")
        time.sleep(SETTLE_S + 1.25 * 1536 / f_sq)   # 3072 words = 1536 periods of the square must be seen before the first digital frame
        for i in range(a.n):
            c = frame_codes()
            known = sum(abs(x - MID) > KNOWN for x in c)
            log(f"{a.tag} {us} digital square {f_sq:g} Hz frame {i}: known columns {known} / {len(c)}, {edge_report(c, True)}")
        shell("fpga dig off")
    if aw2:
        for ln in shell("fpga ring 20").splitlines():
            if "fpga ring:" in ln and "B x" in ln:
                log(f"{a.tag} {ln.split(' ', 1)[1].strip()}")
    scpi(":OUTP OFF")
    return 0


if __name__ == "__main__":
    sys.exit(main())
