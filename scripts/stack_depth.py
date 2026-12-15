#!/usr/bin/env python3
"""Static worst-case call depth per root, from zephyr.elf + the -fstack-usage .su files.

Build with -DCONFIG_STACK_USAGE=y first. Direct calls only: a function-pointer call ends a path,
so list each callback as its own root (ROOTS below). Log: ./tmp/logs/stack_depth.log.
Usage: stack_depth.py <build-dir> [root-regex ...]
"""
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
LOG = REPO / "tmp" / "logs" / "stack_depth.log"
SDK = Path.home() / "zephyr-sdk-1.0.1" / "gnu" / "arm-zephyr-eabi" / "bin"
EXC_FRAME = 32  # hardware-stacked R0-R3,R12,LR,PC,xPSR on every exception entry

# Context -> entry functions (callbacks the call graph cannot see through).
ROOTS = {
    "isr": [
        r"^keypad_scan$", r"^dma_cb$", r"^tx_dma_cb$", r"^uart_isr$", r"^usb_dc_stm32_isr$",
        r"^dma_stm32_irq_handler$", r"^uart_stm32_isr$", r"^sys_clock_announce$",
        r"^z_timer_expiration_handler$", r"^usb_irq$", r"^cdc_irq$",
    ],
    "thread": [
        r"^shell_thread$", r"^main$", r"^bg_thread_main$", r"^acq_thread$", r"^chan_scale$", r"^chan_scale_q$", r"^meas_item_q$", r"^wav_data_q$", r"^wav_preamble_q$", r"^scope_acq_fresh$", r"^core_rst$", r"^stock_fpga_afe_set$", r"^ufm_read$", r"^stock_fpga_cap_config$", r"^stock_fpga_cap_read$", r"^stock_fpga_cap_poll$", r"^scope_acq_afe$", r"^stock_capture$", r"^aw2_capture$", r"^usb_thread$",
        r"^front_work_fn$", r"^check_work_fn$", r"^fade_in_fn$", r"^work_queue_main$",
        r"^usb_dc_stm32_isr_lower_half$", r"^cdc_acm_irq_callback_work_handler$",
        r"^tx_work_handler$", r"^z_thread_entry$",
    ],
}


def tool(name):
    return str(SDK / f"arm-zephyr-eabi-{name}")


def load_su(build):
    su = {}
    for p in build.rglob("*.su"):
        for line in p.read_text(errors="replace").splitlines():
            parts = line.split("\t")
            if len(parts) < 3:
                continue
            name = re.sub(r"\(.*", "", parts[0].split(":")[-1].strip().split()[-1])
            su[name] = max(su.get(name, 0), int(parts[1]))
    return su


def load_calls(elf):
    out = subprocess.run([tool("objdump"), "-d", "--no-show-raw-insn", str(elf)],
                         capture_output=True, text=True, check=True).stdout
    calls, cur = {}, None
    for line in out.splitlines():
        m = re.match(r"^[0-9a-f]+ <(.+)>:$", line)
        if m:
            cur = m.group(1)
            calls.setdefault(cur, set())
            continue
        m = re.search(r"\t(?:bl|b\.w|b)\s+[0-9a-f]+ <([^>+]+)(?:\+0x[0-9a-f]+)?>", line)
        if m and cur and m.group(1) != cur:
            calls[cur].add(m.group(1))
    return calls


def depth(fn, calls, su, memo, path):
    if fn in memo:
        return memo[fn]
    if fn in path:
        return (0, [fn + " (recursion)"])
    best = (0, [])
    for c in calls.get(fn, ()):
        d = depth(c, calls, su, memo, path | {fn})
        if d[0] > best[0]:
            best = d
    res = (su.get(fn, 0) + best[0], [fn] + best[1])
    memo[fn] = res
    return res


def main():
    build = Path(sys.argv[1])
    extra = sys.argv[2:]
    su, calls, memo = load_su(build), load_calls(build / "zephyr" / "zephyr.elf"), {}
    LOG.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    for ctx, pats in ROOTS.items():
        for fn in sorted(f for f in calls if any(re.search(p, f) for p in pats + extra)
                         and any(re.search(p, f) for p in pats)):
            d, chain = depth(fn, calls, su, memo, frozenset())
            add = EXC_FRAME if ctx == "isr" else 0
            lines.append((d + add, ctx, fn, " > ".join(chain[:8])))
    lines.sort(reverse=True)
    text = "\n".join(f"{n:5d} B  {c:6s} {f:36s} {ch}" for n, c, f, ch in lines)
    LOG.write_text(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
