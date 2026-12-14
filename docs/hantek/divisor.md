# FPGA Timebase Divisor and Arm Tables (stock V07)

- `sample_rate = 500 MHz / (arm + 1) / (div + 1)`.
  - `div` → REG `0x0f` (`fw_fpga_timebase_div`); `arm` → CTRL `[0xc8][0x07][arm]` (`fw_fpga_arm_capture`).
  - Bench-measured on CH2 with the AWG looped back, awto-2000#237 (`stock_rate_probe.py`).
- Tables read live over SWD from stock build 2021090901 (2026-12-14). In the decompiled 20210818 build the divisor table is at SRAM `0x20001FC0` (`g_timebase_div_table`); in 2021090901 it is at `0x20001B74`. Both are `.data`-initialised, read-only at runtime.

| tb | arm | base | div | rate |
|---|---|---|---|---|
| 0–5 | 0x03 | 125 MS/s | 0 | 125 MS/s |
| 6–7 | 0x04 | 100 MS/s | 0 | 100 MS/s |
| 8 | 0x04 | 100 | 1 | 50 MS/s |
| 9 | 0x04 | 100 | 4 | 20 MS/s |
| 10 | 0x31 | 10 | 0 | 10 MS/s |
| 11 | 0x31 | 10 | 1 | 5 MS/s |
| 12 | 0x31 | 10 | 4 | 2 MS/s |
| 13… | 0x31 | 10 | 9, 19, 49, 99 … 49999999 | 1 MS/s … 0.2 S/s (1-2-5, to tb 33) |

- Second table set (mode byte == 2): arm `0x03` ×6 then `0x04`; divisors `0` ×8, then 1, 4, 9 … 499999999.
- tb 0–7 run at the base rate; the faster displayed timebases rely on single-channel interleave (REG 0x0e bit0) and display decimation (untested, awto-2000#249).
- Per-model bandwidth (2D42/72/82): where the limit lives is unverified; only the 2D82's tables have been read.
- Superseded: the 2026-07 "`0x20001FC0` is not a divisor table" result read the wrong build's address; the `250 MS/s / (div + 1)` formula had no pre-divider.
