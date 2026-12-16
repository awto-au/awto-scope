# Zephyr board: hantek_2d82 (APM32F103VET6 handheld scope)

A **clean-room starting point** for writing your own Zephyr firmware for the Hantek
2000-series (2D82AUTO / 2D72 / 2D42 / 2C72 / 2C42). Built from firmware RE — see
[docs/hantek/](../../../../docs/hantek/).

## What's SOLID (verified in firmware / community)
- **SoC = APM32F103VET6** (Geehy) → `dts/arm/geehy/apm32f103xe.dtsi`, which includes Zephyr's `stm32f103Xe.dtsi` and overrides the differences (128 KB SRAM, DMA2 IRQs, FPU and other Geehy-only blocks); STM32 drivers bind unchanged.
- **Flash layout:** 20 KB vendor **DFU bootloader @0x08000000** (leave it — it's how
  you flash: F1+Power = DFU entry), your **app @0x08005000**. Partitions in the dts.
  This is the default (Option B, plain `west build`). An MCUboot variant (Option C,
  app @0x0800C000, `west build --sysbuild -- -DSNIPPET=mcuboot-hantek_2d82 ...`) is
  also buildable — see `../../../../docs/hantek/flash-layout.md` for both.
- **USB FS device** present (DFU + the already-RE'd control protocol — VID 0x0483
  PID 0x2d42, see hkoosha/hanteker `hanteker_lib`).
- **TTL UART debug port** exists (the "Program Arm1" 3.3 V header) → console.

## Firmware console and shell (hw builds: `app/hw.conf` + `boards/hantek_2d82_hw.overlay`)

Console: USART1 (PA9/PA10) shell, `a2k_board/src/shell_uart_ring.c` (awto-2000#250).
- Rated max | board | run | why:
  - USART1 max at APB2 96 MHz = 96 MHz / 16 = 6 Mbaud (BRR 16, exact) | PL2303 adapter max 6 Mbaud | **6 Mbaud** (`current-speed` in the overlay) | no gap.
  - Renode / non-hw builds keep the board DTS default (115200 is fine there).
- RX: one circular DMA ring, 512 B (`CONFIG_AW2_SHELL_UART_RING_SIZE`), DMA1 ch5, VERY_HIGH priority.
  - IDLE / half-transfer / transfer-complete advance the write index; no async buffers, no `uart_stm32` RX path.
- TX: DMA1 ch4, normal mode, HIGH priority, fed from a 96 B ring (`CONFIG_AW2_SHELL_UART_TX_SIZE`; shell flushes 30 B at a time).
  - Panic / blocking path drains the DMA with IRQs off, then flushes byte-wise.
- Bench 2026-12-15 (6 Mbaud, host `cdc_shell_check.py --repeat`, awto-2000#32): 0/300 echoes lost.
- Shell: `uart stats` (ring size, rx_total, ring hwm, overflow events/bytes, ORE/FE/NE, dma_err, tx_total, tx ring hwm, tx_short), `uart clear` (zero counters).
- Host tools live in the private repo; any terminal at 6 Mbaud, 8N1 works.

USB CDC ACM, two ports (`hantek_2d82.dts`):
- `cdc_acm_uart0` (`/dev/ttyACM*`, first): SCPI, `code/app/src/remote/scpi_port.c`. See [scpi.md](../../../../docs/hantek/scpi.md).
- `cdc_acm_uart1`: console mirror, `a2k_board/src/console_usb.c` (`CONFIG_AW2_CONSOLE_USB`). Same shell and log lines as USART1; RX from either port.
  - TX never blocks the shell: 96 B app ring + CDC FIFO (`tx-fifo-size` in the board DTS), drained from the TX-ready IRQ.
  - Bytes that do not fit are dropped and counted: `tx_drop_full` (ring full / host stalled), `tx_drop_closed` (host has DTR low).
- `usb stats` (shell): per port `rx tx tx_drop_full tx_drop_closed tx_hwm rx_throttled`. `rx_throttled` = SCPI RX held back by NAK, not dropped.
- `usbdiag fmt native|oem` (`usb_diag.c`, `CONFIG_AW2_USB_DIAG`): scope-protocol diagnostic logger; off when SCPI is built (both would own `cdc_acm_uart0`).

DMA: `prj.conf` keeps DMA off for Renode-safe bring-up; `hw.conf` turns it on (`CONFIG_DMA=y`, `CONFIG_SPI_STM32_DMA=y`). `prj_dma.conf` is the Renode-side opt-in (`-DEXTRA_CONF_FILE=prj_dma.conf`).

| Channel | Use | Priority |
|---|---|---|
| DMA1 ch2 | SPI1 RX (FPGA + SSPI) | HIGH |
| DMA1 ch3 | SPI1 TX | HIGH |
| DMA1 ch4 | USART1 TX | HIGH |
| DMA1 ch5 | USART1 RX ring | VERY_HIGH |

- SPI1 DMA (awto-2000#258): hw builds only (overlay); per-chunk limit 65535 B; synchronous waits <= 1 s (driver); 8-bit widths and memory increment set per transfer.

Other shell commands (diag builds): `fpga ...` (see [fpga.md](../../../../docs/hantek/fpga.md) "Bitstream storage and loading"), `stock ...` (V07 stock protocol), `sspi`, `ufm`, `persist`, `id`, `dfu`, `dmm`, `bat`, `lcd`, `led`, `key`, `backlight`, `scpi <line>`.
- `stock stats [clear]`: `reads N retries N no-answer N`. V07 drops ~1 in 200 transactions (all-0xFF reply); register reads retry up to 3 tries, writes are not retried (no readback). A genuine all-0xFF reply also counts as no-answer.
- `id`: Hantek serial (MachXO2 UFM @0x2B0, read-only, gated by IDCODE), serial suffix, MCU UID (12 B), AWG present/absent/unknown, model, FPGA IDCODE/USERCODE/TraceID. Same serial is the USB serial string and the `*IDN?` serial (UID hex if the UFM serial is missing). `unit_id.c`, awto-2000#253.
- `persist info`: `have <mask> armed <0|1> pending <0|1>; scope/awg/dmm valid`. `persist save <scope|awg|dmm> --yes`, `persist compact --yes` (erases whole UFM, restores stock + live blobs).

Persistence (`persist.c`, `ufm.c`, awto-2000#248): aw2 cal (scope, AWG, DMM) and settings (DMM function, AFE flags/mV, AWG Hz) are append-only blobs in the MachXO2 UFM, aw2 region from page 64; stock pages 0..47 are never touched.
- Read on boot; nothing writes until `persist_arm()` after boot. Settings save is debounced 5 s after the last change. Cal saves only on `persist save ... --yes`.
- Each blob has a version byte; a mismatch loads defaults and keeps the stored record.
- MCU-flash backup of the stock image is taken before any UFM erase (`ufm restore-stock --yes`). NVS holds only that backup.

RAM (APM32F103VET6 128 KB; budget B, awto-2000#241): LVGL widgets/draw formats/theme/flex/grid off, single draw buffer (6 % of screen), screen buffers on the LVGL heap, SCPI minimal error list. Sizes and their measurement sources are in `app/hw.conf` comments.

- **FSMC used for ONE device = the LCD** (parallel TFT @0x60000000); init in
  `FUN_08019488`/`FUN_08019562`.
- **FPGA = GPIO/SPI, NOT memory-mapped** (heavy GPIO use; corrected finding).
- **Peripheral usage (literal-pool refs):** GPIOA-E heavy, SPI1 (2), FSMC, TIM2 (52).

## What's PLACEHOLDER — you must trace the board to fill
Every **pin number** in the dts is a guess `[?]`. To make it real:
1. **GPIO init** — read the firmware's GPIO/RCC setup (the `0x40010800..0x40011800`
   accesses) to get which ports/pins are outputs/inputs → fills keys, FPGA ctrl,
   LCD control, DMM.
2. **Keypad matrix** — F1-F4/arrows/Power scan (and/or the 74x595 shift register).
3. **FPGA protocol** — the GPIO/SPI handshake + register map (sample-rate, trigger,
   AWG waveform table). This is the big custom driver (`hantek,machxo2-ctrl`).
4. **LCD** — the panel controller (reads `pGLCD_ID`) + FSMC timings.
5. **CS7721 DMM** — the serial read + range/function GPIOs.
6. **Clock tree** — HSE freq + PLL (8 MHz HSE; default PLL x9 = 72 MHz, hw overlay x12 = 96 MHz).

## Custom drivers to write (bindings referenced in the dts)
- `hantek,machxo2-ctrl` — FPGA config (JTAG bitstream) + runtime register access.
- `hantek,cs7721-dmm` — the dual-slope DMM read.
- LCD display driver (parallel TFT on FSMC).

## Build (once pins are filled)
```
west build -b hantek_2d82 <your-app>
# flash via the vendor DFU (F1+Power), or ST-Link SWD to 0x08005000
```

## ⚠️ Reality check
The original firmware is bare-metal (no Zephyr). This dts lets you **start fresh in
Zephyr**, reusing the hardware. The AWG/auto features are gated in the *original* fw
by a model byte — in your own firmware you control everything (subject to the AWG
hardware — 3PD5651E DAC + EL5166 amp — being populated on C-models).
