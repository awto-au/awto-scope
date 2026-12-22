# code/a2k_board: numbers moved out of code comments (awto-2000#398)

Spec/datasheet values and measurements removed from comments. Grouped by file and symbol.
Delay margin = datasheet value minus 10 %; limit = 1.25 x expected worst case.

## src/battery.c
- ADC clock: 96 MHz / 8 = 12 MHz (rated max 14 MHz). Conversion 239.5 + 12.5 cycles = 21 us; limit x1.25.
- `TS_START_US`: temp sensor tSTART max 10 us, minus 10 %.
- tSTAB (ADC) 1 us, covered by the TS_START wait.
- ADC calibration: 83 ADC cycles = 7 us.

## src/dmm.c
- `SR_PHASE_US` / `SR_LATCH_US`: stock pace 100 us per clock phase, 200 us latch pulse. At 1 us no frames arrive (bench 2026-12-14).
- Drive PWM duty: stock CCR3 300 of ARR 650, PWM2 mode -> high 351 / 651 counts = 54 %.
- `STALE_MS`: slowest measured frame gap 900 ms (volts, ohm; #313). `STALE_CAP_MS`: open cap input sends one frame, then none for 6 s+ (#313).
- `SEQ_MAX_MS`: CONT sequence = OHM_BASE 500 ms + two SELECT pulses (200 ms each) + 100 ms + frame check, twice (select_ohm).

## src/lcd_panel.c
- `PIN_OUT_PP`/`PIN_AF_PP`: F1 CRL/CRH MODE=11 is 50 MHz.
- Init: SLPOUT, wait 120 ms (datasheet), DISPON. Coded delay 108 ms = stock 120 ms minus 10 %.
- `gram_read_btr`: ST7789V TRDLFM 355 ns, TRDHFM 90 ns, TRCFM 450 ns (ILI9341 same).

## src/stock_dfu.c
- `USB_DETACH_MS`: D+ held low several 1 ms USB frames.
- `HSI_WAIT_CYCLES`: HSI start-up max 2 us (STM32F103 tSU(HSI)) x1.25 at 72 MHz.
- Stock SystemInit sets 72 MHz from HSE.
- APM32 USBDPSC bit 23: reset to /1.5 for the bootloader's 72 MHz.

## src/ufm_spi.c
- `ERASE_LIMIT_US`: TN-02163 Table 20.1 tErase(max) LCMXO2-1200 = 15000 ms x 1.25. Typ-max UFM erase 700 ms is an average.
- `PROG_LIMIT_US`: page program 0.2 ms average per page, no max (TN-02163 Table 20.1).
- `ENABLE_POLLS`: ISC_ENABLE_X settle 5 us (TN-02155), polled 8 x ~1 us.
- `k_busy_wait(4)`: 5 us minus 10 %.

## src/fpga.c
- PLL lock: tLOCK 17.5 ms max (DS-02056) x1.25.
- Ring time: 8 ns sample clock period.
- Capture timeout: fill + post at 250 MSa/s >> decim, x1.25, + 2 ms SPI poll overhead (also include/a2k_board/fpga.h).

## src/fpga_shell.c, src/lcd_shell.c
- Shell thread join limit 10 ms.
- Free-time ratio: idle rate = idle / (idle_ms * 1000 us).
- Capture sample period 4 ns << decim.

## src/td_shell.c
- Raw capture: 2048 clocks at 125 MHz = 16.4 us; poll limit 5 ms = 1.25 x a slow poll.
- Sample period = div bus clocks at 62.5 MHz (also include/a2k_board/td.h).

## src/apm32_clock.c
- FLASH wait states: 3 up to 96 MHz, 4 above (undocumented, APM32 UM FMC CTRL1 WS). Applies above 72 MHz.
- USB needs PLL = 48/72/96/120 MHz.

## src/buzzer.c, include/a2k_board/buzzer.h
- Stock tone 3030 Hz; key click = 60 cycles. Square wave at 50 % duty.

## src/keypad.c
- Scan period 10 ms: far under ~100 ms where a press feels late; stock scans every 40 ms.
- Select settle 1 us: stock reads after a few SPL calls (< 1 us); 1 us is the k_busy_wait floor.

## src/lcd_xfer.c
- Longest CPU stall = flash page erase tERASE 3.5 ms (APM32F103xE DS V2.2 Table 31) x1.25.
- DMA wait: wire 0.2 us/px (1.25 x slowest FSMC, #229) + `LCD_STALL_US` + 1 tick (100 us) K_USEC rounding.

## src/machxo2_cfg.c
- tErase(max) LCMXO2-1200 = 15000 ms, x1.25 (TN-02163 Table 20.1).
- tProgramCFG 0.2 ms average per page, no max; slowest of 2175 pages measured 440 us (awto-2000#336), x1.25.

## src/supervisor.c
- PLL input: HSE 8 MHz or HSI/2 4 MHz.
- `persist_poll()` cadence <= 10 ms from the msgq timeout.

## src/a2k_fpu.c
- FPUPSC /1: APM32 UM p.67 sets no frequency limit at HCLK 96 MHz.

## src/console_usb.c
- App TX ring + CDC ring (256) hold ~350 B = ~10 ms of shell burst at USART wire rate (100 B/ms) vs 64 B/ms worst-case drain. RAM-bound (awto-2000#241).

## src/fpu_ieee.c, src/fpu_shell.c
- Per input: 9 ops x (soft + lean) <= 2 us each = 36 us; x1.25 = 45 us; plus 5 s UART print time.
- Bench join: 17 ops x ~12 inputs x 4 runs of at most ~50 ms soft, well under 30 s.

## src/isr_stack_watch.c
- Poll 10 ms, matching the keypad ISR.

## src/machxo2_load.c, src/machxo2_sspi.c
- Waits: 200 us after ISC_ERASE (TN-02155 s9.4); ISC_ENABLE 5 us; tREFRESH MachXO2-1200 1.9 ms typ (DS-02056 Table 3.33).
- Enable wait = 5 us minus 10 %, then 8 busy polls of 1 us = 1.6x.

## src/power.c, include/a2k_board/power.h, include/a2k_board/persist.h
- Battery sample: one 0.5 ms ADC burst per 2 s.
- `power_poll` caller period <= 10 ms; `persist_poll` caller period <= 100 ms.

## src/shell_uart_ring.c
- Log writer wait: 96 B x 10 bit / 6 Mbaud = 160 us worst case; tick granularity 1 ms.

## src/spi1.c
- Byte time in cycle-counter ticks: 8 bits x divider / clk, +25 %.

## src/usb_scope.c
- One FS packet = 1 ms of frame time, one IN URB per frame; reply dropped after 100 ms of host not reading (same as SCPI port).

## src/usbd_dev.c
- Shell TX ring drains at 115200 baud: 40 B = 3.5 ms; 100 ms delay is ample.

## include/a2k_board/awg.h
- `awg_set_freq` minimum 1 Hz. `awg_defaults`: sine 1 kHz, 1 V peak, 0 V offset, duty 50 / 25-25-25.

## include/a2k_board/backlight.h
- Level 1..10 -> level * 10 %.

## include/a2k_board/fpga.h
- `FPGA_REG_AWG_FREQ`: f = word * 125 MHz / 2^32. AWG table rate hz <= 62.5 MHz.

## include/a2k_board/probe_comp.h
- Factory probe-comp signal: AWG rectangle 1 kHz, 2.0 V peak, 50 % duty, 0 V offset (awto-2000#385).

## include/a2k_board/ui/layout.h
- Status bar height ~7.5 % of h; softkey bar ~8 % of h.
