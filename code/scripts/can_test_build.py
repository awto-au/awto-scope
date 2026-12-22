#!/usr/bin/env python3
"""Build the signed CAN bench firmware (code/app/can_test.conf: `can` shell with AWG test source, Diag off) for awto-2000#391. The CAN image is uploaded by the host (--awg build).

  can_test_build.py [--out DIR] [--kill]
Output: DIR/app/zephyr/zephyr.signed.bin (default tmp/can-test). Log: tmp/logs/can_test_build.log (stall guard 60 s).
"""
import argparse
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ZEPHYR_WS = Path(os.environ.get("AWTO_ZEPHYR", "/mnt/2tb/git/awto-zephyr"))
LOG = REPO / "tmp/logs/can_test_build.log"
STALL_S = 60            # no output line this long = hung (cold LTO link prints within ~40 s)
TOTAL_S = 900           # 3x a cold firmware build


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=str(REPO / "tmp/can-test"))
    ap.add_argument("--kill", action="store_true")
    a = ap.parse_args()
    if a.kill:
        for p in subprocess.run(["pgrep", "-f", Path(__file__).name], capture_output=True, text=True).stdout.split():
            if int(p) != os.getpid():
                os.kill(int(p), signal.SIGTERM)
                print("killed", p)
        return 0
    app = REPO / "code/app"
    key = Path(os.environ.get("AWTO_MCUBOOT_KEY", Path.home() / ".config/awto/keys/awto_scope_mcuboot_ecdsa_p256.pem"))
    env = dict(os.environ, ZEPHYR_BASE=str(ZEPHYR_WS / "zephyr"))
    env["PATH"] = f"{ZEPHYR_WS / 'zephyr' / 'scripts'}:{env['PATH']}"
    argv = ["west", "build", "-p", "always", "-b", "hantek_2d82", "-d", a.out, str(app), "--sysbuild", "-S", "mcuboot-hantek_2d82", "--",
            f"-DBOARD_ROOT={app}", f"-DDTS_ROOT={app}", f"-DSNIPPET_ROOT={app}",
            "-DEXTRA_CONF_FILE=hw.conf;lcd_dma.conf;can_test.conf", f"-DDTC_OVERLAY_FILE={app / 'boards' / 'hantek_2d82_hw.overlay'}"]
    if key.is_file():
        argv.append(f'-DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE="{key}"')
    LOG.parent.mkdir(parents=True, exist_ok=True)
    t0 = last = time.monotonic()
    with LOG.open("w") as lf:
        p = subprocess.Popen(argv, cwd=str(ZEPHYR_WS), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        import selectors
        sel = selectors.DefaultSelector()
        sel.register(p.stdout, selectors.EVENT_READ)
        while p.poll() is None:
            if sel.select(timeout=1):
                line = p.stdout.readline()
                if line:
                    lf.write(line)
                    last = time.monotonic()
            if time.monotonic() - last > STALL_S or time.monotonic() - t0 > TOTAL_S:
                p.kill()
                lf.write(f"can_test_build: killed after {time.monotonic() - t0:.0f} s, silent {time.monotonic() - last:.0f} s\n")
                return 2
        lf.write(p.stdout.read())
    signed = Path(a.out) / "app/zephyr/zephyr.signed.bin"
    print(f"rc {p.returncode}; {signed} {signed.stat().st_size if signed.exists() else 'missing'}")
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
