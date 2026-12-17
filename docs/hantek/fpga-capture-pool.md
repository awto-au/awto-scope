# Capture pool: regions, roll, segments, metadata header, frequency counter, EBR allocation

New capture gateware (awto-2000#316 / #325). Code: `fpga/hantek/rtl/capture/` (`region.py`, `meta.py`, `raw_pack.py`,
`freqcnt.py`, `pool_alloc.py`; encoders `dig_enc.py`, decimator `decim.py`). Counts: `fpga/hantek/scripts/capture_synth.py`.
Self-checks: run each `.py`; logs in `<repo>/tmp/logs/capture_*.log`.

## Pool and slots
- Pool = one linear space, 3584 words x 18 b (7 EBR x 512). Write port: one (arbiter). Read port: CPU/SPI, separate, so reads run while capturing.
- Read data is muxed from the 7 EBR by addr[11:9] (LUT mux, counted in `pool_mem`).
- Per channel the CPU sets `base`, `dlen`, `stride`, `nseg_m1`, `roll` (all word units, multiples of 4; `stride = dlen + 12`).
- Slot i = `base + i * stride`: 12 header words, then a ring of `dlen` data words. Single capture = 1 slot.
- Raw words: 9 samples -> 4 words (`raw_pack.py`); group start = word address & ~3 (ring and slot starts are 4-aligned).
- Digital words: self-contained RUN / LIT (`dig_enc.py`).

## Region state machine (`region.py`)
- `arm`: IDLE/DONE -> FILL, slot 0. `trig_en` = FILL and previous header written: AND it with the engine's `fire` before `trig`. Inputs: `trig` (+ `real`, `phase`) at the trigger clock; `hit` + `off` where the trigger word is written (raw: with `trig`; digital: DigEnc `hit`); `partial` from DigEnc; `post_done` = one-clock pulse at engine DONE (after the flush word).
- `post_done` (in POST) or `stop` closes the slot: header written through the arbiter, then next slot FILL, or DONE after the last slot / `stop`.
- `rearm` pulse at close when another slot follows: wire to the engine `arm`, RawPack.restart, DigEnc.clr. A partial raw group at the boundary is dropped. `post_done` or `stop` arriving while the previous header is written is held until it is done.
- Header re-arm: `trig_en` stays low until the 12 header words are written. Measured with 2 channels at full-rate raw: about 28 clocks per header.
- Stop in FILL = no trigger: header has `tv = 0`, `ts` and `end_wp` = stop point.

## Roll / read while capture
- Roll: `roll = 1`, `nseg_m1 = 0`, no trigger. `arm` starts, `stop` ends (header written at stop).
- Status the CPU reads: `wp`, `fill` (unread words), `lost`, `overrun`.
- CPU read offset = `(wp - dstart - fill) mod dlen`; read `n <= fill - 3` words (the newest words may still be in the arbiter FIFO), then `rd_ack` with `rd_n = n`.
- `fill == dlen` on a write: oldest word overwritten, `overrun` sticky, `lost` +1 (saturates at 255).
- After an overrun the next unread word is global index `acked + lost`; raw groups stay aligned (ring is 4-aligned).
- Checked: fast CPU no loss; slow CPU 31 words lost, every word read equals the written stream at its index.

## Segmented captures
- N slots (`nseg_m1 + 1`), each with its own header: `seg_idx`, `ts`, trigger position, `end_wp`, `wrapped`.
- `ts` = 40-bit timebase (`freqcnt.Timebase`, capture clock) at the trigger clock; CPU takes differences.
- Each slot is its own ring: pre-trigger data wraps inside the slot. Next slot starts with the sample after `post_done`, no dead time on data.
- Trigger during header write is ignored (`trig_en` low): minimum segment length = header write time.

## Metadata header (`meta.py`, 12 words x 18 b per slot)
- Words 0..10: fields packed LSB first in this order (182 of 198 bits used, rest 0). Word 11 bits 15:0: CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over words 0..10, each word MSB first. Bits 17:16 = 0.
- Static fields come from the config registers at write time (CPU must not change them while armed).

| field | bits | offset | meaning |
|---|---|---|---|
| fmt | 4 | 0 | format version, 1 |
| ch | 1 | 4 | channel |
| enc | 2 | 5 | 0 raw, 1 digital |
| dmode | 2 | 7 | decimator mode |
| il | 1 | 9 | channel is two interleaved ADCs |
| roll | 1 | 10 | roll capture |
| tv | 1 | 11 | 1 a trigger fired; 0 stopped without one, `trig_*` = 0 and `ts` = stop point |
| real | 1 | 12 | 1 edge trigger; 0 force / AUTO (#323 `trig_real`) |
| wrapped | 1 | 13 | ring wrapped in this slot |
| overrun | 1 | 14 | roll overwrote unread words |
| adrop | 1 | 15 | arbiter dropped words |
| lost | 8 | 16 | lost words, saturating |
| partial | 5 | 24 | digital: last word is a partial LIT of this many samples |
| rate_sel | 4 | 29 | ADC clock ladder index (#324) |
| n_m1 | 24 | 33 | decimator window - 1 |
| shift | 5 | 57 | decimator shift |
| seg_idx | 8 | 62 | segment index |
| nseg_m1 | 8 | 70 | segments - 1 |
| trig_wp | 12 | 78 | write pointer at the word holding the trigger (raw: at the trigger clock) |
| trig_off | 16 | 90 | raw: sample index in the group; digital: offset in the word (RUN samples / LIT bit) |
| trig_phase | 24 | 106 | raw-sample index inside the decimation window (#323 `trig_phase`) |
| end_wp | 12 | 130 | write pointer when the slot closed |
| ts | 40 | 142 | timebase ticks at the trigger |

- Decode order: ring words oldest first = `end_wp` onward if `wrapped`, else from slot data start. Raw: drop the partial group at `end_wp` and the group it overwrote.
- Trigger sample, raw: group start word = `trig_wp & ~3`; stream index = (word offset / 4) * 9 + `trig_off`.
- Trigger sample, digital: stream index = (samples covered by the words before `trig_wp`) + `trig_off`. Region latches `wp` and `off` at DigEnc `hit` (`off` = 0 when `trig_at_start`). Checked end to end against `dig_enc.encode`.
- CRC detects every single-bit error in the 12 words (exhaustive test).
- Open: if SPI CRC (#322) is enough, the header CRC can go (-90 LUT4 per channel, table below).

## Frequency counter (`freqcnt.py`)
- Per channel: comparator pin -> 2-FF sync -> rising edge. While the shared gate is open: count edges `n` (24 b, saturates, `ovf`), latch the timebase (low 32 b) at the first (`t_first`) and last (`t_last`) edge.
- Gate: `start`, then exactly 2^(g+1) clocks aligned to timebase bit `g` (g 0..31).
- CPU: `f = (n - 1) / (t_last - t_first) * f_clk`, needs `n >= 2`. Error = 1 clock on `t_last - t_first`, any input frequency. Check: n and dt exact vs the model.
- Limits: gate under 2^32 clocks (timebase wrap), n under 2^24 (pick `g` from the expected frequency), input edge rate under f_clk / 2.
- V07 REG02 b5 CMP_TO_SAMPLES (stock) puts the same comparator in the sample stream; here the pin goes to the counter directly.

## EBR pool allocation (`pool_alloc.py`)
- No fixed EBR-to-channel binding: regions are word ranges in the linear pool; a region may span EBR.
- Optional AWG table takes the top EBR; capture pool = 3072 words.
- Samples per slot (raw exact, digital worst-case floor; `pool_alloc.py` log):

| scenario | pool words | per channel dlen | raw samples per slot |
|---|---|---|---|
| 1 ch single capture / roll | 3584 | 3572 | 8037 |
| 1 ch, 16 segments | 3584 | 212 | 477 |
| 1 ch, 64 segments | 3584 | 44 | 99 |
| 2 ch equal split | 3584 | 1780 | 4005 |
| 2 ch 3 : 1 split | 3584 | 2676 / 884 | 6021 / 1989 |
| 2 ch, 8 segments each | 3584 | 212 | 477 |
| 2 ch, AWG table | 3072 | 1524 | 3429 |
| 1 ch digital single capture | 3584 | 3572 | >= 40482 |

- Segment cost: 12 words per slot.

## Write arbiter
- Per channel word FIFO, depth 1 (checked: 2 channels full-rate raw, channel B offset 0..8 samples, with headers: no word dropped; 2 digital channels toggling / random bits: no drop). Full FIFO drops the word: `adrop`, `lost`.
- Channels alternate; header words only when no data word waits.

## Register fields for the SPI map (#322)
Per channel (A and B):

| register | bits | dir | note |
|---|---|---|---|
| base | 12 | w | first word of region |
| dlen | 12 | w | data ring words per slot, multiple of 4 |
| stride | 12 | w | dlen + 12 |
| nseg_m1 | 8 | w | segments - 1 |
| ctl | roll, enc 2, dmode 2, il, rate_sel 4 | w | static while armed |
| n_m1 / shift | 24 / 5 | w | decimator (also in header) |
| lo / hi | 8 / 8 | w | digital thresholds |
| arm, stop | strobes | w | |
| rd_ack, rd_n | strobe, 12 | w | roll: free n words |
| status | state 2, seg 8, hdr_busy | r | state 0 IDLE 1 FILL 2 POST 3 DONE |
| wp, fill | 12, 12 | r | |
| flags | wrapped, overrun, adrop; lost 8 | r | |

Shared: freq gate `g` (5), `start`; per channel `n`, `ovf`, `t_first`, `t_last`; timebase (40, latch on read).

## LUT budget (yosys 0.70+336, `synth_lattice -family xo2`, 2026-12-17, awto-scope pool-meta, one block per run, I/O unconstrained)
LUT4 eq = LUT4 + 2 x CCU2. Slices >= max(LUT4 eq, FF) / 2 with 640 available. Reproduce: `python3 fpga/hantek/scripts/capture_synth.py` (log `tmp/logs/capture_synth.log`).

| block | n | LUT4 eq each | FF each | EBR each | LUT4 eq total | FF total |
|---|---|---|---|---|---|---|
| decim | 2 | 348 | 99 | 0 | 696 | 198 |
| trigger (#323) | 1 | 196 | 57 | 0 | 196 | 57 |
| dig_enc (v2) | 2 | 103 | 78 | 0 | 206 | 156 |
| raw_pack | 2 | 65 | 20 | 0 | 130 | 40 |
| region | 2 | 585 | 244 | 0 | 1170 | 488 |
| write_arb (2 ch, FIFO depth 1) | 1 | 161 | 63 | 0 | 161 | 63 |
| pool_mem (write + read port, 7 EBR) | 1 | 131 | 53 | 7 | 131 | 53 |
| timebase (40 b) | 1 | 40 | 40 | 0 | 40 | 40 |
| freq_gate | 1 | 31 | 4 | 0 | 31 | 4 |
| freq_cnt | 2 | 44 | 92 | 0 | 88 | 184 |
| **existing blocks** | | | | 7 | **2849 (223 % of 1280)** | **1283** |

- Not built, no counts: SPI slave + register map (#322), clock / interleave merge / 595 front end (#324).
- The existing blocks alone are 1569 LUT4 over budget. Rice blocks (`rice_enc`, `bitpack`) are superseded and not counted.
- Region breakdown (LUT4 eq each): full 585; without header CRC 539; without CRC and roll 488 (yosys rows `region_nocrc*`). Earlier build (7 fewer header bits, no trigger_phase): header mux about 134 LUT4, CRC about 90, roll about 42.
- Levers, not built, estimates only:
  - Header CRC off (SPI CRC covers the link; stored headers are outside the rings): about -90 total (measured as the variant above).
  - One shared header writer (mux + CRC) for both channels: about -130 to -180 (estimate).
  - decim multi-cycle shifts (#316 comment, step 2): savings not measured.
  - One decimator + one encoder time-shared when a single channel runs: not possible when both run.
- Decision needed: the capture datapath is about 2x the device. Candidates to drop or share: per-channel decimator modes (AVG / HIRES shifters), per-channel header/segment logic, 40-bit timebase to 32 b.

## Overlap with existing gateware (merge path)
- `fpga/hantek/rtl/scope_capture.py` (aw2): one 2-samples-per-clock ring + Schmitt trigger + freeze, wp_trig sample resolution; `aw2_gateware.py` uses it with a 128 x 16 ring. Not touched.
- Overlaps this work: ring + wp_trig (replaced by Region slots + header), `decimate.py` (older power-of-2 decimator; `capture/decim.py` is the #189 version with MINMAX/HIRES), trigger (scope_capture's vs `capture/trigger.py`).
- Merge path: keep scope_capture's front end (2-wide pair stream, trigger pipeline) only if the 2-wide input is needed; feed Region from `trigger.py` + an encoder. Region needs a 2-wide raw packer first (open item below).

## Open items
- 2 samples per clock: RawPack takes 1 sample per clock. A 250 MSa/s interleaved channel on a 125 MHz fabric clock needs a 2-wide packer (9 clocks -> 8 words) and 8-word groups; not built (#324 clock plan decides).
- `trig_en` gating: the engine ANDs it with `fire`; a trigger masked by it is not retried. Needs `pre` samples to cover the header write (about 28 clocks, 2 channels full rate).
