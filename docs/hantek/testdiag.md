# Test & Diag FPGA personality (TDG1)

- Purpose: bring-up / calibration image, loaded to FPGA SRAM (never flashed to config flash). Menu > Diag does it from the image stored in MCU flash (below).
- Principle: anything the MCU can do is in the MCU. The FPGA does only what needs FPGA speed or pin access. Decision: awto-au/awto-2000#328 (2026-12-21).
- Source: `fpga/hantek/rtl/testdiag/` (Amaranth), models in `td_models.py`, sims `td_sim_blocks.py` / `td_sim_top.py`.
- Build: `fpga/hantek/scripts/run_testdiag_diamond_build.py --par-cost 1 --out <abs> --log <abs>` (features default `awg`; capture is always on).
- Shell: `td ident | cap | awg | meter` (`code/a2k_board/src/td_shell.c`); load with `fpga load sram --yes` (image linked via `-DAW2_FPGA_IMAGE_PATH`, never committed).
- Reuses aw2: PLL / ODDR top, EFB SPI front end (24 MHz), AFE 595 shifter, offset PWM, byte protocol. USERCODE `AW2G`. Image version 2.
- Clocks: capture write in `sync` (125 MHz); sample playback and the protocol in `bus` (62.5 MHz). Reason: EBR clock-to-out ~5.2 ns + logic does not close at 125 MHz.
- Removed (git history, commit `65c674a`): SPI link test (frame sync plus real transfers test the link), FPGA meter, entry-list AWG (HOLD / RAMP / JUMP / END).

## Diag mode (Menu > Diag, CONFIG_AW2_DIAG_MODE)
- Image: built from source by `fpga/hantek/scripts/td_image.py` (Diamond flow above; cache `~/.cache/awto-scope/td_image/td_<hash>.bit`, key = sha256 of the RTL, Diamond / Amaranth versions). Not in the firmware: the host uploads it (`awto-2000 scripts/fpga_image_tool.py upload diag`, SCPI `:FPGA:IMAGe:*`, shell `fpga img`; RAM only, lost at reset). Menu > Diag without it shows `needs PC: load Diag image`. No bitstream is committed.
- Reproducible: the `.bit` header date is set to a fixed string; two independent builds are byte-identical.
- Enter (`screen_diag.c`): `scope_acq_cal_begin()` parks acquisition, `fpga_diag_enter()` loads the image (same loader as `fpga load sram`), the screen shows the live `td_measure()` stats and an AWG player.
- Exit (any key that leaves the screen): AWG stop, `fpga_diag_exit()` = REFRESH from config flash + front-end resend, `awg_resync()`, `scope_cfg_touch()`, acquisition resumes if it ran.
- While open, `fpga_awg_set()` returns -EBUSY (the T&D image owns 0x1E20..). The `td` shell works; shell and screen share one lock.
- Bench: `ui diag open|close|wave|rate|status`, then `td ...`; awto-2000 `scripts/diag_mode_bench.py`.

## Capture memory
- Memory word = 72 bit = 4 x 18 bit (4 x EBR 512 x 18). Read as 16-byte slots: `CAP_MEM 0x4000 + word*16`, bytes 0..8 = word, little endian.
- Capture value (18 bit): `[7:0]` A sample, `[15:8]` B sample, `[16]` 0 (clip is counted by the MCU), `[17]` event (AWG loop start, sample 0).
- Lane k of word w = clock 4w+k (lane 0 earliest). Raw, no decimation, no trigger; start/stop by command; 512 words = 2048 samples.
- once: stops when full (wp = 512). ring: wraps, wp = next word to write.

## Sample playback AWG
- Sample memory: 2048 x 12 bit = 3 EBR (2048 x 4 each; one 2048 x 12 memory maps to 4 EBR in LSE). The 4 other EBR are the capture lanes.
- MCU writes sample n at `AWG_MEM 0x6000 + 2n`: byte 0 = bits 7:0, byte 1 = bits 11:8 in the low nibble (committed on the odd byte).
- The write address auto-increments within a 256-byte page only: write in aligned bursts of 128 samples.
- Playback: samples 0..LAST in a loop, one sample per DIV + 1 bus clocks. `LAST` = length - 1 (11 bit), DIV >= 1 (EBR read takes 2 clocks): max 31.25 MS/s, min 62.5 MHz / 65536.
- start (cmd bit 2): restart at sample 0. stop (cmd bit 3): freeze; DAC holds the last sample, or the DC value when dc_en. Power-down pin follows `running | dc_en`.
- Loop marker: sample 0 sets the capture event bit.
- Shell: `td awg <sine|square|tri|ramp> [len 2..2048] [div 2..65536] [amp 0..2047]`, `td awg list <div> <v0> [v1 ..]` (12-bit values, up to 8), `dc <hex12>`, `mute <0|1>`, `p61 <0..3>`, `stop`. `div` is the sample period in bus clocks (register = div - 1). Shapes computed in the MCU.

## Registers (SPI-v2 address)
- Writes: `1C80` command (bit0 cap start, 1 cap stop, 2 awg start, 3 awg stop; write 1 = pulse/toggle); `1C81` capture config (bit0 once); `1E20` AWG ctrl (bit0 dc_en, bit3 mute, bits5:4 p61); `1E22/23` DC value; `1E24/25` LAST (length - 1); `1E26/27` DIV; AFE `1D00-02`; offset PWM `1D10-13`; fast `1D20`.
- Reads: window `1F00` (64 B; 1C-1E pages are shadowed in the MCU so reads live here): `00` status (bit0 cap running, 1 cap full, 2 awg running), `01/02` capture wp, `03` version, `04` PLL, `05-08` ident "TDG1".
- Offset PWM word: 14-bit counter, low 2 bits of the 16-bit word ignored.

## MCU meter (`td meter [captures 1..32] [lo hi]`)
- Runs raw captures (2048 samples each, 16.4 us), reads the 512 words, and computes per channel: mean, RMS, AC RMS, min, max, pk-pk, rising Schmitt crossings (lo/hi codes, default 112/144), clip count (code 0 or 255). All in codes.
- Replaces the FPGA meter (gated sum / sum of squares / min / max / crossings). Window is 16.4 us per capture; the MCU adds up repeated captures.

## Sanity review: could the MCU do it?
| Block | MCU instead? | Verdict |
|---|---|---|
| Raw capture (4 EBR, 125 MHz write) | No: samples arrive every 8 ns, the MCU sees 1 byte per SPI byte at 24 MHz | stays |
| Capture clip flag (bit 16) | Yes: the MCU reads every sample anyway | cut |
| Capture user mark (cmd bit 6) | Yes: read wp right after the action (RD 01) | cut |
| Capture once / ring | Ring (pre-stop history) needs the FPGA writing continuously; a few LUT4 | stays |
| AWG loop-start event in capture | No: the MCU cannot know the loop phase against 125 MHz samples | stays |
| Sample playback (address counter, divider, output reg) | No: DAC pins are FPGA pins, rates up to 31 MS/s | stays |
| Waveform maths (sine, square, tri, ramp, list) | Yes | in the MCU |
| Meter (sum, sumsq, min, max, crossings) | Yes: from the raw buffer | cut, in the MCU |
| SPI link test | Yes: frame sync plus real transfers | cut |
| AFE 74HC595 shifters + divider | No: 595 pins are FPGA pins | stays |
| Offset PWM x2 | No: PWM pins are FPGA pins, MCU timers are not routed to them | stays |
| FAST pins, awg_mute, p61 | No: FPGA pins | stays |
| PLL lock readback, ident, version | No: only the FPGA knows its PLL state and image | stays |
| Protocol engine, read window, capture byte select | No: the byte-stream front end is the only path in | stays |
| Toggle-pulse CDC (cap start/stop, event) | No: bus to sync clock crossing | stays |

## Fit (MachXO2-1200HC, Diamond 3.14 LSE, goal Timing, par cost 1; 1280 LUT4, 640 slices, 7 EBR)
- Image (capture + sample playback + shell): 661 LUT4 (52 %), 341 slices (53 %), 541 FF, 7 EBR (4 capture lanes + 3 sample memory).
- Timing: all setup/hold paths meet at 125 MHz (clkos) and 62.5 MHz (clkos2; 70.8 MHz fmax). One flag remains: IOLOGIC minimum pulse width on the shared ODDR encode-clock output (component limit 104 MHz vs 125 MHz), identical in the aw2 v6 image.
- Measured 2026-12-21, rework commit; the per-variant history of the earlier build is in awto-au/awto-2000#328 comments.
