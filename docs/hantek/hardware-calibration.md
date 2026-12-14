# Calibration Hardware Paths — 2D82AUTO

- Derived from the stock firmware decompile.
- Data layouts and storage map: [firmware-calibration.md](firmware-calibration.md). Runtime flow: [calibration-process.md](calibration-process.md).
- SPI register writes (REG 0x0a / 0x0c vertical-offset DAC): [fpga-spi.md](fpga-spi.md). USB transfer of cal data: [usb-protocol.md](usb-protocol.md).

---

## Storage summary

- Primary: MachXO2 UFM, 0x2f8-byte image read at every boot over SSPI. Details and sub-block map in firmware-calibration.md.
- Fallback: three STM32 flash copies, read only when the UFM flag for that sub-block is not 1.

| Block | MCU-flash copy | Size | SRAM | Written by stock |
|---|---|---|---|---|
| Scope DAC cal | `0x0806F000` | 0x1f8 | `0x2000BF78` (`g_scope_cali_block`, `g_cali_table`) | `fw_scope_config_save_flash` |
| Volt cal | `0x08059800` | 0xec | `0x2000CCC0` | never (read-only fallback) |
| DMM factors | `0x0806A000` | 0x10 | `0x2000D268` | never (read-only fallback) |

- Pointer cells: the decompile symbols (`g_cali_flash_start`, `g_volt_cali_flash_start`, `g_scope_flash_start`, ...) are literal-pool cells in flash; the stored value is the real address.
- Separate from calibration: `g_cali_ram_buf` (0x130 B, MCU flash `0x0805C800`) is a 7-slot name table, see firmware-calibration.md section 6.

---

## The volt-cal block carries the per-unit SERIAL — and that sets the model name

- The volt-cal block holds an ASCII serial + model-suffix string at offset `+0xB8` (SRAM `0x2000CD78` on 2D82, `g_unit_serial_str`).
- Format: `CN<digits>-<2-digit model code>`; the displayed model name is built from the suffix.
- 2D82: lives in the UFM (`+0x2B0` in the 0x2f8 image); written by USB cal sub `0x09` via `fw_fpga_write_config(1)`; loaded at boot by `fw_fpga_config_restore`.
- 2D72 build: `fw_cali_volt_data_dump` copies the block from MCU flash `0x08059800` (len 0xEC); in the 2D72 full-chip dump the string sits at flash `0x080598B8` (= block `+0xB8`).

Model-name builder:

```c
iVar2 = fw_strchr(str, '-');       // find the dash
memcpy(two_chars, iVar2 + 1, 2);   // e.g. "70"
if      (fw_strcmp(two_chars, "70") == 0) fw_strcat(out, "72");
else if (fw_strcmp(two_chars, "40") == 0) fw_strcat(out, "42");
else                                      fw_strcat(out, "XX");
```

- `-70` displays as 2D72, `-40` as 2D42, anything else 2DXX; see [unlock.md](unlock.md#the-non-auto-build-does-have-runtime-suffix-selection--and-it-confirms-the-above-gh181).
- The community `-40` to `-70` edit changes the displayed label by editing this string in the stored cal block.
- 2D72 RAM destination for the block is `0x2000C5E4` (serial at `0x2000C69C` = `g_model_string_rx`); 2D82 destination is `0x2000CCC0`.
- No capability gate has been traced from the suffix; on current evidence it is a display label (sample-rate divisor table is ordinary `.data`, identical on every unit).

---

## Is the cal data the bandwidth limiter? No

- Hypothesis: factory-written low gains in "high-frequency bands" of the cal table would attenuate HF in software.
- `g_cali_table` has no frequency bands: it is the vertical-offset DAC table of section 1a in firmware-calibration.md (`mode x ch x step`, three reference codes).
- It is consumed only by `fw_scope_ch1_voffset_apply` / `fw_apply_ch2_position` (DC level shift) and by the USB read/write handlers.
- The per-sample correction in `fw_acq_read_correct_samples` is a scalar gain from the volt-cal float table plus interleave ratio/delta:

```
scaled = (raw - voffset_baseline - 0x80) * volt_cali_float
         * (interleave ratio, if interleaved)
final  = clamp(voffset_baseline + 0x80 + scaled + interleave_delta, 0, 255)
```

- A per-sample scalar multiply is a gain change, not a frequency-selective filter, and it runs after samples have left the FPGA.

---

## Which calibration parts touch an FPGA register

| Component | Where applied | FPGA register? |
|---|---|---|
| Vertical offset (DC level shift) | MCU computes DAC code, writes it | Yes: REG 0x0a (CH1) / 0x0c (CH2), runtime bank `0xa8` |
| ADC gain (`g_volt_cali_ram_buf` floats) | MCU multiplies raw ADC bytes after readback | No |
| Interleave phase / delta | MCU add/subtract on raw bytes | No |
| Persistence of all three sub-blocks | MachXO2 UFM over SSPI (ISC commands) | Not a register write: separate SSPI bus (CS = PB4) |

- There is no FPGA gain-trim or digital-gain register.

### REG 0x0a / 0x0c — vertical-offset DAC

- `fw_fpga_ch1_voffset` (0x0801f724), `fw_fpga_ch2_voffset` (0x0801f766).
- Wire: CS low (GPIOA bit 4), `[0xa8][0x0a|0x0c][lo][hi]` in one `fw_spi_send_n`, CS high.
- 16-bit offset-binary field, `0x8000` = 0 V, same convention as trigger-level REG 0x06/0x08; physical resolution not established (no offset-DAC chip in the BOM, so the FPGA generates it).

Two sources feed the register:

1. `fw_calibrate` binary search (per mode x channel x step x target):

```
lo = 0, hi = 0xffff
loop:
  mid = (lo + hi) >> 1
  write mid to REG 0x0a/0x0c
  delay 50 ms                                 # settle
  measured = fw_scope_wave_process(...)       # trace level, ADC counts
  if |measured - target| <= tolerance: store mid, next target
  else narrow [lo, hi] toward target
```

   - Targets +100, -100, 0 counts; tolerance 2 for steps 0-2, 0 for steps 3-9; a midpoint repeating 5 times forces convergence.
2. Runtime application: interpolate from the three stored codes using the position in ADC counts.

```
zero_ref = table[mode][ch][step] + 0x000
pos_ref  = ... + 0x0a0
neg_ref  = ... + 0x140
position = scope params +0x3c (CH1) / +0x86 (CH2), negated if coupling byte == 1
if position < 0: code = neg_ref  + position * (zero_ref - neg_ref) / 100
else:            code = zero_ref + position * (pos_ref  - zero_ref) / 100
```

   - `mode` = active channels - 1.
   - `g_scope_cal_flag_ptr` (SRAM `0x2000D3A6`) bypasses the table with fixed constants while calibration runs.

### `fw_cali_apply_ch1` / `fw_cali_apply_ch2`

- `fw_cali_apply_ch1` (0x08016138): `fw_guarded_memcpy_from_addr(g_cali_flash_start, 0x130, g_cali_ram_buf)` plus a test of byte `+1`. It loads the name table; no FPGA call, no gain/offset math.
- `fw_cali_apply_ch2` (0x080161c0): 16-byte copy from MCU flash `0x0806A000` into the DMM `CaliParam` struct (`0x2000D268`); not scope CH2.
- Names are misleading; neither applies calibration to hardware.

### UFM persistence

- `fw_fpga_write_config(sel)` (0x08016c70): read 0x31 UFM pages, replace one sub-block, `0x0E` erase mask `0x08` (UFM), program 0x30 pages (`0xC9`).
- `fw_fpga_config_restore` (0x08016dc8): called unconditionally at boot right after `fw_cali_apply_ch1`; read 0x31 pages and split into the three SRAM sub-blocks.
- Opcode names follow Lattice FPGA-TN-02155 (`0x74` enable, `0x47` LSC_INIT_ADDR_UFM, `0xCA` LSC_READ_UFM, `0xC9` program page, `0x26` disable).
- On the 2d82-20260713-swd build the same function is at `0x080157e8`; a hardware breakpoint there fired on every reset, and SSPI traffic with PB4 low was observed (probe-based check, see `vendors/hantek/2d82/scripts/hantek_fpga_config_restore_probe.py`).
- A reimplementation using only the runtime `0xa8` / `0xc8` registers reproduces the scope's behaviour without the SSPI path; the UFM path only matters for reading or writing stock-format cal data.

---

## Calibration flows

### Boot

```
fw_cali_apply_ch1()        load 0x130 B name table from MCU flash; -1 (written flag != 1) -> fw_acq_config2_init(-1)
fw_fpga_config_restore()   read UFM image -> three SRAM sub-blocks (unconditional)
flag +0x2f5 != 1           fw_scope_config_load_flash: 0x1f8 B from MCU flash 0x0806F000
flag +0x2f4 != 1           fw_cali_volt_data_dump: 0xec B from MCU flash 0x08059800
flag +0x2f6 != 1           fw_cali_apply_ch2: 0x10 B from MCU flash 0x0806A000
fw_cali_verify_checksum(3) restore scope-state slot 3; -1 -> default setup
volt block byte +0 != 1    fw_volt_cali_float_table_init (all gains 1.0)
```

### Interactive (`fw_calibrate`)

```
for cal_phase in (0 single-channel, 1 dual-channel):
    for ch in (CH1, CH2):
        for step in 9..0:
            binary search DAC -> g_scope_cali_block (+0x000 / +0x0a0 / +0x140)
capture GND levels -> +0x1e0 / +0x1e4
fw_fpga_write_config(0)         UFM, sets flag +0x2f5
fw_scope_config_save_flash()    MCU flash 0x0806F000
```

### USB

```
cmd 0x0b sub 1..6   DAC table bands (sub 6 also fw_scope_config_save_flash)
cmd 0x0c slot 6     fw_cali_save_to_flash (name table, MCU flash 0x0805C800)
cmd 0x09 / 0x06 / 0x07 -> volt block, fw_fpga_write_config(1);  0x0e / 0x0f -> DMM block, (2)
```

---

## New firmware checklist

1. Read the 0x2f8 image from the MachXO2 UFM over SSPI (or from an exported copy):
   - check flags `+0x2f4..+0x2f6` == 1 per sub-block;
   - parse sub-blocks per firmware-calibration.md.
2. Vertical offset: DAC code by interpolating the three reference codes (formula above), written to REG 0x0a / 0x0c.
3. ADC gain: MCU-side `(raw - baseline - 0x80) * gain[mode][adc][step]`; not an FPGA write.
4. If persisting calibration in STM32 flash instead of UFM, keep the same 0x2f8 layout so stock tools and decoders still apply.

---

## Key addresses

- "Cell" = literal-pool cell in the dumped image; "value" = the stored real address.

| Cell | Value | Name | Purpose |
|---|---|---|---|
| `0x08016218` | `0x0805C800` (MCU flash) | `g_cali_flash_start` | name-table flash start |
| `0x0801621C` | `0x0805CFFF` | `g_cali_flash_end` | name-table flash end |
| `0x08016220` | `0x08059800` | `g_volt_cali_flash_start` | volt-cal fallback copy |
| `0x08016228` | SRAM `0x2000CCC0` | `g_volt_cali_ram_buf` | volt-cal RAM |
| `0x08016b90` | SRAM `0x2000CB90` | `g_cali_ram_buf` | name-table RAM |
| `0x080190f4` | SRAM `0x2000BF78` | `g_scope_cali_block` | DAC cal RAM |
| `0x08019100` / `0x080190fc` | `0x0806F000` / `0x0806F7FF` | `g_scope_flash_start/end` | DAC cal fallback copy |
| `0x08032f7c` | SRAM `0x2000BF78` | `g_cali_table` | same buffer as `g_scope_cali_block` |
| `0x08032f98` | SRAM `0x2000CB90` | `g_cali_name_table` | same buffer as `g_cali_ram_buf` |
| `0x08032f74` | SRAM `0x2000CD78` | `g_serial_number_buf` | unit serial |
| `0x08016B98` | `0x0806A000` | `ptr_lit_cali_ch2_src` | DMM factors fallback copy |
