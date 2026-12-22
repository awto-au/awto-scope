# STM32 GPIO Pinout — Hantek 2D82AUTO

**MCU:** Geehy APM32F103VET6 (STM32F103VET6-compatible, 100-pin LQFP, 80 GPIOs)
**Clock:** 8 MHz HSE → PLL ×9 → 72 MHz SYSCLK, APB1=36 MHz, APB2=72 MHz

This is the single authoritative pin table. Other docs link here and must not restate pin roles.
Source: stock `2d82-20210818` app + bootloader in Ghidra (`decompiled_named.c`, names in `ghidra_names_2d82.tsv`), cross-checked against the aw2 board DTS (`code/app/boards/hantek_2d82/hantek_2d82.dts`) and bench results. Audit 2026-12-17, awto-2000#238.

## Evidence key

- **BENCH** = driven or read on the physical unit (date / issue given), or exercised by aw2 with the result recorded in the DTS `[V]` comments.
- **Note (2026-12-17 evidence audit, #238):** DTS `[V]` means "seen in firmware", not benched. A pin is BENCH only with a log or issue comment in the "Bench evidence index" below; the two that had none (PC7, PD3) are now CODE.
- **CODE** = stock firmware trace only (configure + use sites found, nothing measured on the board).
- **UNKNOWN** = configured or driven by stock but what it connects to is not derivable from code.
- **UNREF** = no reference in the stock app or bootloader (see "Proof of never referenced").
- Open question column: what code cannot settle, with the bench check that would.

## Summary (80 GPIOs, 2026-12-17)

| Class | Count | Pins |
|---|---|---|
| BENCH-proven (each pin in the evidence index; was 54 incl. aw2 `[V]` DTS) | 52 | PA3-PA14, PB0 PB5 PB6 PB7 PB8 PB12 PB13 PB14, PC1 PC3 PC4 PC6 PC15, PD0 PD1 PD4 PD5 PD7-PD15, PE0 PE1 PE3 PE5 PE6 PE7-PE15 |
| CODE-proven only | 6 | PA0 (power key / WKUP), PB4 (FPGA SSPI CS), PC7 (buzzer; aw2 drives it, no audible/scope record), PD3 (LCD RESET#; aw2 pulses it but SWRESET also follows, net not independently shown), PB15 (110.6 kHz TIM1_CH3N output; the "isolated DMM supply" role is a guess), PC5 (ADC1 ch15 battery) |
| UNKNOWN role (configured, constant or never read) | 5 | PA1 PA2 (input pull-up, never read), PB9 (output, high once), PC0 (output, setting + VBUS), PC2 (output, low once) |
| UNREF (never referenced) | 17 | PA15 PB1 PB2 PB3 PB10 PB11 PC8 PC9 PC10 PC11 PC12 PC13 PC14 PD2 PD6 PE2 PE4 |

- Total 52 + 6 + 5 + 17 = 80.
- PB2 (BOOT1) is a hardware strap: unreferenced by code, expected tied low, not measured.
- PB7 and PC1 are bench-proven in one direction only (USB plugged: `vbus 1 charging 0`, 2026-12-15); unplug and charging=1 are still to do.
- The earlier list of 17 "never referenced" pins was wrong in two places: PA1 is configured (input pull-up, never read) and PB2 is the 17th unreferenced pin.

---

## GPIOA (base 0x40010800)

| Pin | Function | Direction / mode | Evidence | Open question |
|-----|----------|------------------|----------|---------------|
| PA0 | Power key / WKUP | input, pull-down (mask 1, mode 0x28) | CODE. `fw_power_gpio_init` and `boot_gpio_init` configure it; `fw_tim4_irq_handler` reads it every 1 ms: HIGH = pressed, >100 ticks sets a hold flag, >3000 ticks (3 s) calls `fw_power_standby_enter` (PWR CSR EWUP set, so PA0 is the wake pin). `boot_main` spins while PA0 is HIGH and its DFU service loop polls it for power-off. No ADC use (ADC1 reads channels 15 and 17 only). | Meter PA0 with the key up/down to confirm the polarity (pull-down, key pulls high). |
| PA1 | unknown | input, pull-up (mask 2, mode 0x48) | UNKNOWN. Configured in `fw_fpga_spi_gpio_init` together with PA2 and PC3 (a later keypad init reconfigures PC3). No read site in app or bootloader (every `fw_gpio_read_input_bit` call resolved: PA0, PC1, PB7 and the keypad columns PB5/PB6/PC6/PB12 only; none read GPIOA bit1). | Read IDR with pull-up and pull-down in every mode; a pin that ignores the pull is driven externally. Continuity to the FPGA. |
| PA2 | unknown (NOT USART2_TX) | input, pull-up (mask 4, mode 0x48) | UNKNOWN. Configured in `fw_fpga_spi_gpio_init`; never read. `fw_dmm_usart_init` configures only PA3 (mask 8, floating input) and sets USART2 mode = 4 (RX only, TE off), so PA2 never enters AF mode in stock. The earlier "USART2_TX inferred" reading was the NVIC cfg struct of `fw_dmm_usart_init`, not a pin config. aw2 drives it as USART2 TX (DTS: `usart2_rx_pa3` only; stock leaves PA2 an input). | Same as PA1. Do not drive PA2 until its connection is known. 2026-12-22 (#238): PA2 driven 1,0 against all 66 FPGA pads (pull-up/down/none) and read with pull-up/down while each unused pad was driven by the FPGA: no link. aw2 leaves PA2 a floating input (CRL nibble 4), it does not drive USART2 TX. |
| PA3 | USART2_RX, CS7721 serial out | AF input (mask 8, mode 4 floating) | BENCH. 2400 baud 8N1, hardware USART2 (`fw_dmm_usart_init`); aw2 `dmm.c` receives frames (dmm-cs7721.md). | — |
| PA4 | FPGA_SPI1_CS | GPIO output push-pull, active-LOW, idle HIGH | BENCH. `fw_fpga_cs_low/high`; aw2 reads the V07 ident through it (#236). | — |
| PA5 | FPGA_SPI1_SCK | SPI1 AF push-pull | BENCH. `fw_fpga_spi_gpio_init`: SPI1 CR1 BR=001 = APB2/4 = 18 MHz (not ÷2 / 36 MHz as earlier docs said), CPOL=0 CPHA=0. aw2 runs 24 MHz (96 MHz /4; was recorded as 12 MHz, which was the SSPI port falling to /8; #317). | — |
| PA6 | FPGA_SPI1_MISO | SPI1 AF | BENCH. `fw_fpga_spi_gpio_init` (listed as AF push-pull mode 0x18 in stock). | — |
| PA7 | FPGA_SPI1_MOSI | SPI1 AF push-pull | BENCH. `fw_fpga_spi_gpio_init`. | — |
| PA8 | BACKLIGHT_PWM | TIM1_CH1 AF push-pull 50 MHz | BENCH (DTS `[V]`). `fw_tim1_pwm_init`: PA8 (mask=0x100) AF push-pull 50MHz. TIM1 CH1, CCR=600 at boot, PSC=0, ARR=650 (110.6 kHz), PWM2 active-low, CCR1 = level x 60. `fw_backlight_pwm_set` calls `fw_tim_oc_ch1_init(TIM1,...)` to update duty. `fw_tim4_pwm_init` does NOT touch PA8 (TIM4 is a 1 kHz tick, no pin). Not a 1 kHz probe-comp output (#238). | — |
| PA9 | USART1_TX (debug) | AF push-pull | BENCH 2026-12-13 (#106, below). `fw_usart_115200_init` (0x0802e5cc): 115200 baud. | — |
| PA10 | USART1_RX (debug) | input floating (mode 4) | BENCH 2026-12-13 (#106, below). `fw_usart_115200_init`. RX is configured but nothing consumes it (below). | — |
| PA11 | USB_DM (D−) | USB FS | BENCH. aw2 enumerates (DTS `usb_dm_pa11`). Stock has no GPIO config for it: the USB macrocell owns the pin once USBEN is set (`fw_usb_clk_init`, APB1ENR bit 23). | — |
| PA12 | USB_DP (D+) | USB FS | BENCH. As PA11. | — |
| PA13 | SWDIO | SWD | BENCH (SWD probe used for 2026-07-13 dumps). `fw_afio_remap_set` writes AFIO_MAPR SWJ_CFG=010 (JTAG-DP off, SW-DP on; see "AFIO remap"), so SW-DP stays live. On-board 4-pin SWD header: Pin 3 (see [board.md](board.md)). Earlier docs said SWJ_CFG was unchanged (full JTAG): wrong. | — |
| PA14 | SWDCK | SWD | BENCH. As PA13. On-board 4-pin SWD header: Pin 2 (see [board.md](board.md)). | — |
| PA15 | none | JTDI released to GPIO (SWJ_CFG=010) | UNREF. Never configured or accessed. | Continuity check; likely N/C. |

> **Bench note (physical debug header):** 4-pin header, 3.3V / TX (PA9) / RX (PA10) / GND (awto-2000#106). Wire it crossed: adapter RX→PA9, adapter TX→PA10, plus GND.
> - 2026-12-13: clean capture with the AFE board fully removed (PL2303 adapter, stock 2021-08-18 app). The AFE FPC is not needed for a clean line; the noise seen earlier with the FPC unseated has no known cause.
> - The stock 2021-08-18 app logs on USART1 at boot (`Cali_bra.*`, `CaliParam.volt_cali_data[..]`), then loops `333 MachXO2->BUSY` with no FPGA present (awto-2000#229).
>
> **Confirmed working capture command:**
> ```
> tio -b 115200 --log --log-file tmp/tio_session.log /dev/ttyUSB2
> ```
> With the AFE FPC connected, GND/TX/RX wired correctly (adapter TX→PA10/RX, adapter RX→PA9/TX, per the code trace — NOT a straight-through pin mapping), this streams a continuous repeating debug telemetry line (no RX/command handling seen — see below):
> ```
> ******BAT_Voltage = 0.000000,ADC_ConvertedValue[0] = 0, ADC_ConvertedValue[1] = 1587
> ```
> Observed **with no battery installed** (USB/bench power only) — `BAT_Voltage = 0.000000` and `ADC_ConvertedValue[0] = 0` are consistent with the battery-sense ADC channel (PC5/`BATT_SENSE`) reading zero with no cell present; `ADC_ConvertedValue[1] = 1587` is presumably the VREFINT reference channel and stayed constant.
>
> **LOCATED 2026-07-14 (issue #163).** The bench unit is running the `2d82-20260713-swd` build, not the `2d82-20210818` reference build (confirmed build-mismatch, see the SWD probe note elsewhere in this repo) — the `BAT_Voltage` string only exists in `2d82-20260713-swd` and `2d72-20210909`, not in the `2d82-20210818` reference image (grep-confirmed against all raw `.bin`s). Emitting function: **`fw_battery_voltage_update_swd`** (`0x08014B34` in the swd build), renamed from a misleading auto-generated `fw_awg_param_screen_apply` guess — it is this build's equivalent of the reference build's `fw_battery_voltage_update` (`0x0801622C`), with an added USART1 debug printf not present in the reference build. **Refutes** the earlier hypothesis: the print is not called from a separate function alongside `fw_battery_voltage_update` in the same tick — it fires *from within* the tick's battery-voltage-update function itself (sole caller: `fw_app_main`, unconditional, immediately after `fw_idle_timer_handler(...)`, byte-for-byte matching the reference build's main-loop call-site shape). Call chain: `fw_battery_voltage_update_swd` → `fw_debug_printf` (`0x08017DCC`, itself renamed from a wrong `fw_math_double_to_int32` guess — it's a vsnprintf-style wrapper) → `fw_printf_format_dispatch` (`0x08018998`) → `fw_debug_putc_callback` (`0x08040148`, new function boundary created for this) → `fw_usart_putchar_poll` (`0x08040160`) → USART1 DR (base `0x40013800`, confirmed via literal read, not USART2/DMM). **ADC channels confirmed**: `ADC_ConvertedValue[0]` = ADC1 channel 15 (`0xf`, PC5/`BATT_SENSE`), `ADC_ConvertedValue[1]` = ADC1 channel 17 (`0x11`, VREFINT) — read via `fw_adc_channel_seq_cfg(ADC1, ch, ...)` inside `fw_adc_dma_sample_read`/`fw_adc_dma_sample_average`, matching the reference build's `g_adc1_dma_buf` CH15/CH17 layout exactly. Full trace + TSV entries: `vendors/hantek/2d82/ghidra/ghidra_names_2d82_swd.tsv` (search "issue #163").
>
> **RX is one-way only:** the only two references to `mmio_USART1` base (0x40013800) in the whole decompiled firmware are inside `boot_usart_send` (TX-only, polls TXE). No USART1 RX read / ISR / command parser has been found — RXNEIE is enabled by `fw_usart_115200_init` but nothing appears to consume received bytes. Typing into the terminal is not expected to do anything to the board; unconfirmed whether a USART1 IRQ vector exists that hasn't been traced yet.

---

## GPIOB (base 0x40010C00)

| Pin | Function | Direction / mode | Evidence | Open question |
|-----|----------|------------------|----------|---------------|
| PB0 | DMM_U600_RCLK | GPIO output push-pull, idle LOW | BENCH (aw2 `dmm.c`, dmm-cs7721.md). `fw_dmm_bit_send_clk` — RCLK latch for U600 (74HC595, AFE board). U600 outputs shorted in groups → 5 optocouplers → CS7721 MEA1-4 + SELECT. Shared serial bus with U9: same PE0/PC4 data/clock, different latch pin. Stock drives it low at every boot (`fw_dmm_gpio_init`). | — |
| PB1 | none | reset-state input | UNREF. ADC ch9 / TIM3_CH4 default only; ADC1 uses channels 15 and 17, TIM3 clock never enabled. | Continuity check; likely N/C. |
| PB2 | BOOT1 strap | hardware strap, sampled at reset | UNREF (code cannot see it). Expected tied LOW on this board; not measured. | Meter to GND. |
| PB3 | none | JTDO released to GPIO (SWJ_CFG=010) | UNREF. `fw_afio_remap_set` frees it; never configured. | Continuity check. |
| PB4 | FPGA_SPI1_SSPI_CS | GPIO output push-pull, active-LOW | CODE + aw2 DTS (`cs-gpios` CS1). `fw_fpga_sspi_init` / `fw_machxo2_*` ISC commands — FPGA bitstream programming CS (SSPI mode), shares PA5/6/7 with runtime access. Freed from JTRST by SWJ_CFG=010 before `fw_fpga_spi_gpio_init` configures it. | — |
| PB5 | KEYMAT_COL_B | input, pull-up | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PB6 | KEYMAT_COL_A | input, pull-up | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PB7 | CHG_STATUS | input, pull-up (mask 0x80, mode 0x48) | BENCH partial + CODE. Read by `fw_usb_power_sense_update` only while PC1 (VBUS) is high, into `g_usb_power_flag`. LOW = charging (animated icon), HIGH = full. aw2 `bat`, USB plugged, 2026-12-15: `charging 0`. | Connect a flat battery on USB: expect `charging 1`. Which charger IC pin it is: board trace. |
| PB8 | LED_POWER_GREEN | GPIO output push-pull (open-drain in bootloader) | BENCH 2026-12-14 (#232). HIGH = on. Stock `fw_led_gpio_init` configures it with PE3/PE5 and leaves it LOW. The power LED's flashing is not from the MCU (likely the charger IC, awto-2000#232). | — |
| PB9 | UNKNOWN | GPIO output push-pull 50 MHz | UNKNOWN. `fw_lcd_gpio_periph_init` configures it (mask=0x200, CNF=0x10, mode=3); `fw_pb9_set_high` (was `fw_gpio_lcd_cs_high`) sets it HIGH once in `fw_lcd_init` and nothing touches it again. Not the LCD CS: that is FSMC NE1 = PD7. Renamed because "LCD CS" was a guess. | Meter after LCD init (expect constant HIGH); drive LOW and see what changes (#238 test 5); trace the net. |
| PB10 | none | reset-state input | UNREF. I2C2_SCL / USART3_TX default only; neither clock ever enabled. | Continuity check. |
| PB11 | none | reset-state input | UNREF. As PB10. | Continuity check. |
| PB12 | KEYMAT_COL_D | input, pull-up | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix`; also DFU entry at boot (bootloader `boot_is_dfu_requested`: PB12 LOW = DFU, with F1 held and PD13 driven LOW by `boot_init`). | — |
| PB13 | KEYMAT_ROW_5 | GPIO output push-pull | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` — driven LOW for row scan | — |
| PB14 | KEYMAT_ROW_4 | GPIO output push-pull | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PB15 | DMM_ISO_DRIVE (role guess) | TIM1_CH3N AF push-pull 50 MHz | CODE only. `fw_tim1_pwm_init` configures the pin; `fw_tim1_ch3n_drive_start` runs it at 110.6 kHz, ~54 % high (CCR3 300 of ARR 650), on first DMM entry and never stops it. Before that CCR3 = 651 > ARR keeps the pin low. That it "powers the isolated DMM side" is a guess (dmm-cs7721.md), not benched. aw2 leaves it as DTS TIM1_CH3N. | Scope the pin under stock in DMM mode (expect 110.6 kHz); under aw2 run it and check whether CS7721 frames on PA3 depend on it (#238 test 1). |

---

## GPIOC (base 0x40011000)

| Pin | Function | Direction / mode | Evidence | Open question |
|-----|----------|------------------|----------|---------------|
| PC0 | UNKNOWN output | GPIO output push-pull (mask 1, mode 0x10), driven LOW at init | UNKNOWN. Set/clear via BSRR (`fw_usb_pc0_output_set`). Level = a saved boolean setting (scope menu param 3, default 1, re-applied at boot and on settings recall), forced HIGH while USB VBUS (PC1) is present and no USB command is active, forced LOW while the USB command byte is nonzero (`fw_usb_power_pc0_cycle`). Not the power LED: toggling it did not stop the flashing (bench, #232). | Toggle under diag and watch the charger, USB and 5 V rails (#238 test 4); trace the net. |
| PC1 | USB_VBUS_SENSE | input, pull-down (mask 2, mode 0x28) | BENCH partial + CODE. `fw_gpio_usb_sense_init`, read by `fw_usb_vbus_sense_update` (`movs r1,#2` @0x08020c86) into `g_usb_connected`. HIGH = USB cable plugged in (awto-2000#238). aw2 `bat` 2026-12-15 with USB plugged: `vbus 1`. | Unplug USB: expect `vbus 0`. |
| PC2 | UNKNOWN output | GPIO output push-pull (mask 4, mode 0x10), driven LOW once | UNKNOWN. `fw_gpio_usb_sense_init` configures it and drives it low (called twice at boot); never read or written again anywhere in the binary. Earlier notes misread it as VBUS sense (that is PC1). | Meter PC2 and read IDR with USB in/out (#238 test 2). |
| PC3 | KEYMAT_ROW_3 | GPIO output push-pull | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix`. Also briefly an input pull-up in `fw_fpga_spi_gpio_init` before the keypad init reconfigures it. | — |
| PC4 | DMM_SR_CLK | GPIO output push-pull, idles high | BENCH (aw2 `dmm.c`). Shared shift clock (SRCLK) for both DMM 595s (U9 + U600, daisy-chained). Used by both `fw_dmm_sr1_shift_out` and `fw_dmm_bit_send_clk`. TSV: `ptr_dmm_gpio_c` (was `flt_cf3c_2p017`, GPIOC base misidentified as float). | — |
| PC5 | BATT_SENSE | ADC1_IN15 analog | CODE (aw2 `battery.c` reads it). `fw_battery_voltage_update` / `g_adc1_dma_buf[0]` — battery voltage sense (ratiometric vs VREFINT CH17). ADC1 scans channels 15 and 17 only (no temperature channel 16). | Not benched with a cell fitted. |
| PC6 | KEYMAT_COL_C | input, pull-up | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PC7 | BUZZER | TIM8_CH2 AF push-pull | CODE (downgraded 2026-12-17: DTS `[V]` is firmware-seen; aw2 `buzzer_beep` exists but no log or comment records it heard or scoped). `fw_tim8_buzzer_init` — 3030 Hz piezo, PSC=719 ARR=32 | — |
| PC8 | SDIO_D0 (unused) | reset-state input | UNREF. Standard STM32F103 SDIO pin (also TIM8_CH3); never configured. See SDIO note below. | Continuity to the SD holder. |
| PC9 | SDIO_D1 (unused) | reset-state input | UNREF. As PC8 (TIM8_CH4). | Continuity to the SD holder. |
| PC10 | SDIO_D2 (unused) | reset-state input | UNREF. As PC8 (UART4_TX default). | Continuity to the SD holder. |
| PC11 | SDIO_D3 (unused) | reset-state input | UNREF. As PC8. | Continuity to the SD holder. |
| PC12 | SDIO_CK (unused) | reset-state input | UNREF. As PC8. | Continuity to the SD holder. |
| PC13 | none (pkg pin 7, LQFP100) | reset-state input | UNREF. Datasheet alt-fn is TAMPER-RTC (backup-domain cluster with PC14/PC15/VBAT). `fw_usb_cable_gpio_init` clears BKP_CR.TPE (`fw_bkp_cr_tpe_set(0)`) and TPIE, so TAMPER is explicitly off; nothing else touches it. Prior note calling this a "power button latch / tamper pin, structurally expected" was unsupported inference, softened 2026-07-13. | Continuity check. |
| PC14 | none (pkg pin 8, LQFP100) | reset-state input | UNREF. Datasheet alt-fn OSC32_IN. LSE disabled (`fw_rcc_bdcr_lse_cfg(0)`, sole call site, 0x0801918a, called from inside `fw_usb_cable_gpio_init` at decompiled_named.c:54218) — confirmed no `fw_rtc_init` function exists anywhere in the firmware; the LSE/OSC32 crystal theory was based on a citation to a nonexistent function and is retired. | Continuity check. |
| PC15 | USB_DP_PULLUP_EN | GPIO output push-pull 2 MHz | BENCH. HIGH = D+ 1.5 k pull-up on (stock bootloader `boot_usb_cable_config` + app USB command path, follows `g_usb_connected`). Floating: the host never sees the device. aw2: `disconnect-gpios` in hantek_2d82.dts. LED theory ruled out (bench 2026-07-13). Resolved 2026-12-14 (awto-scope 6ce2837). Datasheet alt-fn OSC32_OUT, but repurposed as plain push-pull GPIO (mode=3 50MHz, CNF=0x10) by `fw_usb_cable_gpio_init` (0x0802fef8, formerly misnamed `fw_usart1_gpio_init`); the same function unconditionally disables LSE, so no crystal is fitted on PC14/PC15. Boots HIGH (unconditional `fw_gpio_set_bits` at the end of that init). Toggled in `fw_usb_cmd_parser`: LOW when `g_usb_cmd_buffer[0]==0`, HIGH when a USB command is present; the only other runtime write site for this bit. Live SWD test 2026-07-13 (probe `26004600160000305748534E`): a breakpoint at the reference build's `fw_usb_cmd_parser` (0x08032ea0) never fired because the bench unit runs the `2d82-20260713-swd` build (same function at 0x08034184); re-armed there it fired under USB traffic and single-stepping confirmed the HIGH path (buffer nonzero -> `fw_gpio_set_bits` -> PC15 HIGH). LED-check 2026-07-13 (eyes-on): PC15 forced LOW then HIGH for multi-second windows via BSRR/BRR, no LED changed anywhere (both boards, USB connector area, SD slot area). Package pin 9 (Geehy APM32F103xC datasheet Table 3: 6=VBAT, 7=PC13, 8=PC14, 9=PC15, 10=VSS). Test log in `ghidra_names_2d82.tsv` mmio_GPIOC entry and PC15 backup-domain note. | — |

> **SDIO note (2026-07-13):** the SDIO peripheral (0x40018000) is genuinely present and touched by the firmware — `fw_sdio_status`/`fw_sdio_icr_clear`/`fw_sdio_mask_set` read/write SDIO_STA/ICR/MASK, and IRQ49 (SDIO) + IRQ59 (DMA2_Channel4_5, SDIO's DMA line) both vector into real handlers (`fw_sdio_irq_handler`, `fw_sdio_dma_irq_handler`) — see `ghidra_names_2d82.tsv` for full evidence. However, no SDIO_CLKCR/POWER/CMD/ARG/DLEN/DCTRL register programming exists anywhere in the decompiled corpus, the SDIO AHB clock bit is never enabled (2026-12-17 trace), and PC8-PC12/PD2 (the standard STM32F103 SDIO pin group) are never configured to their AF here. Owner confirms a physical SD card holder exists on this board, but this firmware build does not appear to actually drive it — most likely unused ISR/DMA-ack scaffolding shared from a BSP/reference codebase across a Hantek product family. No FAT/screenshot/waveform-export-to-SD code was found either.

---

## GPIOD (base 0x40011400)

| Pin | Function | Direction / mode | Evidence | Open question |
|-----|----------|------------------|----------|---------------|
| PD0 | FSMC_D2 | FSMC AF push-pull | BENCH (aw2 LCD on FSMC). `fw_lcd_fsmc_gpio_init` — LCD data bus | — |
| PD1 | FSMC_D3 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD2 | SDIO_CMD (unused) | reset-state input | UNREF. Standard STM32F103 SDIO pin (also TIM3_ETR, UART5_RX); never configured. See SDIO note above. | Continuity to the SD holder. |
| PD3 | LCD_RESET# | GPIO output push-pull | CODE (downgraded 2026-12-17: aw2 pulses it and also sends SWRESET 0x01, so a working panel does not prove the net). `fw_lcd_gpio_pulse` — ILI9341 RESET# (mask=0x08, active-LOW pulse 100 ms). | — |
| PD4 | FSMC_NOE (RD) | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD5 | FSMC_NWE (WR) | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD6 | none | reset-state input | UNREF. FSMC_NWAIT / USART2_RX-remap default only; neither enabled. | Continuity check. |
| PD7 | FSMC_NE1 (LCD CS) | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` — Bank1 chip-select | — |
| PD8 | FSMC_D13 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD9 | FSMC_D14 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD10 | FSMC_D15 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD11 | FSMC_A16 (LCD RS/DC) | FSMC AF push-pull | BENCH. LCD cmd=0x60000000 (A16=0), data=0x60020000 (A16=1) | — |
| PD12 | KEYMAT_ROW_2 | GPIO output push-pull | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PD13 | KEYMAT_ROW_1 | GPIO output push-pull | BENCH 2026-12-14 (#228). `fw_keypad_scan_matrix` | — |
| PD14 | FSMC_D0 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PD15 | FSMC_D1 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |

---

## GPIOE (base 0x40011800)

| Pin | Function | Direction / mode | Evidence | Open question |
|-----|----------|------------------|----------|---------------|
| PE0 | DMM_SR_DATA | GPIO output push-pull | BENCH (aw2 `dmm.c`). Shared serial data line for both DMM 595s (U9 + U600, daisy-chained). `fw_dmm_sr1_shift_out` (SR1/U9 → CS7721 HOLD/REL/SELECT/RANGE) and `fw_dmm_bit_send_clk` (SR2/U600 → 5 optos → CS7721 MEA1-4/SELECT). | — |
| PE1 | FPGA_BOARD_EN (role: UNPROVEN as a rail switch; see 2026-12-22 measurement below) | GPIO output push-pull | BENCH 2026-12-14 (#236): low -> ident 0x1f/0x00, high -> V07 ident. Measured 2026-12-22 (#238): PE1 low for 0.5 s leaves the FPGA and an SRAM-loaded image alive (IDCODE answers); at ~0.64 s the FPGA stops answering (SSPI reads 0 then floating garbage, pad levels 0); PE1 high again -> IDCODE valid in 10 ms and the FPGA configures itself from flash within 0.3 s when SSPI is idle. Pulses of 0.1-20 ms change nothing. Not PROGRAMN or a reset (a reset would reload at once and drop the SRAM image); consistent with a gated supply with ~0.64 s hold-up, rail voltage not measured. No unused FPGA pad follows PE1. Stock/aw2 assumption: HIGH = FPGA/analog daughterboard powered; stock drives it first thing in app main (`fw_power_gpio_init`) and never clears it. Without it the FPGA does not answer. aw2: gpio-hog in hantek_2d82.dts. Not POWER_HOLD: the MCU stays up on USB without it. Earlier trace (GH#150, 2026-07-14): `fw_power_gpio_init` (then misnamed `fw_gpio_dmm_gpio_init`) is the FIRST substantive call in `fw_app_main`, before LCD/FPGA/USB init; configures PE1 as output (mask=2, CNF=0x10, mode=3) and drives it HIGH once (`decompiled_named.c:37973`), the only GPIOE mask-0x2 write in the firmware, never cleared. Bootloader never touches PE1 (GPIOE clock enabled only for its LEDs), so the board is powered through the whole DFU-check window without it. The earlier "POWER_HOLD candidate, pending SWD confirmation" reading is superseded by the 2026-12-14 bench (PE1 low -> FPGA ident 0x1f/0x00; PE1 high -> V07 ident). | — |
| PE2 | none | reset-state input | UNREF. FSMC_A23 / TRACECK default only; neither enabled. | Continuity check. |
| PE3 | LED_HOLD_AWG | GPIO output push-pull (open-drain in bootloader) | BENCH 2026-12-14. Run/Pause key LED, red. HIGH when AWG active or DMM HOLD active. LOW otherwise. Both PE3+PE5 go LOW together on screensaver dim — proves LED not analog mux (mux can't safely go undefined). ~16 call sites. | — |
| PE4 | none | reset-state input | UNREF. FSMC_A20 / TRACED0 default only; neither enabled. | Continuity check. |
| PE5 | LED_RUN | GPIO output push-pull (open-drain in bootloader) | BENCH 2026-12-14. Run/Pause key LED, green. HIGH when scope acquisition running or DMM live (no hold). LOW when AWG active, DMM hold, or screensaver. Set HIGH at boot before mode dispatch. Paired with PE3: exactly one HIGH during normal operation, both LOW = screensaver. | — |
| PE6 | DMM_U9_RCLK | GPIO output push-pull, idle LOW | BENCH (aw2 `dmm.c`). `fw_dmm_sr1_shift_out` — RCLK latch for U9 (74HC595, CPU board). U9 outputs → CS7721 HOLD/REL/SELECT/RANGE command pins directly. Shared serial bus with U600: same PE0/PC4 data/clock, different latch pin. | — |
| PE7 | FSMC_D4 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` — LCD data bus | — |
| PE8 | FSMC_D5 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE9 | FSMC_D6 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE10 | FSMC_D7 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE11 | FSMC_D8 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE12 | FSMC_D9 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE13 | FSMC_D10 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE14 | FSMC_D11 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |
| PE15 | FSMC_D12 | FSMC AF push-pull | BENCH. `fw_lcd_fsmc_gpio_init` | — |

---

## Bench evidence index (2026-12-17 audit, awto-2000#238)

Issue refs are `awto-au/awto-2000`; logs are in `awto-2000/tmp/logs/`.

| Pins | Evidence |
|---|---|
| PA3 | #239 comment 7686072794 (CS7721 frames, 2026-12-14); `dmm_settle_run.log` (frames at 2400 baud) |
| PA4 PA5 PA6 PA7 | #236 comment 7685101031: V07 ident read over SPI1 + PA4, SSPI IDCODE 0x012BA043 over PA5/6/7 |
| PA8 | #229 comment 7684260351 (clean 320x240 picture, Dan, 2026-12-14); awto-scope 6eb35cd, 25fb783 (backlight on/fade) |
| PA9 PA10 | #163 / #106 (stock log captured); #229 comment 7673460665 (aw2 shell `dfu` over USART1, RX proven) |
| PA11 PA12 PC15 | #229 comment 7674283802: enumerates as 2fe3:0100 once PC15 driven; PC15 low = host sees nothing |
| PA13 PA14 | #229 comment 7682539065: BMP SWD scan + attach on the 4-wire hookup |
| PB0 PC4 PE0 PE6 | #239 comment 7686072794; `dmm_baseline.log`, `dmm_settle_run.log` (function switching, DCV/ACV/OHM/CAP...) |
| PB5 PB6 PB12 PB13 PB14 PC3 PC6 PD12 PD13 | #228 comment 7680973300 + 7681184975: every key pressed, rows/columns mapped (key 17 has no button; PB13 proven via keys 18-20) |
| PB7 PC1 | one direction only: awto-scope `bat` 2026-12-15 09:59, USB plugged, `vbus 1 charging 0` (`flash_vbus.log`, #238 comment 7801336860 follow-up) |
| PB8 PE3 PE5 | #232 comments 7682373217, 7682642284 (pins driven via devmem, LED colours confirmed by Dan) |
| PD0 PD1 PD4 PD5 PD7 PD8-PD11 PD14 PD15 PE7-PE15 | #229 comment 7674186384 (ST7789V RDDID 0x858552 read back: NOE, NE1, RS, NWE) and 7684260351 (clean picture over the 16-bit bus, Dan) |
| PE1 | #236 comment 7685101031 (PE1 low: ident 0x1f/0x00; high: V07 ident) |

Pins with no log or comment (downgraded to CODE): PC7 (buzzer), PD3 (LCD RESET#). PB4 is also exercised by the #236 SSPI IDCODE read and could be moved to BENCH.

---

## Keypad matrix (full)

Rows driven LOW one at a time; columns read LOW when key pressed. Labels as printed on the panel (bench 2026-12-14, awto-2000#228). Columns listed left to right as seen on the panel.

| Row \ Col | PB12 | PC6 | PB5 | PB6 |
|-----------|------|-----|-----|-----|
| Row1 / PD13 | F1 | F2 | F3 | F4 |
| Row2 / PD12 | Scope | DMM | AWG | Menu |
| Row3 / PC3  | head icon | Left | Up | Enter |
| Row4 / PB14 | Trig | Down | Right | Auto |
| Row5 / PB13 | — (Power button here, not in matrix) | Channel | Time | Run/Pause |

- Stock key code = row*4 + col + 1 with PB6 = col 0: mirrored vs the panel (stock code 4 = F1, 13 = Auto, 18 = Time).
- aw2 numbers keys left to right from PB12 (key 1 = F1).
- The power key is not in the matrix: it is PA0 (GPIOA table).

---

## FPGA_SPI1 — runtime + SSPI programming (same bus)

SPI1 (PA5/PA6/PA7) is used exclusively for the FPGA. Runtime register access uses CS=PA4; SSPI bitstream programming uses CS=PB4. CPOL=0, CPHA=0, BR=÷4 (18 MHz at APB2 72 MHz; stock `fw_spi_init` prescaler word 8). No other device shares this bus. MCU-to-FPGA links are SPI1 + PA4/PB4 + PE1 (board enable) only; no MCU input of unknown role is known.

---

## DMM CS7721 shift register wiring

Two 74HC595s daisy-chained on a shared serial bus:

| Signal | MCU pin | Notes |
|--------|---------|-------|
| SER (data) | PE0 | Shared between U9 and U600 |
| SRCLK (clock) | PC4 | Shared between U9 and U600 |
| U9 RCLK (latch) | PE6 | Latches U9 → CS7721 HOLD/REL/SELECT/RANGE |
| U600 RCLK (latch) | PB0 | Latches U600 → 5 optos → CS7721 MEA1-4 + SELECT |

**U9** (74HC595, CPU board): outputs drive CS7721 command pins directly — HOLD, REL, SELECT, RANGE.

**U600** (74HC595, AFE board): outputs are **shorted in groups** to drive 5 optocouplers across the DMM isolation barrier → CS7721 MEA1-4 + SELECT. The opto isolation is required because the CS7721 analog side references high-voltage DMM inputs.

---

## Stock pin configuration inventory (app, 2d82-20210818)

Every `fw_gpio_pin_cfg` call, decoded by `scripts/pin_callsite_trace.py` (cfg struct = u16 mask, u8 speed, u8 mode; speed 3 = 50 MHz; mode 0x10 out-PP, 0x18 AF-PP, 0x28 in pull-down, 0x48 in pull-up, 0x04 floating in, 0x00 analog).

| Caller (function) | Port: pins | Mode |
|---|---|---|
| `fw_lcd_gpio_periph_init` | GPIOB: PB9 | 0x10 out-PP |
| `fw_lcd_fsmc_gpio_init` | GPIOA: PA8; GPIOD: PD3; PD0/1/8/9/10/14/15; PD4; PD5; PD7; PD11; GPIOE: PE7-PE15 | PA8 and PD3 0x10, the rest 0x18 |
| `fw_fpga_spi_gpio_init` | PB4, PA4 out-PP; PA2, PC3, PA1 in pull-up; PA5/PA6/PA7 AF-PP | see rows |
| `fw_power_gpio_init` | PA0 in pull-down; PE1 out-PP | |
| `fw_gpio_usb_sense_init` | PC0 out-PP; PC2 out-PP; PB7 in pull-up; PC1 in pull-down | |
| `fw_dmm_gpio_init` | PE0, PC4, PE6, PB0 out-PP | all driven LOW |
| `fw_dmm_usart_init` | PA3 floating in | |
| `fw_usart_115200_init` | PA9 AF-PP; PA10 floating in | |
| `fw_tim1_pwm_init` | PB15, PA8 AF-PP | |
| `fw_tim8_buzzer_init` | PC7 AF-PP | |
| `fw_led_gpio_init` | PB8, PE5, PE3 out-PP | all driven LOW |
| `fw_usb_cable_gpio_init` | PC15 out-PP 2 MHz | |
| `fw_adc_dma_capture_init` | PC5 analog | |
| `fw_keypad_gpio_init` | PD13 PD12 PC3 PB14 PB13 out-PP; PB6 PB5 PC6 PB12 in pull-up | |

Reads (`fw_gpio_read_input_bit`): PA0, PC1, PB7, PB6, PB5, PC6, PB12 only (every call site resolved). Writes: only pins listed above as outputs. The bootloader configures PA0, PA9/PA10, PB8/PE5/PE3 (open-drain), PC15, the keypad rows/columns; reads PA0 and PB12 only.

---

## Proof of never referenced (2026-12-17)

Every access path was checked in both the app (`flash_08005000.bin`) and the bootloader (`flash_08000000.bin`) with `scripts/pin_xref_scan.py` and `scripts/pin_callsite_trace.py`:

- **GPIO base literals:** the app has 37 literal-pool words holding a GPIOx base (plus 2 AFIO) and the bootloader 9 (plus 5 EXTI, line 18 only); every one feeds a `fw_gpio_pin_cfg` / `set_bits` / `reset_bits` / `read_input_bit` call or the base-pointer tables. No code path writes CRL/CRH/IDR/ODR/BSRR/BRR/LCKR by base+offset outside those four helpers (constant propagation of every `ldr`/`str` through a GPIO base found none). No movw/movt-built GPIO or bit-band addresses.
- **Bit-band aliases:** no GPIO or AFIO bit-band address is referenced by code; the single alias-shaped word in the app (at 0x080454e0) is inside a data table with no load reference. The app's other bit-band literals address RCC/PWR/BKP/TIM registers, not GPIO.
- **AFIO:** the only AFIO accesses are inside `fw_afio_remap_set` (sole caller `fw_fpga_spi_gpio_init`), which writes MAPR SWJ_CFG=010 (parameter 0x00300200: JTAG-DP off, SW-DP on; PA15/PB3/PB4 freed). The MAPR2 branch and every peripheral remap field are unexercised, so no function is moved onto another pin. EXTICR (AFIO+8..0x14) is never referenced.
- **EXTI:** the app has no EXTI literal at all. The bootloader arms only EXTI line 18 (USB wakeup, `boot_exti_init`), not a GPIO line.
- **RCC-enabled peripherals** (from every `fw_rcc_apb*enr_set` / `fw_rcc_ahbenr_bit` call): GPIOA-E, AFIO, SPI1, USART1, TIM1, TIM8, ADC1, USART2, TIM4, USB, PWR, FSMC, DMA1, DMA2. Not enabled anywhere: I2C1/2, SPI2/3, USART3, UART4/5, TIM2/3/5/6/7, SDIO, ADC2/3, CAN, DAC. So no default alt function lands on PB10/PB11 (USART3/I2C2), PB1 (TIM3_CH4; ADC1 reads channels 15 and 17 only), PA1 (TIM2_CH2), PC8-PC12, PD2 (SDIO / UART4/5 / TIM3_ETR).
- **SWJ_CFG:** PA15/PB3 are JTDI/JTDO only until the app runs. After `fw_afio_remap_set` they are plain, unconfigured GPIO. The bootloader does not remap (full JTAG-DP) and never touches them.
- **PC13/PC14:** BKP_CR.TPE cleared (`fw_bkp_cr_tpe_set(0)`), LSE off; no other BKP/RTC code.
- **Result:** the 63 other pins all have a configure or peripheral site; the unreferenced list is exactly PA15 PB1 PB2 PB3 PB10 PB11 PC8-PC12 PC13 PC14 PD2 PD6 PE2 PE4.

---

## Notes

**Power button** — PA0 configured as input pull-down at boot (`fw_power_gpio_init`), polled in `boot_main` before the DFU check (the earlier "LOW" wording was the pull-down idle level; the loop spins while PA0 is HIGH = pressed), HIGH = pressed (code-proven; not benched). History: a power-hold output candidate PE1 was found 2026-07-14 (GH#150); superseded 2026-12-14 (awto-2000#236): PE1 is the FPGA/analog board enable, not a power hold. Read every 1 ms by the TIM4 tick ISR; a 3 s hold enters standby (PA0 is the wake pin). The bootloader also waits for PA0 to be released before checking PB12. PE1 is the FPGA/analog board enable, not a power hold (PE1 row).

**USB detection** — PC1=USB_VBUS_SENSE (HIGH when cable plugged in → `g_usb_connected`), PB7=CHG_STATUS (read only with VBUS; LOW = charging → `g_usb_power_flag`). Code trace in awto-2000#238. PC2 is NOT the VBUS sense.

**AFIO remap** — stock writes only AFIO_MAPR SWJ_CFG=010 (`fw_afio_remap_set`): SW-DP stays, JTAG-DP off, PA15/PB3/PB4 released. No peripheral is remapped.

**FPGA JTAG** — the MCU does NOT drive JTAG. Programming is via SSPI (SPI1 + PB4). The physical JTAG header on the AFE board is for an external programmer (openFPGALoader) only.

**FPGA-side open outputs** — FPGA pins 4, 60 and 99 have unknown destinations (awto-2000#238); no MCU input of unknown role exists to receive them, so an FPGA output feeding the MCU is unlikely. The 2026-12-22 continuity test (below) ran that check: no link.

## MCU to FPGA continuity test (2026-12-22, awto-2000#238)

- Method: probe gateware `pin_link` (pluribus `boards/aw2-2d82auto/probes/pin_link`, SRAM load only, config flash and UFM untouched) puts the 22 pads V07 leaves unused (pins 7 12-21 24 25 28 29 30 34 47 57 58 59 78) as inputs or FPGA-driven (4 mA, one at a time) and reads all 66 pad levels over SPI; scratch firmware (branch `pinlink-scratch`, not on main) drives each candidate MCU pin and reads GPIO IDR. Three builds: PULLMODE none / up / down. Result file: awto-2000 `bench/results/pinlink_test/20261222-130718.json`.
- MCU to FPGA: 22 MCU pins (PA1 PA2 PA15 PB1 PB2 PB3 PB9 PB10 PB11 PC0 PC2 PC8-PC14 PD2 PD6 PE2 PE4) each driven 1,0,1,1,0,0,1,0 against all 66 pads, three pull builds: no pad follows any pin. Driving was confirmed from the pin IDR for 20 pins; PA15 and PB3 read low when driven high (held low by something external), so for those two only the low direction was exercised.
- FPGA to MCU: each of the 22 unused pads driven 1,0,0,1,0,1 by the FPGA (read back 6/6 on the FPGA side), the 22 MCU pins read with pull-up and with pull-down: no MCU pin follows any pad.
- Pad levels with the FPGA tri-stated (176 samples each): all 22 unused pads float (0 with no pull, 1 with pull-up, 0 with pull-down): no external pull, no wiring seen. Pins 35 (DAC_PD) and 61 read 1 in all three builds (external pull-up or driver; 35 high with the AWG off matches the "AWG fitted" strap); pins 60, 65, 98 read 0 in all three (external low).
- Config pins (76 DONE, 77 INITN, 81 PROGRAMN, 82 JTAGENB, 90 TMS, 91 TCK, 94 TDI, 95 TDO) are not readable as pads in an SRAM image. Tested instead: a 200 us low pulse on each of the 22 MCU pins with the probe image loaded never reconfigured the FPGA (no PROGRAMN-like link); no MCU pin changed level during a REFRESH (no INITN/DONE on these pins; no positive control). The JTAG pads and JTAGENB are untested (they need a JTAG exchange).
- The only MCU-FPGA signal links found are the five known ones (PA4 pin 27, PA5 31, PA6 32, PA7 49, PB4 48); PE1 acts on the power side (row above).
