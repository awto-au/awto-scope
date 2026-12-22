"""Shared infrastructure of check.py: paths, child-process runner with stall/limit kill, findings, log."""
import os
import queue
import re
import signal
import subprocess
import threading
import time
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

STALL_S = 60   # no output line for this long = hung (shared dev box rule)
# Overall limits: 3x measured cold worst case on a loaded host (load ~8), per stage.
LIMIT_S = {"host": 60, "health": 30, "tidy": 900, "cppcheck": 300, "fw": 300, "size": 600, "zcheck": 300, "gateware": 120}

WARN_RE = re.compile(r"^(?P<file>/?[^\s:]+):(?P<line>\d+):(?:\d+:)? (?P<sev>warning|error): (?P<msg>.*)$")
_log = None


def open_log():
    global _log
    _log = open(LOG, "w")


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


GATE_FAILS = []   # hard failures, never baselined
