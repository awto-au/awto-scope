# Calibration Data Format — 2D82AUTO Firmware

- Reversed from stock `fw_calibrate` (0x08018c18), `fw_fpga_write_config` (0x08016c70), `fw_fpga_config_restore` (0x08016dc8) and related functions.
- Layouts only: no values from any unit are recorded here.
- Runtime flow: [calibration-process.md](calibration-process.md). Registers, serial/model string, bandwidth-limiter test: [hardware-calibration.md](hardware-calibration.md).

---

## Where calibration is stored

- **Primary store: the MachXO2 FPGA's UFM** (User Flash Memory, non-volatile block inside the FPGA).
  - Read at every boot over SSPI (CS = PB4) by `fw_fpga_config_restore`: `0x74 08` enable, busy poll, `0x47` LSC_INIT_ADDR_UFM, `0xCA` LSC_READ_UFM x 0x31 pages (16 B each), `0x26` disable.
  - Written by `fw_fpga_write_config(sel)`: read all 0x31 pages, patch one sub-block, `0x0E` ISC_ERASE with mask `0x08` (UFM only), `0x47`, then 0x30 x `0xC9` page program (`fw_machxo2_prog_ufm_page`, 768 B).
  - The bitstream (config flash) is never touched by either path.
  - No FPGA fitted (no daughterboard): the SSPI reads return no data (flags observed 0xFF on a bench unit, gain floats NaN), so all flags are != 1 and stock falls back to the MCU-flash copies below.
- **MCU flash (STM32F103 internal) holds fallback copies**, used only when the UFM validity flag for that sub-block is not 1.
- Sub-block map (UFM offset = offset in the 0x2f8 RAM image `g_cali_main_struct_ptr`, SRAM `0x2000BA5C`):

| Sub-block | UFM range | SRAM destination | MCU-flash copy | MCU-flash writer |
|---|---|---|---|---|
| Scope DAC cal (`g_scope_cali_block`) | `0x000..0x1f7` | `0x2000BF78` | `0x0806F000..0x0806F7FF`, 0x1f8 B | `fw_scope_config_save_flash` (0x08018a6a) |
| Volt cal (gain floats, DDS, serial) | `0x1f8..0x2e3` | `0x2000CCC0` | `0x08059800`, 0xec B | none found: read-only fallback |
| DMM current factors | `0x2e4..0x2f3` | `0x2000D268` | `0x0806A000`, 0x10 B | none found: read-only fallback |
| Validity flags | `0x2f4..0x2f6` | `g_cali_main_struct_ptr` only | n/a | n/a |

- `fw_fpga_write_config` is read-modify-write: it memsets the image, reads all 0x31 UFM pages back over it, then replaces only the selected sub-block (full 0x1f8 / 0xec / 0x10 B, including internal gaps) and its flag. Other sub-blocks and `+0x2f7` round-trip unchanged.
- Nothing writes the MCU-flash volt/DMM copies. They hold whatever was programmed externally (erased 0xFF on units that never had them).
- Unrelated to calibration: `g_cali_ram_buf` (0x130 B at MCU flash `0x0805C800`, section 2) and the three scope-state slots (section 6).

---

## 1. Scope DAC calibration block (`g_scope_cali_block`) — 0x1f8 bytes

- Written by `fw_calibrate` (UFM via `fw_fpga_write_config(0)`, then MCU flash via `fw_scope_config_save_flash`).
- Also written by USB cal write cmd `0x0b` (section 4); sub 6 additionally calls `fw_scope_config_save_flash`.
- Shared SRAM buffer: `g_scope_cali_block`, `g_cali_table` and `g_volt_cali_table_ptr` all resolve to `0x2000BF78`.

### 1a. Vertical-offset DAC table, `+0x000..+0x1df`

- `fw_calibrate` binary-searches the FPGA vertical-offset DAC (REG 0x0a CH1 / 0x0c CH2) per gain step for three ADC targets: 0, +100, -100 counts.
- int32 entry address: `mode*0x50 + ch*0x28 + step*4 + ref_base`.

| Field | Values |
|---|---|
| `mode` | 0 = single-channel, 1 = dual-channel (= active channels - 1, as indexed by `fw_scope_ch1_voffset_apply` / `fw_apply_ch2_position`) |
| `ch` | 0 = CH1, 1 = CH2 |
| `step` | 0..9 gain step (V/div index, 10 steps) |
| `ref_base` | `0x000` zero (ADC code 128), `0x0a0` +100 counts, `0x140` -100 counts |

- `fw_calibrate` phases are single/dual channel, not AC/DC; coupling is forced DC for the whole routine.
- DAC word is 16-bit offset-binary (`0x8000` = 0 V); sent as `lo = dac & 0xff`, `hi = dac >> 8`.
- Consumer: `fw_scope_ch1_voffset_apply` (0x080108ec) / `fw_apply_ch2_position` (0x08010b40) interpolate linearly between the three codes using the position in ADC counts.

### 1b. Ground levels and gaps

- `+0x1e0` int32 CH1 GND level, `+0x1e4` int32 CH2 GND level: ADC counts measured at the end of `fw_calibrate`.
- `+0x1e8+ch` (byte) and `+0x1ec+ch*4` (int) are per-channel interleave phase flag / delta, read by `fw_fpga_capture_process` via `g_cali_interleave_tbl_ptr`.
- `+0x1f4` (500) != 1 at boot triggers `fw_scope_cali_block_clear`, which clears `+0x1e8..+0x1f0` and `+0x1f4`.
- Whether these bytes are written back by any normal save is not traced; they are part of the sel=0 copy, so they persist across UFM rewrites unless cleared.

---

## 2. Volt-cal block (`g_volt_cali_ram_buf`) — 0xec bytes at SRAM `0x2000CCC0`

- UFM `+0x1f8`, MCU-flash fallback `0x08059800` (loaded by `fw_cali_volt_data_dump` when flag `+0x2f4` != 1).
- Gain table address: `base + mode*0x50 + adc*0x28 + step*4 + 4` (`mode` as in 1a, `adc` = channel index 0 = CH1, 1 = CH2, per the single-channel path's `param_3`).

```
+0x000  u8      validity byte; != 1 at boot -> fw_volt_cali_float_table_init (all gains = 1.0)
+0x004  float[2][2][10]   per-slice gain, mode x adc x step   (to +0x0a3)
+0x0a4  u8      AWG cal valid (UFM 0x29C); != 1 at boot -> fw_awg_reset_state (scale 1.0, trim 0)
+0x0a8  float   AWG amplitude cal scale (UFM 0x2A0), USB cal sub 7 "dds_cali_data"
+0x0ac  float   AWG offset trim, volts (UFM 0x2A4), USB cal sub 7 "dds_horiz_cali_data"
+0x0b0  flag byte (!= 1 -> fw_volt_cali_table_tail_set)
+0x0b4  current-shunt cal float,  written by USB cal sub 8
+0x0b8  char[32]  unit serial string (also selects the model name, see hardware-calibration.md)
```

- Gain use (`fw_acq_read_correct_samples`, 0x0801e314): `scaled = (raw - voffset_baseline - 0x80) * gain[mode][ch][step]`; per-channel, per-V/div gain trim in codes (not per ADC slice; slice skew is the separate interleave delta at `+0x1e8/+0x1ec`).
- Access by case: single-channel CH1 `+4`, CH2 `+0x2c`; dual-channel CH1 `+0x54`, CH2 `+0x7c`.
- AWG use (awto-2000#245): REG1c amplitude = `trunc(A_peak * scale / 2.5 * 32767)` (`fw_awg_set_amplitude_word`); REG1e offset = `32767 - (off + trim) * scale / 2.5 * 32767` (`fw_awg_set_offset`). A_peak and off are open-circuit volts; register detail in [fpga-spi.md](fpga-spi.md#reg-0x1c--awg-amplitude).
- Hardware peak = word / 32767 * 2.5 / scale: scale < 1 compensates an output stage with gain > 1. Example unit: scale 0.9053, trim -0.0255 V → 2.0 V peak = 0x5CB2, 0 V = 0x812D.
- aw2 use: `persist_stock_cal()` reads these floats (UFM pages 31..41, read-only) into Q15; `scope_acq` applies single-channel CH1 gain to each capture and trigger readouts convert with `a2k_cal_fwd/inv` (awto-scope#1). Volts = (code - 128) * gain * mV/div / 25.
- Offsets `+0x0a4..+0x0b7` come from the USB write handler (`g_usb_cali_wave_ptr` = this block) and the post-load flag checks; the `+0x0a4` / `+0x0b0` flag roles are from `g_cali_flag_block` and are not traced further.

---

## 3. DMM calibration block — 0x10 bytes at SRAM `0x2000D268` (`g_dmm_cali_param_ptr`)

- UFM `+0x2e4`, MCU-flash fallback `0x0806A000` (`fw_cali_apply_ch2`, which is a plain 16-byte copy and does not touch scope CH2 or the FPGA).

```
+0x00  u32    dcma_enable      (set by USB cal sub 0x0e)
+0x04  float  DCMA_Cal_Factor  (DC milliamp; packet u16 scaled by 1/4.5)
+0x08  u32    acma_enable      (set by USB cal sub 0x0f)
+0x0c  float  ACMA_Cal_Factor  (AC milliamp; packet u16 scaled by 1/4.5)
```

- Both write via `fw_fpga_write_config(2)`.
- After load, if an enable word is not 1 or its factor is NaN / out of range, the factor is reset to 1.0 (checked in `fw_app_main`).

---

## 4. Validity flags — `g_cali_main_struct_ptr + 0x2f4..0x2f6`

| Flag | Set by | Getter | Boot action when != 1 |
|---|---|---|---|
| `+0x2f4` volt | `fw_fpga_write_config(1)` | `fw_cali_other_flag_get` | `fw_cali_volt_data_dump`: copy 0xec B from MCU flash `0x08059800` |
| `+0x2f5` scope | `fw_fpga_write_config(0)` | `fw_cali_zero_flag_get` | `fw_scope_config_load_flash`: copy 0x1f8 B from MCU flash `0x0806F000` |
| `+0x2f6` DMM | `fw_fpga_write_config(2)` | `fw_cali_htx1_flag_get` | `fw_cali_apply_ch2`: copy 0x10 B from MCU flash `0x0806A000` |

- The flags live only in the UFM image buffer (not in SRAM `0x2000BF78`).
- With no FPGA all three flags are != 1, so all three fallbacks run and load whatever MCU flash holds (erased flash is 0xFF bytes, i.e. float NaN gains).

---

## 5. USB calibration protocol (bank `0x03`)

Write side, `fw_usb_cali_write_handler` (0x08031c40), selector byte[4]:

| Sub | Target | Persistence |
|---|---|---|
| `0x06` | volt-cal gain floats `+0x04..` (int16 fields scaled to float; scale constants unresolved), sets `+0x00` = 1 | `fw_fpga_write_config(1)` (UFM) |
| `0x07` | AWG cal: scale `+0xa8` = u16 `[7..8]` × k / 4.5, trim `+0xac` = u16 `[5..6]` × k / 6400 (negative if `[9]` = 1); re-applies REG1c/REG1e | `fw_fpga_write_config(1)` |
| `0x08` | current-shunt cal `+0xb4` | none seen |
| `0x09` | 32-byte serial to `+0xb8` | `fw_fpga_write_config(1)` |
| `0x0b`, [5]=1..6 | DAC table (`g_scope_cali_block`, below) | sub 6 only: `fw_scope_config_save_flash` (MCU flash); no UFM write |
| `0x0c`, [5]=n | 7-slot name table (`g_cali_ram_buf`, section 6) | n = 6: `fw_cali_save_to_flash` (MCU flash) |
| `0x0e` / `0x0f` | DMM DCMA / ACMA factor | `fw_fpga_write_config(2)` |

- Sub `0x0b` band n writes int32 entries at `ref_base + mode*0x50 + ch*0x28 + step*4`; band meanings (1..6 = +100 single/dual, -100 single/dual, zero single/dual; debug strings `bias_up0/up1/dn0/dn1/z0/z1`) are in [usb-protocol.md](usb-protocol.md#system--calibration-read-bank-0x03-flag-0x01).
- Older "DC_1x / DC_10x / AC_low / AC_mid / AC_hi1 / AC_hi2" names are wrong: the offsets match the DAC table of section 1a, not probe or frequency bands.
- Sub `0x05` (remote control) and `0x0a` (`fw_scope_full_reinit(10)` = `dsoFactorySetup`, effect not traced) are not calibration stores: see [usb-protocol.md](usb-protocol.md#system--calibration-write-bank-0x03-flag-0x00).
- Read side, `fw_usb_cali_read_handler` (0x08032a00), selectors: `0` current function (ui_mode), `1` UID, `6` key queue, `7` AWG present, `9` serial, `0xa` version, `0xb` table by band (low 16 bits), `0xc` FPGA ident. Selectors 2..5, 8, 0xd+ have no case (stale resend). Reply formats: [usb-protocol.md](usb-protocol.md#system--calibration-read-bank-0x03-flag-0x01).
- `fw_usb_cali_write_handler` `0x0c` indexes the name table by an unchecked packet byte (slots 0..6 exist): see the bug note in the TSV.

---

## 6. MCU-flash blocks that are not UFM calibration

### `g_cali_ram_buf` — 0x130 bytes, SRAM `0x2000CB90`, MCU flash `0x0805C800..0x0805CFFF`

- Layout is a 7-slot name table = `g_cali_name_table` = `g_acq_config2_ptr`: 0x18 header + 7 x 0x28 = 0x130.

```
+0x00        u8   (header)
+0x01        u8   written flag (set to 1 by fw_cali_save_to_flash)
+0x02+n      u8   slot n type flag            (n = 0..6)
+0x0a+n*2    u16  slot n x offset
+0x18+n*0x28 char[0x28]  slot n name string
```

- Boot: `fw_cali_apply_ch1` (0x08016138) copies 0x130 B from flash and returns -1 if `+1` != 1; `fw_app_main` then calls `fw_acq_config2_init(-1)` to reset the table.
- Save: `fw_cali_save_to_flash` (0x0801611a), triggered by USB cal `0x0c` slot 6 and by `g_cali_dirty` in the main loop.
- It carries labels, not ADC gain or offset factors, and neither `fw_cali_apply_ch1` nor `fw_cali_apply_ch2` writes any FPGA register.

### Scope-state slots (`fw_cali_save_channel` / `fw_cali_verify_checksum`)

- Three MCU-flash sectors each hold a 0x1f8-byte serialised scope-state record (not `g_scope_cali_block`): sector 1 `0x0806A800`, sector 2 `0x0806B000`, sector 3 `0x0806B800`.
- Save: `fw_cali_save_channel(ch)` writes `[+0] = 1` valid, `[+1]`/`[+2]` current parameter indices, then the scope parameter structs (header 0x10, main params 0xb8, zero-ref 0x18, trigger sub 0x24, ADC-main 0x94 x2 with 0x4a overlap, misc 0x2a, extra 0x30).
- Restore: `fw_cali_verify_checksum(ch)` returns -1 if `[+0]` != 1; otherwise copies the blocks back and re-applies timebase, coupling, bandwidth limit, voffset, trigger, sweep, capture mode, backlight.
- Slot 3 is the boot-restored one; an invalid slot 3 triggers the factory-default setup path in `fw_app_main`.

---

## 7. On-device calibration (`fw_calibrate`)

- Entered from the calibrate menu (scope parameter 4); keypad only, no rotary encoder (see `gpio-pinout.md`).
- Inputs must be near 0 V; the firmware shows no instruction.

1. Save gain steps and timebase, set `g_cali_busy_flag`, enable HF-reject, DC coupling on both channels.
2. For `cal_phase` 0 (single-channel) and 1 (dual-channel), each channel, each step 9..0 (skipped if the channel is off):
   - set gain via `fw_apply_ch_frontend`;
   - binary-search the voffset DAC for +100, -100, 0 ADC counts, storing each converged midpoint per section 1a.
3. Convergence: tolerance 2 counts for steps 0-2, 0 for steps 3-9; a midpoint repeating 5 times forces convergence.
4. End: capture CH1/CH2 GND levels to `+0x1e0/+0x1e4`, `fw_fpga_write_config(0)` (UFM), `fw_scope_config_save_flash()` (MCU flash), result screen, wait for a key.
5. `fw_cali_setup_scope()` restores the pre-calibration state and clears the busy flag.

- Abort: key code 3 during the search restores the scope and returns with no write.

---

## 8. ADC sample correction (`fw_acq_read_correct_samples`)

```
raw = spi byte (0xff - raw if channel inverted)
scaled = (raw - voffset_baseline - 0x80) * gain[mode][adc][step]
if interleaved:  scaled *= interleave_ratio[ch]    # ratio from two gain steps
final = voffset_baseline + 0x80 + scaled
if timebase_step < 7 and sample parity matches interleave_phase[ch]:
    final +/-= interleave_delta[ch]                # sign from fw_scope_param_tbl_a(ch)
final = clamp(final, 0, 255)
```

- `interleave_phase` / `interleave_delta` come from `fw_cali_ch_balance_check`: average even vs odd samples separately, the closer-to-zero phase is the reference.
- Cal header struct (`0x2000D258`): `+2` bypass flag (1 = raw passthrough), `+4/+5` ADC-A/B reference step, `+8/+10` CH1/CH2 voffset baseline (int16).
