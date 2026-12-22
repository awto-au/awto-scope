#!/usr/bin/env python3
"""Build and run the pure-C host tests in code/lib/tests/ with the host compiler.

- Each tests/test_<x>.c is compiled with its sources from TESTS below; -Werror.
- Log: tmp/logs/host_tests.log; binaries: tmp/host_tests/.
"""
import os
import subprocess
import sys
from pathlib import Path

# test file -> library sources it compiles against
TESTS = {
    "test_measure.c": ["src/dsp/measure.c"],
    "test_scale.c": ["src/dsp/scale.c"],
    "test_meter.c": ["src/dsp/meter.c", "src/dsp/scale.c", "src/dsp/measure.c"],
    "test_meas_all.c": ["src/dsp/meas_all.c"],
    "test_autoset.c": ["src/dsp/autoset.c", "src/dsp/scale.c"],
    "test_cal.c": ["src/dsp/cal.c"],
    "test_acq_limit.c": ["src/dsp/acq_limit.c"],
    "test_fs9721.c": ["src/dsp/fs9721.c"],
    "test_hexarg.c": ["src/util/hexarg.c"],
    "test_img_upload.c": ["src/util/img_upload.c"],
    "test_fmt_real.c": ["src/util/fmt_real.c"],
    "test_awg_wave.c": ["src/dsp/awg_wave.c"],
    "test_hantek.c": ["src/proto/hantek.c"],
    "test_dig_decode.c": ["src/dsp/dig_decode.c"],
    "test_can_parse.c": ["src/dsp/can_parse.c"],
    "test_ring_reduce.c": ["src/dsp/ring_reduce.c", "src/dsp/dig_decode.c"],
    "test_scpi_feed.c": ["../app/src/remote/scpi_feed.c", *(f"../third_party/scpi-parser/libscpi/src/{n}.c" for n in
                         ("error", "expression", "fifo", "ieee488", "lexer", "minimal", "parser", "units", "utils"))],
}
# Per-test extra flags: the vendored SCPI parser as the app builds it (app/CMakeLists.txt).
EXTRA = {
    "test_scpi_feed.c": ["-I{app}/src", "-I{scpi}/inc", "-DUSE_FULL_ERROR_LIST=0", "-DUSE_USER_ERROR_LIST=1",
                         "-DSCPI_FLOAT_TO_STR=a2k_scpi_real_to_str", "-include", "{app}/src/remote/a2k_scpi_errors.h",
                         "-Wno-error", "-w"],
}
CFLAGS = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-D_DEFAULT_SOURCE"]
# Compile + run of one test: well under 1 s each; 3x a cold gcc run as the backstop.
LIMIT_S = 5
# Font generator --check: measured ~7 s warm; 3x as the backstop. Needs the Noto TTFs, else skipped.
FONT_LIMIT_S = 25
NOTO_DIR = "/usr/share/fonts/google-noto"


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
LIB = REPO / "code" / "lib"
WORK = REPO / "tmp" / "host_tests"
LOG = REPO / "tmp" / "logs" / "host_tests.log"


def extra_flags(test: str) -> list:
    return [f.format(app=REPO / "code/app", scpi=REPO / "code/third_party/scpi-parser/libscpi")
            for f in EXTRA.get(test, [])]


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    fails = 0
    with open(LOG, "w") as log:
        def out(msg):
            print(msg, flush=True)
            log.write(msg + "\n")

        for test, srcs in TESTS.items():
            exe = WORK / Path(test).stem
            extra = extra_flags(test)
            cc = ["cc", *CFLAGS, *extra, f"-I{LIB / 'include'}", str(LIB / "tests" / test),
                  *(str(LIB / s) for s in srcs), "-lm", "-o", str(exe)]
            for argv in (cc, [str(exe)]):
                try:
                    r = subprocess.run(argv, capture_output=True, text=True, timeout=LIMIT_S)
                except subprocess.TimeoutExpired:
                    out(f"{test}: TIMEOUT after {LIMIT_S} s: {argv[0]}")
                    fails += 1
                    break
                if r.stdout or r.stderr:
                    out((r.stdout + r.stderr).rstrip())
                if r.returncode:
                    out(f"{test}: FAIL rc={r.returncode} ({Path(argv[0]).name})")
                    fails += 1
                    break
            else:
                out(f"{test}: ok")
        total = len(TESTS)
        if os.environ.get("AWTO_FONT_DIRS") or Path(NOTO_DIR).is_dir():
            total += 1
            try:
                r = subprocess.run([sys.executable, str(REPO / "code/scripts/font_to_lvgl.py"), "--check"],
                                   capture_output=True, text=True, timeout=FONT_LIMIT_S)
                if r.returncode:
                    out((r.stdout + r.stderr).rstrip()[-2000:])
                    out("font_to_lvgl --check: FAIL (generated fonts out of date)")
                    fails += 1
                else:
                    out("font_to_lvgl --check: ok")
            except subprocess.TimeoutExpired:
                out(f"font_to_lvgl --check: TIMEOUT after {FONT_LIMIT_S} s")
                fails += 1
        else:
            out("font_to_lvgl --check: skipped (no Noto TTFs: set AWTO_FONT_DIRS)")
        out(f"host_tests: {total - fails}/{total} pass")
        # Structure gate: new violations vs code/scripts/repo_health_baseline.json fail the run.
        r = subprocess.run([sys.executable, str(Path(__file__).with_name("repo_health.py")), "--check"],
                           capture_output=True, text=True, timeout=30)
        out(r.stdout.splitlines()[-1] if r.stdout else "repo_health: no output")
        fails += r.returncode != 0
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
