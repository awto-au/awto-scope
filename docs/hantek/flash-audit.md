# Flash audit: Zephyr app on the Hantek 2D82

- Date: 2026-12-15. Tree: awto-scope `main` @ 1785972 (first pass at 147a629; diag 371,856 B there, 372,040 B at 1785972).
- Toolchain: Zephyr SDK 1.0.1 `arm-zephyr-eabi` GCC, `west build -p always`, `-Os`, picolibc.
- Build: `hw.conf;diag.conf;lcd_dma.conf` + `boards/hantek_2d82_hw.overlay` ("diag"). zcheck = `hw.conf;diag.conf;check.conf`.
- Every number below is a rebuild with that one change (delta vs the diag build), not an estimate, unless marked "calc".
- Scripts: awto-2000 `scripts/flash_audit_build.py`, `flash_audit_matrix.py`, `flash_audit_report.py`. Raw: awto-2000 `tmp/fa/matrix.tsv`.

## 1. Physical flash

| Item | Value | Source |
|---|---|---|
| MCU | Geehy APM32F103VET6, LQFP100, Cortex-M3 | docs/hantek/board.md (marking confirmed) |
| Main flash | 512 KB = 256 pages x 2 KB, `0x08000000..0x0807FFFF` | Geehy user manual V1.7 Table 8 (`/vendors/geehy/docs/`) |
| Flash size register `0x1FFFF7E0` | `0x0200` = 512 KB | swd-debug.md (bench read) |
| Banks | one. No dual-bank, no second bank in the manual or the Keil DFP (`Geehy.APM32F1xx_DFP.pdsc`: VE = `IROM1 0x80000`) | manual ch. FMC, DFP |
| Other flash | system memory 2 KB (ST-style bootloader/UID), option bytes 16 B; not usable | manual Table 8 |
| Undocumented upper flash | none: `0x08080000` reads all 0x00 over SWD (erased flash reads 0xFF; not an alias of `0x08000000`), so unmapped | awto-2000#277 bench |
| SWD full-flash read | 512 KB byte-identical repeats | swd-debug.md |

DTS partitions (`hantek_2d82.dts`):

| Partition | Offset | Size | Note |
|---|---|---|---|
| boot_partition | 0x00000 | 20 KB (0x5000) | vendor DFU bootloader, read-only, must stay (F1+Power DFU entry) |
| slot0_partition | 0x05000 | 480 KB (0x78000) | app |
| arb_partition | 0x7D000 | 8 KB | AWG arb waveforms, 4 slots x one 2 KB page (`awg.c`) |
| nvs_partition | 0x7F000 | 4 KB | stock UFM backup (`calibration.c`); 2 x 2 KB sectors = NVS minimum |

- 20 + 480 + 8 + 4 = 512 KB: nothing unassigned.
- App headroom at 1785972: 499,712 - 372,040 = 127,672 B (25.6 % of slot0) in the diag build.
- Finding: the linker FLASH region is `flash0 - FLASH_LOAD_OFFSET` = 503,808 B (492 KB), not slot0 (499,712 B).
  - It includes the NVS sector. Build summary % is against 503,808, so 100 % is 4,096 B past slot0.
  - zcheck at 502,512 B already overlaps NVS by 2,800 B (never flashed, but the % hid it).
  - Fix (committed on this branch): `CONFIG_USE_DT_CODE_PARTITION=y` in `hw.conf`, plus `zephyr,code-partition = &slot0_partition` in `hantek_2d82_hw.overlay`.
  - The overlay line is mandatory: `-DDTC_OVERLAY_FILE=...hw.overlay` replaces `boards/hantek_2d82.overlay`, which holds the only other chosen node. With the Kconfig alone and no chosen node the image linked at `0x08000000` (over the bootloader); measured, then fixed.
  - With both: `rom_start` at `0x08005000`, diag `zephyr.bin` byte-identical to main, summary reads 74.45 % (of 499,712).
- Bootloader region (20 KB) is not reclaimable without replacing the vendor DFU path.

## 2. External flash, FPGA image

- No SPI/QSPI NOR on the board (board.md BOM has none). Only external storage: microSD slot J3 (SDIO), removable, not usable for boot-critical data.
- MachXO2-1200HC (U2) holds its own config flash; the MCU does not store the production bitstream.
- MCU-flash copy of the bitstream exists only for the dev `fpga load sram` path (`CONFIG_AW2_FPGA_LOAD`, `-DAW2_FPGA_IMAGE_PATH`).
  - V07 stock image: 42,992 B file. Diag build with it linked: 416,200 B (+44,344 B, 82.61 % of the old 503,808 limit).
  - Production: no MCU copy needed; the bitstream sits in the FPGA config flash (`fpga.md`).
- FPGA flash capacity (Lattice TN-02155 / DS-02056): MachXO2-1200 = 2,175 config pages x 16 B (0.33 Mb) + 511 UFM pages x 16 B (about 8 KB; DS lists 64 kbit).
  - Config flash holds the design; UFM already holds stock cal (pages 0..47) and aw2 settings (`persist.h`).
  - 8 KB UFM cannot hold fonts (68 KB of bitmaps) or the image.
- Dev-image options if the +44 KB matters: link it only in a dev build (already optional), or enable Diamond `COMPRESS_CONFIG` and size the image after (not measured).

## 3. Top consumers (diag build, 371,841 B per `rom_report`)

Sections: `.text` 257,532 B, `.rodata` 108,128 B, `.data` 1,648 B, rest (isr, device, log/shell areas) about 4 KB.

| Group | Bytes | % |
|---|---|---|
| app fonts + wordmark bitmaps | 68,355 | 18.4 |
| LVGL core/misc | 49,521 | 13.3 |
| LVGL draw (sw blend, shadow, blur, transform) | 42,623 | 11.5 |
| a2k_board (drivers, shell cmds) | 37,341 | 10.0 |
| (hidden): unattributed (vectors, strings, padding) | 26,981 | 7.3 |
| app/src code (screens, scope, shell) | 22,259 | 6.0 |
| libc/libm/libgcc + switch tables | 21,183 | 5.7 |
| USB (HAL PCD + device stack, legacy) | 17,101 | 4.6 |
| Zephyr drivers other (spi, dma, uart, gpio) | 15,634 | 4.2 |
| Zephyr shell | 12,950 | 3.5 |
| Zephyr kernel | 9,758 | 2.6 |
| LVGL widgets (bar, image, label, line) | 8,678 | 2.3 |
| LVGL font/image/libs | 5,050 | 1.4 |
| NVS/flash | 4,968 | 1.3 |
| code/lib (dsp) | 4,543 | 1.2 |
| Zephyr logging | 2,379 | 0.6 |

Top symbols (size, name):

| Bytes | Symbol | Bytes | Symbol |
|---|---|---|---|
| 10,640 | `awto_wordmark_px` (280x38 A8 mask, commit 7c0f716) | 1,820 | `powf` |
| 15,010 | `font_dmm_pos` glyph bitmap | 1,736 | `lv_draw_sw_blend_image_to_rgb565` |
| 11,001 | `font_dmm_neg` glyph bitmap | 1,664 | `lv_draw_label_iterate_characters` |
| 10,986 | `aw_b16` glyph bitmap | 1,580 | `lv_obj_get_scrollbar_area` |
| 5,622 | `aw_s12` glyph bitmap | 1,550 | `lv_draw_sw_transform` |
| 2,856 | `img_draw_core` | 1,540 | `lv_draw_sw_line` |
| 2,824 | `lv_draw_sw_box_shadow` | 1,476 | `lv_display_refr_timer` |
| 2,624 | `HAL_PCD_IRQHandler` | 1,464 | `a2k_measure` |
| 2,236 | `lv_draw_sw_blend_image_to_argb8888` | 1,374 | `lv_draw_rect` |
| 2,108 | `spi_stm32_transceive_sync` | 1,336 | `__kernel_rem_pio2f` (libm, from `sinf`) |
| 2,040 | `state_collect` (shell) | 1,326 | `draw_indic` (lv_bar) |
| 1,900 | `lv_draw_sw_blur` | 1,322 | `USB_EPStartXfer` |

- Fonts + wordmark are 18 % and all `.rodata`; the next 100 symbols are 1-3 KB each (LVGL draw/core).
- No printf float in the build (`CBPRINTF` integral only; SCPI lib formats floats itself). `powf` + `sinf` pull about 3.2 KB of libm.
- Wordmark data sizes (calc from 280x38 = 10,640 px, not built): A8 10,640 B (now, commit 7c0f716; was RGB565 21,280 B), A4 5,320 B. White-on-red, so an A8/A4 mask over a red fill would be lossless. Needs a generator change in `scripts/wordmark_to_lvgl.py` and A8 draw support (already enabled).
- Glyph bitmaps are 2 bpp already (`font_dmm_*`, 150 px); LVGL compressed fonts (`LV_USE_FONT_COMPRESSED`) not tried.

## 4. Config candidates (each rebuilt alone, delta vs diag 371,856 B @147a629)

### 4a. Committed on this branch (separate commit "flash-audit: link limit = slot0, UBSan off in LVGL")

| Change | Delta | Check needed |
|---|---|---|
| zcheck: no UBSan in LVGL (`-fno-sanitize=undefined` on the `modules__lvgl` sources, `CMakeLists.txt`) | zcheck 502,512 -> 438,320 (-64,192 B) | none for the device; zcheck only compiles. Our code stays instrumented (flags checked in `build.ninja`) |
| `USE_DT_CODE_PARTITION` + chosen code-partition | 0 B (identical binary); limit 503,808 -> 499,712 | none; `zephyr.bin` identical, `rom_start` 0x08005000 |

- zcheck at 99.7 % was UBSan: `CONFIG_UBSAN=n` gives 375,928 B, so UBSan trap costs 126,392 B; `ASSERT` + `ASSERT_NO_FILE_INFO` another 6,376 B (hw+diag 369,552 B).
- With the LVGL exclusion zcheck is 87.7 % of slot0. The `usb-device-next` branch (+14.5 KB) should then fit without its `check.conf` trims (logs, shell extras, BOS off); not rebuilt on that branch.

### 4b. Needs a visual / bench check before adopting

| Change | Delta | Why it needs a look |
|---|---|---|
| `CONFIG_LTO=y` + `CONFIG_ISR_TABLES_LOCAL_DECLARATION=y` | -24,184 B | builds and links; ISR table change + LTO on Cortex-M3 untested at runtime. LTO alone is refused by Kconfig (`GEN_ISR_TABLES`) |
| `LV_DRAW_SW_COMPLEX=n` | -14,172 B | drops shadow, blur, transform, masks; `LV_RADIUS_CIRCLE` (splash) and `radius 3` (dmm keys) need masks, so corners may render square |
| `LV_DRAW_SW_SUPPORT_ARGB8888=n` | -6,672 B | hw.conf note says it is kept for opacity layers; check splash fade and bar |
| `LV_USE_THEME_SIMPLE=n` | -1,972 B | default styles vanish; screens set most styles but not provably all |
| `LV_USE_CHECK_ARG=n` | -2,296 B | removes LVGL arg guards (mode NONE already) |
| COMPLEX + ARGB8888 + CHECK_ARG off, no LTO | -23,124 B (348,732) | they overlap |
| same plus LTO | -46,600 B (325,256) | 64.6 % of the old limit |

### 4c. Debug/diagnostic features (measured cost, a policy call)

| Change | Delta | Lost |
|---|---|---|
| `LOG_MAX_LEVEL=2` | -4,832 | INF/DBG log strings compiled out |
| `KERNEL_SHELL=n` | -4,108 | `kernel thread stacks`, `kernel uptime` (RAM measurement method in hw.conf) |
| `SHELL_CMDS=n` | -3,300 | shell built-ins (`clear`, `history`, `resize`, `shell`) |
| `THREAD_MONITOR=n` | -2,956 | thread listing used by `kernel thread stacks` |
| `EXCEPTION_DUMP/DEBUG=n` | -2,880 | fault register dump |
| `LOG_RUNTIME_FILTERING=n` | -2,800 | `log enable/disable` per module at runtime |
| `LOG_DEFAULT_LEVEL=1` (2: -1,056) | -2,736 | module INF/WRN logs |
| `SHELL_TAB`(+autocompletion) off | -1,556 | tab completion |
| `DEVICE_SHELL=n` | -1,204 | `device list` |
| `SHELL_HISTORY=n` | -1,108 | history (+RAM 256 B buffer) |
| `SHELL_HELP=n` | -1,012 | `help` text |
| `SHELL_CMDS_RESIZE=n` | -864 | `resize` |
| `SHELL_METAKEYS=n` | -812 | ctrl-a/e/u etc. |
| `THREAD_RUNTIME_STATS=n` | -816 | `kernel threads` cpu% (loader timing, #257) |
| `SYS_HEAP_RUNTIME_STATS=n` | -308 | `lvmem` peak |
| `SHELL_STATS=n` | -232 | shell stats |
| `AW2_ISR_STACK_WATCH=n` | -232 | ISR stack panic watch |
| `CBPRINTF_NANO=y` | -664 | printf features (no `%ll`/width on some paths); not checked |
| `CBPRINTF_REDUCED_INTEGRAL` | -160 | no `%lld` |
| `LV_OBJ_STYLE_CACHE=n` | -544 | style lookup speed (also RAM) |
| `COMMON_LIBC_MALLOC=n` | -172 | malloc (if nothing links it, cheap) |
| `USB_DEVICE_REMOTE_WAKEUP=n` | -80 | wakeup request |

### 4d. App diag features (cost of each, from the diag build)

| Option | Delta when off |
|---|---|
| `AW2_UFM_SHELL` | -4,484 |
| `AW2_FPGA_LOAD` | -3,212 |
| `AW2_SSPI` | -1,480 |
| `AW2_BENCH_LOAD` | -1,380 |
| `AW2_STOCK_DFU` | -1,228 |
| `AW2_KEY_TEST=n` is not a saving: it swaps in the non-diag UI (+11,392 B) | - |

### 4e. No effect (measured 0 or Kconfig refused)

- `SIZE_OPTIMIZATIONS_AGGRESSIVE` (-Oz): 0 B, GCC's ARM output is identical to `-Os`.
- `LTO` without `ISR_TABLES_LOCAL_DECLARATION`: refused (unmet dependency).
- `EVENTS=n`, `INIT_STACKS=n`, `POSIX_C_LIB_EXT=n`: selected by other options, stay `y`, 0 B.
- `PICOLIBC_IO_LONG_LONG=n`, `LOG_MAX_LEVEL=3`, `LOG_RATELIMIT=n`, `LV_USE_BUILTIN_SPRINTF=n`, `ASSERT=n` (already off): 0 B.
- `LV_USE_OBSERVER=n` -16 B, `LV_USE_FONT_PLACEHOLDER=n` -104 B, `LV_LABEL_LONG_TXT_HINT=n` -40 B, `BOOT_BANNER=n` -68 B, `THREAD_NAME=n` -96 B, `NO_RUNTIME_CHECKS` -40 B: not worth a change.
- `TIMESLICING=n`: build fails.
- Already off in the tree (`hw.conf` #241): LVGL widgets, themes, flex/grid, unused colour formats. The remaining widgets (bar, image, label, line) are all used.

### 4f. Code change (not config)

- `powf(10, exp10)` in `app/src/remote/scpi_dmm.c` -> multiply loop (as `screen_dmm.c scale10` does): -1,984 B (369,872). `sinf` in `stock_fpga_shell.c`/`screen_combined.c` keeps the rest of libm. Needs a host test of SCPI `DMM:MEAS?` rounding; not committed.

## 5. Compiler options

| Option | Result |
|---|---|
| `-Os` (current, `SIZE_OPTIMIZATIONS`) | baseline |
| `-Oz` (`SIZE_OPTIMIZATIONS_AGGRESSIVE`) | 0 B |
| LTO (`ISR_TABLES_LOCAL_DECLARATION` required) | -24,184 B diag, zcheck 502,320 -> 469,632 (-32,688 B) |
| `--gc-sections`, `-ffunction-sections`, `-fdata-sections` | already on (every compile line has `-ffunction-sections`) |
| `-fno-asynchronous-unwind-tables`, `-fno-pic`, `-fno-pie` | already on |
| `NO_RUNTIME_CHECKS` | -40 B |

## 6. USB device_next (branch `usb-device-next` @ 576f36a)

- diag: 386,340 B vs 371,856 B on main @147a629 (+14,484 B; branch base differs from 1785972). zcheck there: 502,576 B (99.76 %) with its own `check.conf` trims.
- `USBD_*` log levels, `BOS`, `VREQ` are the trim candidates it already uses in zcheck only.

## Answer to "is there more flash?"

- No more physical flash and no second bank on the documented part: 512 KB total, 20 KB vendor bootloader (kept), 488 KB app, 4 KB NVS.
- The diag build uses 74.5 % of the 488 KB slot; 127.7 KB is free. Only zcheck was tight, because UBSan instrumented LVGL (about 64 KB).
- Largest levers, in order: UBSan scope (zcheck, safe, done), LTO (-24 KB), LVGL complex draw + ARGB8888 (-21 KB), debug features (-2 to -5 KB each), bitmaps (wordmark A8/A4 saves 10-16 KB).
