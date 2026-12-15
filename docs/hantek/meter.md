# Meter readings from the scope inputs (awto-2000#263)

## Pieces
- `lib/src/dsp/meter.c` (`a2k/dsp/meter.h`): integer accumulator over frames, host test `lib/tests/test_meter.c`.
- `app/src/meter.c` (`meter.h`): `meter_read(ch, frames, &r)` blocking, `meter_stream_feed()` for a screen that already gets frames, `meter_zero(ch, frames)`.
- SCPI `:MEAS:ITEM? VDC|VACRMS|VTRMS|MFREQ[,CHANn[,frames]]` (scpi.md), shell `meter [zero] [1|2] [frames]`, first line of the scope screen measurement bar (CH1).

## Method
- Per frame: `a2k_measure` period, window = floor(n / period) whole periods plus a fractional-weight (Q8) last sample; no period (DC, flat) = whole record.
- Accumulate sum and sum of squares of (code - 128), Q8 weights, 64-bit; at most 128 frames (`cnt * sumsq` stays under 2^64).
- Result in uV: mean = sum / cnt, AC RMS = sqrt(cnt * sumsq - sum^2) / cnt, AC+DC RMS = sqrt(ac^2 + mean^2), scaled by mV/div x 40 uV per code. `n_eff` = sum of weights.
- Restarts on a V/div or time/div change. Frames are the gain-corrected 8-bit codes (stock volt-cal).
- Zero: stock offset-DAC zero code is already applied in capture. `meter zero [ch]` (input shorted or GND) stores the residual per channel and V/div step in `persist_cal_scope().offset[ch][step]` (1/16 code), subtracted from DC readings.

## Bench plan (AWG on CH1 and CH2, DMM on the same source)
1. `stock awgsine` 1 kHz, both inputs DC, 1 V/div, `:RUN`. `meter 1`, `meter 2`: freq 1000 Hz +-1 %, `whole` set, n_eff close to frames x 256 (loses < one period per frame).
2. AWG DC offset 0 V amplitude 2 Vpp: dc within the zero error (< 20 mV before zero), acrms = 0.707 V, rms = acrms (pp 2 V). DMM AC V agrees within 2 %.
3. Short the inputs (or coupling GND), `meter zero 1`, `meter zero 2`; power-cycle; `meter 1`: dc under 2 mV at 1 V/div (a code is 40 mV).
4. AWG offset +1.000 V (DMM DC V): `VDC` = 1.000 V within 2 %; `VTRMS` = sqrt(acrms^2 + 1). Repeat at 2 V/div and 500 mV/div with matching amplitude.
5. `VDC,CHAN1,1` versus `,128`: scatter of repeated readings falls about 1/sqrt(frames) until it hits a floor (INL or AWG drift); record the floor.
6. Square wave 1 kHz (period 1 ms): same acrms as pp/2; a non-integer-period setting (e.g. 1.37 kHz) leaves mean error well under 1 code.
7. Time per `meter 1 32` at 200 us/div; flash and RAM from the build.
