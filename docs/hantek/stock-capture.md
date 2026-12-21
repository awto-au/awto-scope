# Scope capture on the stock V07 design (awto-2000#245)

Removed from main (awto-2000#336): main firmware is aw2-only. This doc describes the code as it is on branch `stock-v07`.

## Branch `stock-v07`
- Frozen at 1e7416d, for tests against stock V07 only. No development; fixes go to main.
- Build: `west build -b hantek_2d82 <app> -- -DEXTRA_CONF_FILE="hw.conf;lcd_dma.conf" -DDTC_OVERLAY_FILE=<app>/boards/hantek_2d82_hw.overlay`; `CONFIG_AW2_STOCK_FPGA=y` is in its hw.conf.
- Needs stock V07 in the FPGA. The `fpga cfg` writer is on main only: run `fpga_cfg_write.py --target stock --write` (awto-2000 `vendors/hantek/2d82/scripts/`) with main firmware, then flash the `stock-v07` build. Restore with `--target scope --write` on main firmware.
- `scope_acq` there picks per capture: aw2_gateware if it answers, else stock V07 if REG 05 byte 6 is 7.

## Frame
- `struct scope_frame`: CH1 `s[256]`, CH2 `s2[256]`, `mv_per_div` / `mv_per_div2` (0 = no CH2), `ts` (s per sample, every backend).
- Trigger sample at index 128 in both channels.
- Stock gives CH1 and CH2 on the same time base (dual mode: ring byte pairs).

## Capture (`scope_acq_stock.c`, `stock_fpga_cap_*`)
| Step | Wire | Notes |
|---|---|---|
| front end | `[a8][00\|01][cfg]`, 50 ms, `[a8][..][cfg&f6]`, 50 ms | via `fpga_afe_set` (dispatches on design) |
| config, only when settings differ from the register shadow | REG 0a/0c, 02 (RMW, bit0 = trigger CH1), 03, `[c8][07][arm]` + 50 ms, REG 0f, 0e = 0x0c, 06/08 | ~0.2 s |
| per frame | REG 17 write (re-arm), poll REG 00 bit1 | poll = 1/4 of the post-trigger fill, 1 ms .. one display refresh |
| done | REG 01 (trigger word) x 2, REG 03 (end word) x 2 | needs end - trigger >= 256 B or the frame is dropped |
| read | `[a4][01][lo][hi][a4][01]` + 512 B from trigger - 256 B | split at 0x1800; even byte = CH1, odd = CH2 |

- Rate: 500 MHz / (arm + 1) / (div + 1). Fastest step whose 256 samples cover 12 divisions: 125, 100, 50, 20 MS/s, then 10 MS/s / (1-2-5 x decade).
- Trigger: REG 03 band (L-10, L, L+10) rising, (L+20, L+10, L) falling; L clamped 10..235; ANY = rising. Level is a raw ADC code, as on aw2.
- Offset DAC: stock UFM scope-cal zero code, dual mode, per channel and V/div step (UFM pages 5..9, valid flag page 47). Mid-scale 0x8000 if the block is invalid.
- REG 17 = 0x01: bit0 = AUTO sweep, so a capture completes without a trigger event (0 = NORMAL, waits). Bench: awto-2000#276.
- Faster than 125 MS/s per channel (stock single-channel interleave) is not used.

## Calibration
- Gains are the stock volt-cal floats, `a2k_cal_gain(cal, mode, ch, step)`: mode 1 (dual), ch 0 for `s`, ch 1 for `s2`. Plugs in per channel (awto-scope#1).
- Samples correct about ADC 128 and are clamped; trigger codes stay raw.

## Open (bench decides)
- REG 06/08 unit in dual mode (bytes or pairs): `stock rd 1`, `stock rd 3` after a capture, (REG03 - REG01) x 2 = 286 B means bytes, 574 B pairs.
- REG 00 bit1 right after the REG 17 write: stale done would repeat the previous window.
- UFM page reads while the V07 design runs (first capture only).

## Bench plan (AWG on CH1 and CH2)
1. `stock rd 5 8`: byte 6 = 07. `stock awgsine`, then `stock wr 0x18 0x1c 0x43 0 0` (1 kHz: word 17180 = f x 2^32 / 250 MHz).
2. Both inputs 5 V/div DC, 200 us/div (rate 100 kS/s, 10 us per sample, 2.56 ms record = 2.5 cycles).
   - Scope screen: yellow CH1 and green CH2 sines overlaid, trigger marker on the CH1 level, "1:5V 2:5V" in the top bar.
   - SCPI (`:RUN`): `:MEAS:ITEM? FREQ,CHAN1` and `,CHAN2` both 1.000 kHz within 1 %.
   - `:MEAS:ITEM? VPP,CHAN1` equals `,CHAN2` within 2 % (same signal, per-channel gain and offset).
3. Amplitude: scope VPP vs the DMM Vpp of the AWG output. With cal: within 2 %. Without: off by the stock gain (1.04..1.11 by step), the same on both channels at a given V/div.
4. Sweep V/div (1 V, 2 V, 5 V at matching AWG amplitude) and time/div (5 us .. 2 ms): trace stays centred (zero code), sine period matches.
5. CH2 only: disconnect CH1; CH1 trace flat at centre, CH2 unchanged. Swap leads: traces swap.
6. Trigger: UP/DOWN moves the trigger level; TRIG toggles rising/falling; the sine starts at the marker.
7. Record: `stock stats` (retries), capture rate in frames/s at 200 us/div, flash and RAM from the build.
