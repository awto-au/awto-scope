# Facts moved out of code comments (app, lib, scripts, RTL)

- Source: comment_measure cleanup, awto-2000#398. Code comments point here; numbers live here.
- Values below are as written in the removed comments; conditions as stated there.

## code/app/src/cal_run.c
- `AWG_SETTLE_MS`: first frame after `awg_set_offset_mv()` returns is already inside the mains hum (+-1 code); frame period 1 ms.
- Capture: 250 MSa/s forced, newest 512 ring bytes (256 even) per frame, ~0.9 ms each; 20 frames 2 ms apart span two 50 Hz periods (40 ms).
- `LIM_INL_MCODE`: 1 code = 3 sigma + margin, plus the AWG deviation measured in the same run (one AWG step is 3 codes at 10 mV/div).
- `LIM_OFF_MCODE`: 0.5 code = 3 sigma.
- `LIM_GAIN_PPM`: 1 % gain, only where +-level covers `GAIN_MIN_CODES`.
- `LIM_AWG_UV`: AWG vs DMM over +-2 V; AWG curvature +-10 mV (13-point DMM sweep, #246 comment); 20 mV = 1 % of the span + 2 DMM digits.
- `DIFF_*`: repeatability of one run = 0.5 code, 0.2 % scope gain, 0.1 % AWG gain, 1 mV.

## code/app/src/can_mode.c
- `POLL_MS`: record FIFO holds 128; shortest frame is 47 bits at 1 Mbit/s = 47 us; 6 ms of back-to-back frames fill it; poll 2 ms.
- Arm delay: pre-trigger fill is at most 128 x 2^7 x 16 ns.
- Snapshot sample period 16 ns.
- Level thresholds: +-10 % of the swing around the midpoint.
- Divisor table: bus clock 62.5 MHz / (div + 1) = 4 x bit rate.

## code/app/src/scope_acq*.c / scope_acq.h
- `AUTO_MIN_MS`: a 20 Hz edge still wins over the AUTO force.
- SAMPLE channel byte = 2^(n+1) x 4 ns; n = 0 is 125 MSa/s. Dual digital: 8 ns clock, column n = 8 ns << (deff - 1), fastest 125 MSa/s.
- Roll: ring holds 805 ms at decim 15; one sample = 4 ns << 15 = 131 us.
- Digital wait: pre + post words need ~80 periods; 1 s wait = signals above ~100 Hz.
- `SCOPE_ACQ_DIG_SLOW_PRE_WORDS` applies slower than 2 ms/div. `DIG_SHIFT_MAX`: 4 ns << 26 = 17 s of screen; 1 s/div needs 24.
- `SCOPE_ACQ_TB_DEFAULT` 7 = 1 us/div.

## code/app/src/screens
- `screen_cal.c` RENDER_MS: elapsed shows 0.1 s; render ~10 ms.
- `screen_can.c` RENDER_MS: 5 Hz. `screen_diag.c` RENDER_MS: capture + stats ~10 ms, 4 Hz. `screen_diagpage.c`: 4 Hz.
- `screen_diag.c` `s_div`: bus clock 62.5 MHz.
- `screen_splash.c` FADE_STEP: 50 Hz.

## code/app/src/remote
- `scpi_awg.c` PCOMp: square 1 kHz, 2 V peak (#385).
- `scpi_misc.c` reboot delay: 12 B reply at full-speed USB takes under 1 ms.
- `scpi_port.c` TX wait: pending IN URB frees a packet per 1 ms frame; 100 ms = host not reading.
- `scpi_scope.c`, `scope_autoset.h`: trigger level 50 %.

## code/lib
- `scale.h`: `A2K_SAMPLE_PS` 250 MSa/s = two AD9288 slices at 125 MHz interleaved; ring 805 ms at decim 15; formatter examples include "85.3ns".
- `awg_wave.c` / `awg_wave.h`: DDS clock 250 MHz equivalent.
- `measure.h` / `measure.c` / `meas_all.c`: pp_robust trims 0.5 % (>= 1 sample) per tail; rise/fall use 10-90 % of the trimmed span.
- `tests/test_autoset.c`: 1 kHz, 1 ms period, ~4 periods over 12 div -> 250 us/div -> 500 us step.
- `tests/test_scale.c`: 256 samples x 4 ns = 1.024 us >= 12 div; up to 85 ns/div.
- `tests/test_cal.c`: gain +1 %, 2 %. `tests/test_measure.c`: 25 % duty; 10-90 % ramp over 20 samples = 16 samples.
- `zephyr/src/lvgl_task.c`: `lvperf` flags runs over 20 ms; `lvredraw` wait = (n+1) x 140 ms (1.25 x slowest full redraw seen) + 100 ms supervisor tick.

## code/scripts/lcd_dump.py
- `FIRST_LINE_S`: firmware waits up to 116 ms for a render (lvgl_task.c), x1.25 plus USB polling.
- `LINE_GAP_S`: GRAM read is 48 reads x 470 ns per line; gap is USB CDC shell pacing (#274).

## fpga/hantek
- `aw2_gateware.py`: pin 61 field 1/2 = 125 MHz clock; phase counter step 4 per 62.5 MHz bus clock = 250 MHz count rate; DDS at 125 MHz DAC clock.
- `can/can_gateware.py`: 1 us = 62.5 bus clocks.
- `capture/clkplan.py`: fallback ENC 100 MHz = 200 MS/s interleaved.
- `decimate.py`, `scope_capture.py`: compare + select / 8-bit compare + routing did not fit 8 ns.
- `scripts/enc_phase_bench.py`: 250 samples over 24 MHz SPI; uart_seq reply limit 3 s.
- `scripts/minmax_bench.py`: fresh frame at 1 ms/div = 2 x 12 ms record + poll < 0.1 s.
- `scripts/ring_bench.py`: fresh frame <= 2 records of 25 ms + ring read 7 ms + poll.
