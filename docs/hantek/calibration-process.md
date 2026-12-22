# Calibration — 2D82AUTO

## Our calibration (aw2)

Issue awto-2000#246. Source: `code/app/src/cal_run.c`; capture path `scope_acq_cal_*` in `scope_acq_hw.c`.

- Principle: everything is linear; measure, change once, confirm. No search, no settle-until-agree loop.
- Setup: AWG output wired to CH1, the DMM input and, optionally, CH2. The run turns both channels on at DC coupling. The AWG plays a DC level as a 12-bit table code; the AWG cal is MCU maths only.
- Capture: forced trigger once the ring is full at 250 MSa/s, newest 512 ring bytes (even bytes = ADC A, the interleave reference), ~0.9 ms per frame; 20 frames 2 ms apart (two mains periods) per reading.
- Stage 1, AWG vs DMM: DCV at -2, 0, +2 V (gain) and mV range at 0 and +300 mV (offset to 0.1 mV); x = volts of the played DAC code, so DAC quantisation is not an error. Stored as gain Q15 + offset uV. The DMM is not used again.
- Stage 2, scope per range, high to low: nominal offset word (stock typical) -> capture at AWG 0 -> change the word by error / words-per-code -> confirm (a third capture only if the confirm is outside +-1 code). The zero trim (1/16 code) stores the residual, averaged over 3 captures.
- Gain: AWG at +-level (+-3 div, max 2 V) per range, raw gain = codes / nominal. One gain per attenuator group (10-200 mV, 500 mV-10 V; amplifier steps taken as exact), span-weighted over the ranges with >= 25 codes per side and >= 50 mV/div (10/20 mV/div carry 16-32 codes rms noise per sample and clip at +-3 div). 5 V and 10 V take the group gain; no high voltage needed.
- Settle times: PWM offset word 28 ms (measured step response, 22 ms x 1.25); AWG DC step 2 ms (first 1 ms frame is settled); DMM frame 2 after an AWG change (250 ms frames); relays 50 ms pulse + 50 ms settle (stock values, `fpga_afe_set`).
- Stage 3, verify (last stage of `cal run`): 7 AWG points vs DMM (+-2 V); per range 9 AWG points across the span, line fit: gain error, offset at 0 V, INL (max deviation), all in codes. Limits: offset 0.5 code, INL 1 code, gain 1 % (>= 50 mV/div), each + 3 x the standard error of the readings; INL also + the AWG's own deviation inside the span. FAIL marks the record invalid and saves that.
- Time (measured 2026-12-21, CH1): AWG 4.6 s (DMM frames) + scope 3.7 s + store 5 ms = 8.4 s; verify 11.4 s (AWG 5.2 s, scope 6.2 s). Run limit 14 s each, from the measured times x 1.25.
- Records (UFM log, `persist.h`): `persist_cal_awg` v2 {valid, gain_q15, offset_uv, cond}; `persist_cal_scope` v3 {valid, ch_mask, cond, dac[2][10] offset word, offset[2][10] zero trim 1/16 code, gain_q15[2][10], b_gain_q15[2][10], b_add[2][10] 1/16 code}; `cond` = {unix_s, seq, temp_c10, vbat_mv}.
- Use: `fpga_awg_volts` applies the AWG cal; `fpga_afe_apply` writes the range's offset word; `scope_acq_cal_gain` and `meter.c` apply gain and trim.
- Shell: `cal run [unix]`, `cal verify`, `cal vtable`, `cal status`, `cal abort`, `cal show`, `cal diff`, `cal times`.
- SCPI: `:CALibrate:STARt [unix]`, `:STATus?`, `:ABORt`, `:VERify:STARt`, `:VERify?`, `:TIMes?`, `:SHOW?`, `:DIFF?`, `:VALid?` (details in `scpi.md`). Same text lines as the screen and the shell.
- Bench: `awto-2000/scripts/cal_bench.py run|vverify|verify|all` (SCPI only; regression test for the cal SCPI path); `awto-2000/scripts/cal_screen_bench.py` (screen, `ui cal` shell calls + LCD shots).
- From the scope: Menu > Calibrate (screen `screen_cal.c`; keys UP/DOWN select or scroll, ENTER do, F4 or LEFT back, F4/ENTER abort while running).
  - Wiring page first: AWG out to CH1 and to DMM V/COM. Items: Run calibration + verify, Verify only, View cal values, What changed.
  - Progress: stage n/N and name, step, elapsed, stage times. Result: PASS/FAIL, total time, per-range INL, gain error, offset; F1 changes, F2 values.
  - View cal values: record state, run no., temp, vbat, AWG gain/offset, group gains, word and zero per range, last verify (date shows "unknown": no RTC, the host passes unix time to `cal run`).
  - What changed: old>new and delta against the record before the last run (RAM copy; nominal words and unity gains when there is none, e.g. first run since boot). Moves below 0.5 code (words, zero), 0.2 % (scope gain), 0.1 % (AWG gain), 1 mV (AWG offset) collapse into "N values unchanged". The factory values are not compiled in, so there is no comparison with them.
  - An abort before the store leaves the previous record; the screen then shows the stored record. After the store only the verify can still be aborted.
  - Bench path: `ui cal open|run|verify|show|diff|result|abort|back` (UART shell) calls the same handlers as the keys.
- External reference hook (#334): every reference reading goes through `ref_uv()` in `cal_run.c` (today the built-in DMM); an external DMM/source will supply it there, e.g. firmware sets the level, reports "waiting for reference", host answers `:CALibrate:REFerence <V>`.
- ADC B (odd ring bytes) is trimmed onto A per channel and range: gain from the +-level spans, offset from the 0 V means of the same captures; stored in the scope record (`b_gain_q15`, `b_add`) and applied per sample in the MCU (`scope_acq_stream.c`, #340). Shell `adcab` shows it, `adcab cap` measures it.
- No test signal on a channel after CH1 (raw gain at 500 mV/div outside 0.5..2.0 = the stored q15 range 0x4000..0xFFFF, or the zero unreachable): that channel stays uncalibrated, the run reports `CH2 uncal: no signal`; any other CH2 failure reports `CH2 uncal: failed`. CH1 failing fails the run. Shell `cal blind <1|2|off>` plays 0 V in that channel's stage (bench test of this check).
- Uncal flags (values run on nominal gain and offset words): `:CALibrate:VALid?` = CH1,CH2,AWG (1 = valid record covers it); `:CAL:SHOW?` lists `CHn UNCAL`; verify text ends `CH2 uncal`; scope screens mark the channel (`U` / `u`), home screen row CH1/CH2 `UNCAL`. Verify PASS/FAIL covers every calibrated channel.
- Verify limitation (#334): the scope check uses the same AWG model and DMM the cal used, so a common error (DMM gain, AWG model) is invisible. Shown on the cal screen.
- Die temperature (`~` prefix on screen and in the record text) is the datasheet typical V25 and slope, not calibrated.
- Known limits: dual-channel mode not calibrated.

## Stock firmware (reference only; not used by aw2)

Companion to [`firmware-calibration.md`](firmware-calibration.md) (data layouts, storage map) and
[`hardware-calibration.md`](hardware-calibration.md) (FPGA registers, DAC path). This doc traces the
**runtime process**: what runs, in call order, when the scope calibrates itself, boots, or is
calibrated over USB. Line numbers refer to
`vendors/hantek/2d82/firmware/2d82-20210818/analysis/decompiled_named.c`.

There are three distinct calibration flows:

1. **Interactive self-calibration** — `fw_calibrate` (0x08018c18), the offset/gain sweep the user triggers.
2. **Boot restore** — cal data read from the FPGA's UFM into RAM at startup; STM32-flash copies load only when a UFM flag is not 1.
3. **USB calibration** — the PC writes cal factors; stock persists them to the UFM (or MCU flash for the DAC table / name table).

---

### 1. Interactive self-calibration — `fw_calibrate`

Triggered from the scope UI (physical F1 with the CH-param cursor at index 4 — see
`fw_recall_default_settings` / `ptr_scope_param_cur`, and the **hang caveat** at the end). This is a
closed-loop routine: it drives the FPGA vertical-offset DAC, captures the resulting ADC level, and
**binary-searches the DAC code** until the measured trace sits at a target pixel position. It does
this for every (pass × channel × gain-step × offset-target) combination, then persists the results.

#### 1a. Setup (26203–26236)

```
save ch1/ch2 gain-range steps + tb_index (restored on exit)
tb_index = 7                              → fastest timebase for a stable flat capture
fw_apply_capture_mode(); redraw timebase
enable HF-reject (g_trigger_config_block+0x1e = 1)
if acq_mode is INTERLEAVE or FAST → force ACQ_MODE_NORMAL (single-shot, not interleaved)
g_cali_busy_flag = 1                      → blocks re-entry / other consumers
draw "Calibrating" string (fw_gfx_draw_string_raw, ptr_cali_str_calibrating)
ch1/ch2 coupling = CH_COUPLING_DC         → cal is done DC-coupled
fw_apply_ch1_coupling(); fw_apply_ch2_coupling()
fw_cali_set_trigger_flag(1)
```

The enum names (`ACQ_MODE_INTERLEAVE`, `CH_COUPLING_DC`) come from the struct-field enums — the raw
firmware stores 0/1/2 here.

#### 1b. The three nested loops (26239–26413)

```
for cal_phase in 0, 1:                    # 0 = single-channel, 1 = dual-channel (cal-table `mode`)
    for ch_idx in 0 (CH1), 1 (CH2):
        select per-(phase,ch) timebase init:
            phase0,ch0 → fw_scope_timebase_interleave_init
            phase0,ch1 → fw_scope_timebase_ch2_only_init
            phase1     → fw_scope_timebase_config_init
        for gain_step in 9 down to 0:      # 10 vertical-gain ranges, coarse→fine
            skip if that channel's on_flag == 0
            set that channel's gain_range_step = gain_step; fw_apply_ch_frontend()
            tolerance = 2 for gain_step ≤ 2, else 0   # looser convergence at low gain
            for offset_target_idx in 0, 1, 2:         # three target levels ↓
```

`cal_phase` counts 0, 1, then **2 triggers the finish/save branch** (the `if (1 < cal_phase)` at
26240). Phase 0 calibrates the single-channel configuration (interleave / CH2-only timebase init),
phase 1 the dual-channel configuration; this is the same index (active channels - 1) that
`fw_scope_ch1_voffset_apply` uses to read the table. Coupling is forced DC for the whole routine
(26232): the phases are not AC/DC.

#### 1c. The binary search (26311–26408) — the heart of it

For each **offset target** the routine drives a different vertical position and searches for the DAC
code that lands the trace there:

| `offset_target_idx` | `target_position` (ADC px) | stored at `g_scope_cali_block +` |
|---|---|---|
| 0 | **+100** | `mode*0x50 + ch*0x28 + step*4 + 0xa0` |
| 1 | **−100** | `mode*0x50 + ch*0x28 + step*4 + 0x140` |
| 2 | **0** (GND) | `mode*0x50 + ch*0x28 + step*4 + 0x000` |

The search itself (26333–26388):

```
search_lo = search_hi;  search_hi = span + search_lo;  search_mid = search_hi >> 1
anti-stall: if search_mid repeats 5× (stall_count), force a jump to break oscillation
if F2 pressed (keycode == 3) → abort: restore scope, clear trigger flag, return
write DAC:  ch0 → fw_fpga_ch1_voffset(mid & 0xff, hi>>9 & 0xff)   # FPGA REG 0x0a, 16-bit LE
            ch1 → fw_fpga_ch2_voffset(...)                        # FPGA REG 0x0c
fw_delay_ms(50)                          # relay/DAC settle
re-arm trigger, wait for a completed capture (fw_apply_trigger_settings loop)
fw_scope_wave_process(ch, 0x4b0, &measured_level, ...)   # capture + measure mean level
error = |measured_level − target_position|
converged if error ≤ tolerance → store search_mid, next target
else narrow the search window by the sign of the error (with the stall override)
```

So the stored cal value is the **DAC midpoint code** that centres the trace at +100 / −100 / 0 ADC
for that gain step. `fw_fpga_ch1_voffset` writes FPGA SPI REG 0x0a (offset-binary, 0x8000 = 0 V) —
this is the one place cal data reaches live hardware through a runtime register; everything else is
MCU-side software correction applied at capture time.

The on-screen `fw_printf_1arg(ptr_cali_fmt_*)` calls (search / up / down / zero / ch1_gnd / ch2_gnd)
emit the UART/telemetry progress lines you see during a cal run.

#### 1d. Finish + persist (26240–26275, the `cal_phase ≥ 2` branch)

```
fw_scope_ch2_display_init(); re-arm; fw_draw_waveform_panel()
capture GND reference per channel:
    fw_scope_wave_process(0, ...) → g_scope_cali_block + 0x1e0   (CH1 GND level)
    fw_scope_wave_process(1, ...) → g_scope_cali_block + 0x1e4   (CH2 GND level)
fw_scope_display_init_all()
fw_fpga_write_config(0)          → read-modify-write the MachXO2 UFM: replace the 0x1f8 B DAC sub-block, set flag +0x2f5
fw_scope_config_save_flash()     → also write the 0x1f8 B block to STM32 flash 0x0806F000 (boot fallback copy)
draw result box + PASS/FAIL:
    display_mode_cur == 0 → "Completed" / "press key" strings
    display_mode_cur == 1 → PASS glyph table / FAIL glyph table
wait for any keypress (fw_keypad_code_read loops until non-zero)
fw_cali_setup_scope(saved_tb_index, saved_ch1_gain, saved_ch2_gain)   # restore pre-cal state
fw_cali_set_trigger_flag(0); return
```

Result status lives in `g_cali_result_status` (a `ScopeParamLimits*`): field `+0xe` 0 = OK path
(Completed string), 1 = PASS/FAIL glyph path.

#### Data landing map (per gain step, both passes)

```
g_scope_cali_block + mode(cal_phase)*0x50 + ch_idx*0x28 + gain_step*4 +
    0x000  → zero-target DAC code   (offset_target_idx 2)
    0x0a0  → +100-target DAC code   (offset_target_idx 0)
    0x140  → −100-target DAC code   (offset_target_idx 1)
g_scope_cali_block + 0x1e0/0x1e4    → CH1/CH2 GND reference (captured once at finish)
UFM image (g_cali_main_struct_ptr) + 0x2f4/0x2f5/0x2f6 → volt/scope/DMM valid flags (not in g_scope_cali_block)
```

Later, `fw_scope_ch1_voffset_apply` linear-interpolates between these three ref points (+100 / 0 /
−100) to compute the live DAC code for any user vertical position — that is how the cal result is
consumed in normal operation.

---

### 2. Boot restore

Runs from `fw_app_main` (decompiled_named.c ~48395) before the event loop:

```
fw_cali_apply_ch1()        → memcpy 0x130 B (7-slot name table) MCU flash 0x0805C800 → SRAM 0x2000CB90;
                             returns -1 if byte +1 != 1 → fw_acq_config2_init(-1) resets the table
fw_fpga_config_restore()   → read 0x31 UFM pages over SSPI, split into scope DAC / volt / DMM sub-blocks
                             (unconditional; no flag check on the read itself)
flag +0x2f5 != 1 → fw_scope_config_load_flash()   0x1f8 B from MCU flash 0x0806F000 → g_scope_cali_block
flag +0x2f4 != 1 → fw_cali_volt_data_dump()       0xec B from MCU flash 0x08059800 → SRAM 0x2000CCC0
flag +0x2f6 != 1 → fw_cali_apply_ch2()            0x10 B from MCU flash 0x0806A000 → SRAM 0x2000D268
fw_cali_verify_checksum(3) → restore scope-state slot 3 ([+0] == 1) or run default setup
post-load checks           → volt byte +0 != 1: gains reset to 1.0; DMM factor NaN/disabled: reset to 1.0
```

- Neither `fw_cali_apply_ch1` nor `fw_cali_apply_ch2` writes an FPGA register; names are misleading.
- The vertical-offset DAC write happens later via `fw_scope_ch1_voffset_apply` / `fw_apply_ch2_position`; ADC gain correction is applied per sample at capture time.
- With no FPGA fitted the UFM read returns no data (flags 0xFF), so all three MCU-flash fallbacks run.

---

### 3. USB calibration protocol

Handled by `fw_usb_cali_write_handler` / `fw_usb_cali_read_handler` under `fw_usb_cmd_parser`
(bank byte = `USB_BANK_CALI` = 3):

```
cmd 0x0b sub 1..6  → DAC table region in g_scope_cali_block (sub 6 also fw_scope_config_save_flash → MCU flash 0x0806F000)
cmd 0x06/0x07/0x09 → volt block (gain floats / DDS cal / serial) → fw_fpga_write_config(1) → UFM
cmd 0x0e/0x0f      → DMM DCMA / ACMA factor → fw_fpga_write_config(2) → UFM
cmd 0x0c slot 6    → fw_cali_save_to_flash(): 0x130 B name table → MCU flash 0x0805C800
```

- `fw_fpga_write_config(0)` is used only by `fw_calibrate`; the USB `0x0b` path does not write the UFM.
- Per-sub-command table: firmware-calibration.md section 5.

---

### Known hang — `fw_calibrate` can get stuck

The binary search can fail to converge and spin (>1000 non-converging "search" prints). Reproduced
2026-07-13 with only valid in-range USB commands. The exact path that reaches `fw_calibrate` with the
CH-param cursor == 4 is fragile — a USB path can set the cursor to 4 without a physical press
(`ptr_scope_param_cur`), and then any event landing in `fw_recall_default_settings` with cur == 4
fires `fw_calibrate` unconditionally (26-line note at `fw_recall_default_settings`). Recovery needs a
physical F2 (the keycode==3 abort at 26348) or an SWD reset — there is no USB-only recovery. Full
detail: `vendors/hantek/2d82/docs/hardware/bugs/usb-cmd16-hang.md`.

The convergence guard that *should* prevent the spin is the `stall_count` anti-oscillation logic
(26337–26345, 26371–26387): if `search_mid` repeats 5×, it forces a window jump. The hang implies a
case where the measured level never reaches tolerance even after the jump — most likely when the ADC
capture returns a level that the DAC range cannot reach (e.g. no signal / wrong frontend state), so
every candidate is equally wrong and the search oscillates between two non-converging endpoints.

---

### Where this connects to the emulator

Under Renode, `fw_calibrate` will call `fw_fpga_ch1_voffset` (SPI write) → `fw_delay_ms(50)` →
`fw_scope_wave_process` (which reads back captured samples). To make the search *converge* in
emulation, the FPGA/ADC stub must return a `measured_level` that responds monotonically to the DAC
code just written — otherwise it hits exactly the non-convergence hang above. The screen-capture
harness (`code/renode/hantek_emu.py`) can drive to the cal screen and snapshot the "Calibrating" /
PASS-FAIL panels; making the search *complete* is a separate step that needs the stub to model the
DAC→ADC transfer, not just ACK the SPI writes.
