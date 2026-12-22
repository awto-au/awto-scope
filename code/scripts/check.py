#!/usr/bin/env python3
"""One-command build checks for the aw2 firmware: sanitizers, warnings, static analysis, gateware.

- Stages (skip with --skip, or run only with --only): host, health, tidy, cppcheck, fw, size, zcheck, gateware.
- size: MCUboot sysbuild of the product config; fails (never baselined) when the signed app exceeds slot0; prints size, limit, margin every run.
- Findings are keyed without line numbers and diffed against code/scripts/check_baseline.json;
  exit 1 only on NEW findings. --update-baseline rewrites the baseline from this run.
- Each child tool: STALL s of no output = hung, killed. Each stage has an overall limit.
- Log: tmp/logs/check.log. Build dirs: tmp/check-<name>/ (override with --build-root).
- Env: AWTO_SCOPE_REPO (repo root), AWTO_ZEPHYR (west workspace, default /mnt/2tb/git/awto-zephyr).
- Signing: the size image uses the MCUboot key at $AWTO_MCUBOOT_KEY, else ~/.config/awto/keys/awto_scope_mcuboot_ecdsa_p256.pem, so it boots on the unit; absent = bundled dev key (CI).
"""
import argparse
import json
import os
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("AWTO_SCOPE_REPO")
    if env and Path(env).is_dir():
        return Path(env).resolve()
    here = Path(__file__).resolve().parent
    try:
        out = subprocess.run(["git", "-C", str(here), "rev-parse", "--show-toplevel"],
                             capture_output=True, text=True, timeout=2)
        if out.returncode == 0 and out.stdout.strip():
            return Path(out.stdout.strip())
    except (OSError, subprocess.SubprocessError):
        pass
    return here.parents[1]


REPO = repo_root()
CODE = REPO / "code"
LOG = REPO / "tmp" / "logs" / "check.log"
PIDS = REPO / "tmp" / "check.pgids"
SELF_PID = REPO / "tmp" / "check.pid"
BASELINE = CODE / "scripts" / "check_baseline.json"
ZEPHYR_WS = Path(os.environ.get("AWTO_ZEPHYR", "/mnt/2tb/git/awto-zephyr"))
OURS = ("code/app/", "code/a2k_board/", "code/lib/")
STAGES = ["host", "health", "fw", "size", "zcheck", "tidy", "cppcheck", "gateware"]

STALL_S = 60   # no output line for this long = hung (shared dev box rule)
# Overall limits: 3x measured cold worst case on a loaded host (load ~8), per stage.
LIMIT_S = {"host": 60, "health": 30, "tidy": 900, "cppcheck": 300, "fw": 300, "size": 600, "zcheck": 300, "gateware": 120}

WARN_RE = re.compile(r"^(?P<file>/?[^\s:]+):(?P<line>\d+):(?:\d+:)? (?P<sev>warning|error): (?P<msg>.*)$")
_log = None


def out(msg: str) -> None:
    print(msg, flush=True)
    if _log:
        _log.write(msg + "\n")
        _log.flush()


def run(argv, label, limit, cwd=None, env=None, stall=STALL_S):
    """Run argv; return (rc, lines). rc None = killed on stall/limit (logged)."""
    q: "queue.Queue[str | None]" = queue.Queue()
    p = subprocess.Popen(argv, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors="replace", start_new_session=True)
    with open(PIDS, "a") as f:
        f.write(f"{p.pid}\n")

    def reader():
        for line in p.stdout:
            q.put(line.rstrip("\n"))
        q.put(None)

    threading.Thread(target=reader, daemon=True).start()
    t0 = last = time.monotonic()
    lines = []
    while True:
        try:
            line = q.get(timeout=1)
        except queue.Empty:
            now = time.monotonic()
            why = None
            if now - last > stall:
                why = f"stall: no output for {now - last:.0f} s (limit {stall} s)"
            elif now - t0 > limit:
                why = f"overall limit {limit} s exceeded"
            if why:
                last_line = lines[-1] if lines else ""
                out(f"[{label}] TIMEOUT {why}; elapsed {now - t0:.0f} s; loadavg "
                    f"{os.getloadavg()[0]:.1f}; last line: {last_line!r}")
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                p.wait()
                return None, lines
            continue
        if line is None:
            break
        last = time.monotonic()
        lines.append(line)
        if _log:
            _log.write(line + "\n")
    rc = p.wait()
    return rc, lines


class Findings:
    def __init__(self):
        self.items = {}   # key -> example text

    def add(self, stage, path, kind, msg, text=None):
        key = f"{stage}|{path}|{kind}|{msg}"
        self.items.setdefault(key, text or f"{path}: {kind}: {msg}")

    def parse(self, stage, lines, ours_only=True):
        for ln in lines:
            m = WARN_RE.match(ln)
            if not m:
                continue
            rel = rel_path(m["file"])
            if ours_only and not (rel and rel.startswith(OURS)):
                continue
            msg = m["msg"].replace("\u2018", "'").replace("\u2019", "'")
            kind = m["sev"]
            tag = re.search(r"\[([\w.,-]+)\]$", msg)
            if tag:
                kind = tag.group(1)
                msg = msg[:tag.start()].strip()
            self.add(stage, rel, kind, msg, f"{rel}:{m['line']}: {kind}: {msg}")


def rel_path(p: str):
    try:
        return str(Path(os.path.realpath(p)).relative_to(REPO.resolve()))
    except ValueError:
        return None


def lib_host_sources():
    return sorted(str(p) for p in (CODE / "lib" / "src" / "dsp").glob("*.c")) + \
        sorted(str(p) for p in (CODE / "lib" / "src" / "util").glob("*.c"))


def stage_host(F: Findings):
    sys.path.insert(0, str(CODE / "scripts"))
    import host_tests
    lib = CODE / "lib"
    work = REPO / "tmp" / "check-host"
    work.mkdir(parents=True, exist_ok=True)
    inc = [f"-I{lib / 'include'}"]
    # 1) sanitizers: every host test under ASan + UBSan, any report aborts
    san = ["-std=c11", "-O1", "-g", "-D_DEFAULT_SOURCE", "-fsanitize=address,undefined",
           "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    for cc in ("gcc", "clang"):
        if not shutil.which(cc):
            out(f"[host] {cc} not found, skipped")
            continue
        for test, srcs in host_tests.TESTS.items():
            exe = work / f"{Path(test).stem}.{cc}"
            argv = [cc, *san, *inc, str(lib / "tests" / test), *(str(lib / s) for s in srcs),
                    "-lm", "-o", str(exe)]
            rc, lines = run(argv, f"host {cc} build {test}", LIMIT_S["host"])
            F.parse("host-build", lines, ours_only=False)
            if rc != 0:
                F.add(f"host-san-{cc}", test, "build-failed", "compile failed")
                continue
            env = dict(os.environ, UBSAN_OPTIONS="print_stacktrace=1", ASAN_OPTIONS="detect_leaks=1")
            rc, lines = run([str(exe)], f"host {cc} run {test}", LIMIT_S["host"], env=env)
            if rc != 0:
                detail = next((x for x in lines if "runtime error" in x or "ERROR:" in x or "FAIL" in x),
                              f"rc={rc}")
                F.add(f"host-san-{cc}", test, "test-failed", re.sub(r"0x[0-9a-f]+", "ADDR", detail))
            else:
                out(f"[host] {cc} sanitizers ok: {test}")
    # 2) strict warnings on our portable library sources
    for cc in [c for c in ("gcc", "clang") if shutil.which(c)]:
        for src in lib_host_sources():
            argv = [cc, "-std=c11", "-D_DEFAULT_SOURCE", "-fsyntax-only", "-Wall", "-Wextra",
                    "-Wshadow", "-Wconversion", *inc, src]
            rc, lines = run(argv, f"host warn {cc} {Path(src).name}", LIMIT_S["host"])
            F.parse("host-warn", lines)


def stage_health(F: Findings):
    """Structure gate: repo_health.py --check; findings beyond its own baseline are hard failures (never baselined here)."""
    rc, lines = run([sys.executable, str(CODE / "scripts" / "repo_health.py"), "--check", "--top", "0"],
                    "repo_health", LIMIT_S["health"])
    out(f"[health] {lines[-1] if lines else 'no output'}")
    if rc != 0:
        GATE_FAILS.append(f"repo_health: {lines[-1] if lines else 'rc=' + str(rc)}")


def signing_args():
    """Sysbuild signing-key arg; the escaped quotes are required by Kconfig (docs/hantek/flash-layout.md)."""
    key = Path(os.environ.get("AWTO_MCUBOOT_KEY", Path.home() / ".config/awto/keys/awto_scope_mcuboot_ecdsa_p256.pem"))
    if key.is_file():
        out(f"[size] signing with {key}")
        return [f'-DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE="{key}"']
    out("[size] signing key not found: bundled dev key (image will not boot on the unit)")
    return []


def west_build(name, confs, limit, extra_cmake=()):
    bd = Path(os.environ.get("AWTO_CHECK_BUILD_ROOT", REPO / "tmp")) / f"check-{name}"
    env = dict(os.environ, ZEPHYR_BASE=str(ZEPHYR_WS / "zephyr"))
    env["PATH"] = f"{ZEPHYR_WS / 'zephyr' / 'scripts'}:{env['PATH']}"
    argv = ["west", "build", "-p", "always", "-b", "hantek_2d82", "--build-dir", str(bd),
            str(CODE / "app"), "--",
            f"-DEXTRA_CONF_FILE={';'.join(confs)}",
            f"-DDTC_OVERLAY_FILE={CODE / 'app' / 'boards' / 'hantek_2d82_hw.overlay'}",
            *extra_cmake]
    rc, lines = run(argv, f"west build {name}", limit, cwd=str(ZEPHYR_WS), env=env)
    return bd, rc, lines


def stage_fw(F: Findings):
    build_one(F, "fw", "hw", ("hw.conf",))


GATE_FAILS = []   # hard failures, never baselined


def stage_size(F: Findings):
    """Size gate: product image, MCUboot sysbuild, signed app vs slot0 (limits read from the build, none hardcoded)."""
    bd = Path(os.environ.get("AWTO_CHECK_BUILD_ROOT", REPO / "tmp")) / "check-size"
    env = dict(os.environ, ZEPHYR_BASE=str(ZEPHYR_WS / "zephyr"))
    env["PATH"] = f"{ZEPHYR_WS / 'zephyr' / 'scripts'}:{env['PATH']}"
    app = CODE / "app"
    argv = ["west", "build", "-p", "always", "-b", "hantek_2d82", "-d", str(bd), str(app), "--sysbuild",
            "-S", "mcuboot-hantek_2d82", "--", f"-DBOARD_ROOT={app}", f"-DDTS_ROOT={app}", f"-DSNIPPET_ROOT={app}",
            "-DEXTRA_CONF_FILE=hw.conf;lcd_dma.conf", f"-DDTC_OVERLAY_FILE={app / 'boards' / 'hantek_2d82_hw.overlay'}",
            *signing_args()]
    rc, lines = run(argv, "west build size (sysbuild)", LIMIT_S["size"], cwd=str(ZEPHYR_WS), env=env)
    region = next((int(m.group(2)) for ln in lines if (m := re.match(r"^\s*FLASH:\s+(\d+) B\s+(\d+) B\s", ln))), None)
    signed = bd / "app" / "zephyr" / "zephyr.signed.bin"
    dts = bd / "app" / "zephyr" / "zephyr.dts"
    slot = None
    if dts.exists():
        m = re.search(r"slot0_partition: partition@\w+ \{.*?reg = < 0x\w+ (0x\w+) >", dts.read_text(), re.S)
        slot = int(m.group(1), 16) if m else None
    if rc != 0 or not signed.exists() or region is None:
        why = "overflowed" if any("overflowed by" in x for x in lines) else "build failed or no signed image"
        GATE_FAILS.append(f"size gate: {why}")
        out(f"[size] FAIL: {why}")
        return
    size = signed.stat().st_size
    margin = region - size
    out(f"[size] signed app {size} B, limit {region} B (slot0 {slot} B from the devicetree), margin {margin} B ({100 * size / region:.2f} %)")
    if margin < 0:
        GATE_FAILS.append(f"size gate: signed app {size} B exceeds slot0 limit {region} B by {-margin} B")


def build_one(F: Findings, stage, name, confs):
    bd, rc, lines = west_build(name, confs, LIMIT_S[stage])
    F.parse(stage, lines)   # warnings from code/app, code/a2k_board, code/lib only
    for ln in lines:
        if "overflowed by" in ln:
            F.add(stage, "build", "ram-flash-overflow", re.sub(r"\d+", "N", ln.strip()), ln.strip())
        if re.match(r"^\s*(RAM|FLASH):", ln):
            out(f"[{stage}] {ln.strip()}")
    if rc is None:
        F.add(stage, "build", "timeout", "build hung or too slow")
    elif rc != 0:
        err = next((x for x in lines if "error" in x.lower()), "build failed")
        F.add(stage, "build", "build-failed", re.sub(r"\d+", "N", err.strip()), err.strip())
    return bd


def build_dir_with_db(prefer=("hw", "zcheck")):
    base = Path(os.environ.get("AWTO_CHECK_BUILD_ROOT", REPO / "tmp"))
    for n in prefer:
        if (base / f"check-{n}" / "compile_commands.json").exists():
            return base / f"check-{n}"
    return None


def stage_tidy(F: Findings):
    if not shutil.which("clang-tidy"):
        out("[tidy] clang-tidy MISSING")
        return
    bd = build_dir_with_db()
    if not bd:
        out("[tidy] no compile_commands.json (run the fw stage first); skipped")
        return
    db = json.loads((bd / "compile_commands.json").read_text())
    files = sorted({e["file"] for e in db
                    if (rel_path(e["file"]) or "").startswith(OURS) and e["file"].endswith(".c")})
    checks = ("-*,clang-analyzer-*,bugprone-*,-bugprone-easily-swappable-parameters,"
              "-bugprone-reserved-identifier,-bugprone-signed-bitwise,-bugprone-branch-clone,-bugprone-suspicious-string-compare,-bugprone-narrowing-conversions,"
              "-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,"
              "-clang-analyzer-optin.performance.Padding,cert-err34-c")
    extra = ["--target=arm-none-eabi", "-Wno-unknown-warning-option",
             "-Wno-unused-command-line-argument", "-Wno-error"]
    sysinc = subprocess.run(["arm-none-eabi-gcc", "-print-file-name=include"], capture_output=True,
                            text=True).stdout.strip()
    if sysinc:
        extra.append(f"-isystem{sysinc}")

    def one(f):
        argv = ["clang-tidy", "-p", str(bd), "--quiet", f"-checks={checks}",
                *(f"--extra-arg={a}" for a in extra), f]
        return run(argv, f"tidy {Path(f).name}", 240)

    out(f"[tidy] {len(files)} files, db {bd}")
    with ThreadPoolExecutor(3) as ex:
        for f, (rc, lines) in zip(files, ex.map(one, files)):
            F.parse("tidy", lines)
            if rc is None:
                F.add("tidy", rel_path(f), "timeout", "clang-tidy hung")
            elif rc != 0 and not any(WARN_RE.match(x) for x in lines):
                # compile errors (missing target headers) hide findings: surface them
                err = next((x for x in lines if "error:" in x), f"rc={rc}")
                F.add("tidy-setup", rel_path(f), "tool-error", re.sub(r"^.*error: ", "", err))


def stage_cppcheck(F: Findings):
    if not shutil.which("cppcheck"):
        out("[cppcheck] MISSING (not installed; not installing system packages): skipped")
        return
    argv = ["cppcheck", "--enable=warning,performance,portability", "--inline-suppr", "-q",
            "--template={file}:{line}: {severity}: {message} [{id}]", "--suppress=missingInclude",
            "-I", str(CODE / "lib" / "include"), "-I", str(CODE / "a2k_board" / "include"),
            str(CODE / "app" / "src"), str(CODE / "a2k_board" / "src"), str(CODE / "lib" / "src")]
    rc, lines = run(argv, "cppcheck", LIMIT_S["cppcheck"])
    for ln in lines:
        m = re.match(r"^(.*?):(\d+): (\w+): (.*) \[([\w.]+)\]$", ln)
        rel = m and rel_path(m[1])
        if rel and rel.startswith(OURS):
            F.add("cppcheck", rel, m[5], m[4], f"{rel}:{m[2]}: {m[5]}: {m[4]}")


def stage_zcheck(F: Findings):
    build_one(F, "zcheck", "zcheck", ("hw.conf", "check.conf"))


def stage_gateware(F: Findings):
    sim = REPO / "fpga" / "hantek" / "sim" / "test_scope_sim_server.py"
    if not sim.exists():
        out("[gateware] no sim test; skipped")
        return
    rc, lines = run([sys.executable, "-I", str(sim)], "gateware sim", LIMIT_S["gateware"],
                    cwd=str(sim.parent), env=dict(os.environ, PYTHONPATH=str(REPO / "fpga" / "hantek")))
    if rc != 0:
        err = next((x for x in reversed(lines) if x.strip()), f"rc={rc}")
        F.add("gateware", "fpga/hantek/sim/test_scope_sim_server.py", "sim-failed", err.strip())
    for tool in ("yosys", "verilator", "iverilog"):
        out(f"[gateware] {tool}: {'found' if shutil.which(tool) else 'MISSING'} "
            "(Diamond-free lint/synth is fit_report.py: run it by hand, it is slow)")
        break


def do_kill() -> int:
    n = 0
    for pg in (PIDS.read_text().split() if PIDS.exists() else []):
        try:
            os.killpg(int(pg), signal.SIGKILL)
            print(f"killed process group {pg}")
            n += 1
        except (ProcessLookupError, PermissionError, ValueError):
            pass
    PIDS.unlink(missing_ok=True)
    try:
        pid = int(SELF_PID.read_text())
        os.kill(pid, signal.SIGTERM)
        print(f"killed PID {pid}")
        n += 1
    except (OSError, ValueError):
        pass
    SELF_PID.unlink(missing_ok=True)
    if not n:
        print("no running instances found")
    return 0


def main() -> int:
    global _log
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--skip", default="", help="comma list of stages to skip")
    ap.add_argument("--only", default="", help="comma list of stages to run")
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("--kill", action="store_true", help="kill running check.py and its children, exit")
    a = ap.parse_args()
    if a.kill:
        return do_kill()
    skip = set(filter(None, a.skip.split(",")))
    only = set(filter(None, a.only.split(","))) or set(STAGES)
    bad = (skip | only) - set(STAGES)
    if bad:
        ap.error(f"unknown stage(s) {sorted(bad)}; stages: {STAGES}")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    PIDS.unlink(missing_ok=True)
    SELF_PID.write_text(str(os.getpid()))
    _log = open(LOG, "w")
    F = Findings()
    per_stage = {}
    for st in STAGES:
        if st in skip or st not in only:
            continue
        t0 = time.monotonic()
        before = len(F.items)
        out(f"=== stage {st}")
        globals()[f"stage_{st}"](F)
        per_stage[st] = (len(F.items) - before, time.monotonic() - t0)
    base = set(json.loads(BASELINE.read_text())) if BASELINE.exists() else set()
    if a.update_baseline:
        BASELINE.write_text(json.dumps(sorted(F.items), indent=1) + "\n")
        out(f"baseline written: {len(F.items)} findings")
        base = set(F.items)
    new = sorted(k for k in F.items if k not in base)
    out("=== summary")
    for st, (n, dt) in per_stage.items():
        out(f"  {st}: {n} finding(s) in {dt:.0f} s")
    out(f"  total {len(F.items)}, baselined {len(F.items) - len(new)}, NEW {len(new)}")
    for k in new:
        out(f"NEW {k.split('|')[0]}: {F.items[k]}")
    for g in GATE_FAILS:
        out(f"GATE {g}")
    return 1 if (new or GATE_FAILS) else 0


if __name__ == "__main__":
    sys.exit(main())
