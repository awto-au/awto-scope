# SPI-v2 — the redesign host interface (supersedes the OEM SPI)

> The new capture gateware uses [SPI-v3](fpga-spi-v3.md) (48 MHz, CRC, word frames). This page stays the aw2 / V07 reference.

The clean, extensible SPI protocol between the STM32 (master) and the redesigned
MachXO2 scope FPGA (slave). It replaces the OEM's fixed capture/AWG protocol
(`0xa4` raw-ring burst + cal/AWG writes, which exposes nothing else) with a
uniform framed protocol over a flat resource address space — modelled on Red
Pitaya's register semantics (`fpga-scope-research.md` §2) and standard
MachXO2 SPI-slave patterns.

Implementation: `fpga/hantek/rtl/aw2_gateware.py` (Amaranth, self-checked). What
it decodes today is in **Status** below; the rest of this page is the target spec.

## Electrical

Mode-0 SPI (CPOL=0, CPHA=0), MSB-first, FPGA is the slave. Pins from the
recovered hardware map: **SCK=31, MOSI=49, MISO=32, nCS=27**.

- `aw2_gateware` clocks the slave directly from SCK: MOSI sampled on the rising
  edge, MISO shifted on the falling edge, frame state reset while nCS is high.
  SCK is not limited by the fabric clock.
- Placed SCK Fmax: see `fpga-redesign-plan.md` (measured table). Above the
  STM32F103 SPI1 maximum of 36 MHz (PCLK2/2).

### SPI1 SCK rate (awto-2000#317)

aw2 runs SYSCLK 96 MHz, APB2 /1, so SCK = 96 MHz / divider (/2 48, /4 24, /8 12 MHz).

| Link | Rated max | Board allows | We run | Why |
|---|---|---|---|---|
| Runtime (CS PA4, `fpga_spi`) | PCLK2/2 = 48 MHz | 24 MHz (48 MHz: capture rc -5, no data) | 24 MHz (pclk/4) | fastest divider that works; MISO timing above it (#283, #317). Stock runs 18 MHz (72 MHz /4) |
| SSPI config (CS PB4, `machxo2_sspi`) | MachXO2 slave SPI CCLK 66 MHz (DS-02056) | 24 MHz (48 MHz: wrong IDCODE) | 24 MHz (pclk/4) | tSTCO 10-14 ns must fit half a period; same divider as runtime (#317) |

36 MHz is not a divider at 96 MHz; it needs SYSCLK 72 MHz (/2), which costs CPU and USB clocking, so it is not run.
- Config registers live in the SCK domain; `0x1C01` (arm) crosses to the fabric
  clock through a toggle + 2-flop synchroniser, so write config before arming.
- Status/pointer reads sample fabric-clock signals asynchronously: poll STATUS,
  then read `wp_trig` and the ring once frozen.

## Framing

```
CS↓  [CMD]  [ADDR_HI]  [ADDR_LO]  [payload …]  CS↑
```

Address auto-increments across a burst, so one framed transaction reads/writes
a contiguous span. Reads return data starting on the byte after `ADDR_LO`.

| CMD | Name | Payload |
|-----|------|---------|
| `0x03` | READ | none → device returns bytes from ADDR, auto-increment |
| `0x02` | WRITE | data bytes → written to ADDR, auto-increment |
| `0x05` | STATUS | none → 1 status byte (no address phase) — planned |
| `0x0A` | JTAG | SPI↔external-JTAG passthrough (see below) — planned |

## Flat address map

| Range | Contents |
|-------|----------|
| `0x0000–0x1BFF` | **capture / EBR readout** — the frozen sample window (per channel/segment) |
| `0x1C00` | **STATUS** — `{overrun, delay_done, triggered, armed, …}` |
| `0x1C01` | **CONTROL** — `{arm, reset, mode…}` (write) |
| `0x1C02–03` | write-pointer `wp_cur` (lo/hi) |
| `0x1C04–05` | trigger pointer `wp_trig` (lo/hi) — where the event landed |
| `0x1C10` | trigger config — source, edge (rising/falling/any/burst) |
| `0x1C11–12` | trigger level + hysteresis |
| `0x1C14` | decimation factor (power-of-two) + `hres_en`, `minmax_en` |
| `0x1C18` | post-trigger delay (lo/hi) |
| `0x1C1C` | segment count / current segment |
| `0x1C1E` | aw2 (image >= 9): digital longest word, 2048 << (3 n) clocks, n 1..4 |
| `0x1C20–21` | **readback window** offset (lo/hi) — decouples transferred window from capture |
| `0x1C22–23` | readback window length (lo/hi) |
| `0x1C24` | readback subsample / skip (thin the transfer further) |
| `0x1D00` | **CH1 front-end byte** (write) → U1 74HC595; OEM REG 0x00 layout ([fpga-spi.md](fpga-spi.md) §3) |
| `0x1D01` | **CH2 front-end byte** (write) → U7 74HC595; OEM REG 0x01 layout |
| `0x1E00–01` | **I/O pad status** readback (lo/hi) |
| `0x1E10` | GPIO drive register (unknown-pin probing) |
| `0x1F00–01` | **die temperature** (lo/hi) — from an EXTERNAL I2C sensor; MachXO2 has no on-die sensor (see below) |
| `0x1F04–07` | **chip ID / USERCODE / TraceID** — via EFB WISHBONE |
| `0x1F08` | version / capability byte |
| else | `0xA5` alive marker |

## Scope control flow (Red Pitaya semantics)

```
WRITE 0x1C10  trigger config (source, edge)
WRITE 0x1C11  level + hyst
WRITE 0x1C14  decimation / hres / minmax
WRITE 0x1C18  post-trigger delay
WRITE 0x1C01  = arm
poll  0x1C00  until triggered & delay_done      (STATUS cmd, cheap)
READ  0x1C04  wp_trig                            (locate the event)
READ  0x0000+ burst-read the frozen sample window
```

The FPGA captures at full rate into a circular EBR buffer, freezes on
trigger+delay, and the host reads the frozen buffer slowly — so the slow SPI
link never bottlenecks acquisition (the "capture fast, freeze, read slow"
decoupling).

## Capabilities beyond the OEM

- **Full content readout** — any resource in one flat space (capture, registers,
  pin status) via burst READ.
- **Die temperature** (`0x1F00`) — **fed by an external I2C temperature sensor**;
  the MachXO2-1200 has **no on-die temperature sensor** (unlike ECP5's DTR). The
  register is part of the protocol regardless of source; on an ECP5-based
  successor it would read the internal sensor directly.
- **Chip ID / USERCODE / TraceID** (`0x1F04`) — read over the **EFB WISHBONE**
  window (sysCONFIG), not JTAG.
- **Pin status + GPIO drive** — read every pad's state; drive unknown pins for
  board-destination probing (the old spy-bitstream use case, folded in).
- **JTAG-over-SPI passthrough** (`CMD 0x0A`) — the FPGA bridges SPI to **four
  user GPIO wired to an EXTERNAL target's** `TCK/TMS/TDI/TDO`, letting the STM32
  program/scan another chip through the FPGA (~200 LUT). Framing follows MPSSE
  (data-shift bytes + a separate TMS/TAP-navigation command) or OpenOCD
  `remote_bitbang`. **Not** for the MachXO2's own TAP — fabric cannot master its
  own JTAG (it is only an ER1/ER2 register target); the FPGA's own
  config/readback uses the EFB sysCONFIG WISHBONE path instead.

## Design rationale (from the open-scope protocol survey)

Distilled from ScopeFun, BitScope, LiteScope, SUMP/OLS and enxor
(`fpga-scope-research.md` refs); the choices here follow the patterns that scale:

1. **Byte-addressed register file + address pointer + auto-increment** (BitScope
   `@`/`n`/`p`, LiteScope named CSRs) is the most extensible core — new features
   are new addresses, existing offsets never move. SPI-v2's flat map + burst
   auto-increment is exactly this. Preferred over a fixed opcode set (SUMP):
   SUMP buys sigrok interop but every new capability needs a new opcode both
   ends must know.
2. **Config vs status registers are explicit** — `0x1C01` CONTROL (host→device)
   vs `0x1C00` STATUS (device→host). Poll a real `done`/`triggered` bit, never
   guess from timing.
3. **Readback window is parameterized independently of capture** (`0x1C20+`
   offset/length/skip) — "what was captured" is decoupled from "what gets
   transferred," as in LiteScope/BitScope/SUMP.
4. **Drain via one addressing setup** — a single READ frame auto-increments
   through the whole window; no per-word re-addressing.
5. **Self-describing captures** (ScopeFun) — a readout may prefix the sample
   window with the config block (decimation, trigger, cal-ref) so a capture is
   parseable with zero out-of-band state. Reserved: `0x1C08–0x1C0F`.
6. **Reserved space for growth** — gaps in the map (`0x1C05–07`, `0x1C13`,
   `0x1C25–2F`, `0x1F09+`) let the register file grow without moving offsets.
7. **For a future streaming/roll mode**, prefix frames with a MAGIC sync word
   (ScopeFun `0xDDDD`) so the host can re-lock mid-stream. Not needed for the
   freeze-then-read flow, which is inherently framed by CS.

## Status

`aw2_gateware.py` implements:

- Commands: `0x02` WRITE, `0x03` READ (burst, auto-increment). Any command byte
  other than `0x02` currently behaves as READ.
- Read: `0x0000–0x0FFF` capture ring (256 deep, address wraps mod 256),
  `0x1C00` STATUS `{bit0 armed, bit1 triggered, bit2 frozen, bit6 DAC_PD pad readback (version >= 10: 1 = AWG board fitted, valid while the AWG is stopped; pad 35 is bidirectional, driven 0 only while the AWG runs, pull-down as stock, 2-FF synchronised; awto-2000#387)}`, `0x1C04` wp_trig
  (8 bit), `0x1F04` interleave-cal measured offset (low byte; placeholder for the
  chip-ID slot), else `0xA5`.
- Write: `0x1C01` (any value arms), `0x1C10` edge (0 rising, 1 falling, 2 any),
  `0x1C11` level, `0x1C12` hysteresis, `0x1C14` bits [3:0] log2 decimation (0 = 250 MSa/s;
  n keeps 1 of 2^n samples, subsampled), `0x1C18` post-trigger delay (low byte),
  `0x1D00`/`0x1D01` front-end bytes (shifted MSB-first into U1/U7, bit 7 → QH;
  bit-to-Q mapping unverified on the board). The firmware does the latching-relay
  pulse: write with the coil bit, wait, write without.
- Not yet: `0x05`, `0x0A`, `0x1C02–03`, `0x1C14` hres/minmax bits, `0x1C1C`, `0x1C20–24`,
  `0x1E00+`, `0x1F00`, `0x1F08`.

The private `spi_debug.py` exploration block (2026-07) prototyped STATUS, temp,
chip-ID, pin-status and the JTAG hooks; none of it is in `aw2_gateware` yet.

## aw2 evolution, step 1: 2-wide MINMAX decimation (awto-2000#316)

- `0x1C14` bit 4 = MINMAX (image version >= 2, read `0x1F08`). Bits [3:0] unchanged.
  - n = 0: pairs pass through, either mode.
  - SAMPLE: slice A of the first clock of each 2^(n-1)-clock window, two kept samples per pair (as before).
  - MINMAX: one pair (min, max) over both slices per 2^n-clock window; same time per pair as SAMPLE at the same n.
    Ring bytes: even address = min, odd = max; the CPU orders each pair along the waveform (`scope_acq_stream.c minmax_order`).
- Window counter is 15 bits (n up to 15); no shifter, adder or division on the data path. Rtl: `rtl/decimate.py` (model + sim self-check).
- Pair order: slice A is the earlier sample. `aw2_top.v` connects DB to the core's A input; ENCB shares the DAC clock net, so the ODDR phase stays.
  Bench `scripts/enc_phase_bench.py`: DB leads DA by 4 ns before the swap, after it t_B - t_A = +3.97 ns (sd 0.08 ns, AWG sine 10 MHz).
- `0x1F08` version byte is 2.
- Build: `run_aw2_diamond_build.py --par-cost 3` closes 125 MHz (the default cost table leaves 5 paths 0.03-0.4 ns short).
  The ODDR clock minimum-pulse-width item on `encb` (104 MHz) is in the baseline image as well.

## aw2 evolution, step 2: free fabric (awto-2000#316, image version 3)

- Removed from the aw2 image:
  - Interleave cal (`rtl/interleave_cal.py`) and its `0x1F04` measured-offset read. The even/odd offset balance is MCU-only
    (`scope_acq_stream.c il_balance_apply`: per-range cal trim of the odd ring bytes (gain, offset; `persist_cal_scope.b_gain_q15 / b_add`, awto-2000#340) plus the whole-record mean difference, decim 0; MINMAX and SAMPLE decim > 0: see below).
  - The 1024 x 8 config shadow EBR: config registers (pages `0x1C`-`0x1E`) are write-only, reads return `0xA5`.
    Firmware serves reads of them from its own copy (`fpga_frame.c`, reset to the gateware's reset values at image load); STATUS and WPTRIG stay live.
  - Debug / bench registers: `0x1F28` ring write address, `0x1D03` AFE LSB-first / invert, `0x1D04-05` AFE raw bit-bang (AfeShift keeps the ports for its own self-check).
- Kept: AWG, offset PWM, FAST, AFE shifter and its divider (`0x1D02`).
- `0x1F08` version byte is 3. Decimator has a separate pair-compare stage (one more clock of latency; wp_trig is unaffected).
- Position: the aw2 backend writes the CH1 offset PWM word from the stock UFM refs (single-channel cal), as the V07 backend (awto-2000#326).

## aw2 evolution, step 3: 2-wide digital mode (awto-2000#316, image version 4)

- `0x1C14` bit 5 = DIGITAL (set with decimation bits = 0). The ring holds run-length words instead of samples; model + sim: `rtl/scope_capture_sim.py` (`dig_check`), `rtl/aw2_gateware.py --byte-sim`.
- Bit stream: the trigger's Schmitt (1 above level + hyst, 0 below level - hyst, else unchanged; start 0), so the thresholds are `0x1C11` / `0x1C12` and the trigger edge `0x1C10`.
- Word: 16 bits = ring bytes (low, high): `[15:14]` = (b, a) bit of every clock in the run, then by image:
  - image < 9: `[13:0]` = clocks - 1 (a clock = 2 samples, a first, 4 ns each); a run closes when the symbol changes, after 16384 clocks, or at a trigger-edge clock.
  - image >= 9: `[13:11]` = e, `[10:0]` = m, run = (m + 1) << (3 e) clocks. Runs up to 2048 clocks are exact; a longer run counts coarse units of 8^e clocks from a shared prescaler, so it is short or long by about one unit (<= 1 / 128 of the run). The run closes at the symbol change, at a trigger-edge clock, or when m = 2047 at e = `0x1C1E` (1..4, default 1 = 16384 clocks); 4 = 8.4 M clocks (67 ms). The MCU picks the cap by timebase (`dig_cap` in `scope_acq_plan.c`) so a screen's flat stretches stay near 256 words.
  - Why not a longer word: the 16 bits are all used (symbol 2 + count 14) and the decoder walks words backwards from the trigger word, so words stay fixed size; the exponent form costs +24 LUT4 (1086 -> 1110 of 1280).
  - Decoder: `code/lib/src/dsp/dig_decode.c` (host test `test_dig_decode.c`); shell `fpga capture ... dig`, `fpga dig on|off` (scope backend).
  - Both channels on (image >= 8, `0x1C14` bits 5 + 6): one sample per clock (8 ns); symbol bit 1 = CH1 (ring slice b), bit 0 = CH2; `0x1C14` bit 7 selects the trigger channel. Scope backend: `aw2_capture_dual_dig`, `a2k_dig_stream_init_dual`; trigger word centred, `:TRIG:EDG:SOUR` picks the channel (awto-2000#380).
- Trigger: the word opened by the trigger clock is named by `0x1C04` (even byte index = word start); it is written when its run ends. `0x1C18` post counts ring bytes, 2 per word, even.
  Fill hold-off counts words: a flat signal fills the 128-word ring in 128 x (cap word time) at most.
- Not carried over from `rtl/capture/dig_enc.py`: LIT windows and the 16-bit-count RUN word (18 bits); the one 16-bit word format needs no window logic at 2 samples per clock.
  Compression is below the 18-bit RUN/LIT scheme (a transition inside a run costs two words, 4 B).

### Digital mode follow-ups (awto-2000#316)

- 18-bit RUN/LIT (`capture/dig_enc.py` v2) at 2 samples/clock was not ported: the 1-wide encoder alone is 71 LUT4 + 16 CCU2D + 78 FF in yosys (own comparators, 18-bit output and trigger-offset registers included),
  a 2-wide port plus the 18-bit packing into the 16-bit ring needs several times the 66 free slices of image version 4; the 16-bit run words stay.
- Frames at decim >= 1 render one (min, max) pair per window of 2 << decim samples (`a2k_dig_render_mm`), ordered along the waveform like MINMAX frames.
- MCU trim for MINMAX frames (decim >= 2): each min byte becomes max(byte, B-trimmed byte), each max byte min(byte, B-trimmed byte), so the extreme of whichever ADC reads further out is replaced by the other ADC's equivalent (the envelope no longer widens by |A - B|); SAMPLE frames repeat slice A, the reference.
  Shell `fpga il on|off` switches the MCU correction for A/B benches.

## aw2 evolution, step 4: 6144-byte ring (awto-2000#316, image version 5)

- Ring = every EBR the AWG does not need: 7 EBR on the LCMXO2-1200HC, the AWG table is 1 (512 x 12 `pmi_ram_dp`, MCU-written at 0x2000, version 7), the capture ring takes 6.
  The 4 byte-lane memories of step 1-4 were 256 B total (64 deep each, 1/16 used).
- Layout `ScopeCapture(split_mem=True, depth=6144)`: ring address = sample index, linear, no holes.
  - Words of 4 samples (2 pairs) are written once per 62.5 MHz bus clock as before. Words 0..1023 (ring bytes 0..4095): 4 byte-lane EBRs, 1024 x 8.
  - Words 1024..1535 (ring bytes 4096..6143): 2 EBRs of 512 x 16, one pair each (even pair -> memb0, odd pair -> memb1).
  - Rejected: 6 lanes (sample index mod 6 needs a divide in the read path); lanes of 1536 (1.5 EBR each, 8 EBR).
  - Pair memories are written whole (no byte enables: LSE turned the byte-enable form into ~16 K registers in the first build). A lone last sample of a record that ends on an `a` slot therefore also overwrites the oldest ring byte when that byte lies in the upper 2 KB; byte 0 (oldest) is unreliable, the firmware frame window never includes it.
- Ring reads: `0x0000-0x17FF` (bursts wrap inside their 256-byte page); registers start at `0x1C00`.
- Additive registers: `0x1C05` = `wp_trig` [12:8] read, `0x1C19` = post delay [12:8] write (post is now 13 bit); `0x1F08` version = 5. Images before version 5 have a 256-byte ring and 8-bit `wp_trig` / post.
- Write pointer wraps at depth / 2 pairs (flag `wlast`); the fill hold-off counts down `(depth - 2) / 2` pairs and is satisfied when `2 x pairs left <= post` (`post >= depth - 2`: at once); digital mode counts words as before.
  Every value of `post_delay` is registered once in the sync domain before logic uses it.
- Checks: `rtl/aw2_gateware.py --ring-sim` (full ring, 7 captures of both trigger lanes and odd / even post, every byte compared; digital mode over the whole ring), `--byte-sim`, `rtl/scope_capture.py`.
- Diamond 3.14, `--par-cost 1` (measured 2026-12-18, LCMXO2-1200HC): LUT4 1107 / 1280 (incl. ripple), FF 1015, slices 611 / 640, EBR 7 / 7, clkos 125 MHz met except the ENCB ODDR min pulse item, clkos2 70 MHz.
  - `--par-cost 3`, `7`: 2 setup errors on the existing trigger path (`ah` -> `fire`, 0.25 ns); `5`: 9 errors. Step 3 image (cost 3): 1034 LUT4, 574 slices, EBR 5 / 7.
  - Cost of the deeper ring: +73 LUT4, +37 slices (13-bit post / pointers, bank mux, wrap logic), EBR +2.
- Firmware (`scope_acq.c`): reads are page-bounded chunks (`fpga_ring_stream`, <= 256 B in one static buffer), never the whole ring in RAM.
  - Frame stays 256 bytes. Fast steps (old 256-byte decimation below `SCOPE_ACQ_MINMAX_DECIM`) are unchanged: one ring byte per frame byte, window of 256 around the trigger.
  - Otherwise the lowest decimation whose ring covers the 12 divisions; k = ceil(ring bytes per screen / 256) ring bytes per frame byte, each pair of frame bytes = (min, max) of 2k ring bytes (`a2k_reduce_*`); trigger sample at frame byte 128 (pair 64 starts on it); frame byte time = ring sample period x k.
  - Digital: pass 1 reads word chunks backwards from the trigger word until the left screen edge is covered, pass 2 streams forward into `a2k_dig_stream_*` (same output as `a2k_dig_render` / `_mm`, host test). The ring fills with words, so a slow square takes `3072 words` of edges to fill (1.5 s at 1 kHz) before the first frame.
  - Even/odd offset balance: decimation 0 with k > 1 corrects odd ring bytes with the last balance of the range (record statistics updated per chunk); k = 1 as before.
- Whole-ring read at 24 MHz SCK (`fpga ring`, 24 pages of 256 B, 20 passes, 2026-12-18): 6.9 ms per pass (288 us per page; wire time of 6144 B alone is 2.05 ms).
- Bench: `fpga/hantek/scripts/ring_bench.py` (V07 vs aw2 frames, trigger position, digital mode).

## aw2 evolution, step 5: timing margin, pre-trigger fill register, oldest byte (awto-2000#327, image version 6)

- Version 6 = additive register `0x1C1A` (2 bytes LE): ring bytes written before a trigger counts, **including post** (`fill = pre + post`).
  - [12:0] value, bit 15 = enable; disabled (reset default) = whole ring, as version 5. Written before arm like the other config registers.
  - Hold-off counter starts at `fill >> 1` pairs instead of `(depth - 2) / 2`; the compare against post is unchanged, so `fill = depth - 2` equals the old behaviour.
  - Guarantee: at least `fill - post + 2` ring bytes precede the trigger sample (>= pre + 2 for `fill = pre + post`). Older ring bytes are the previous capture's.
  - Raw and digital share the counter (digital counts words as 2 bytes each). Firmware (`scope_acq.c`, `fpga_write_pre`): raw `pre = 128 k` ring bytes (the frame reads 128 frame bytes back); digital `pre = 2 x SCOPE_ACQ_DIG_PRE_WORDS`, the backward pass stops at the last valid word.
  - Sim: `--ring-sim` captures with an early edge inside the fill (must not trigger) and checks every byte from `depth - post - 2 - pre` on; digital with pre 64.
- Oldest byte (ring byte 0): root cause = the pair memories are written whole; a record that ends on a lone `a` sample left the `b` half of the word to the staging register (stale, 4 samples old), which overwrote the oldest ring byte. `--ring-sim` with the old RTL: byte 0 wrong for oldest in the upper 2 KB (2 of 7 cases).
  Fix: the lone word is read back (read port steered to the write address for the merge and the write) and its `b` lane is written from the read data. Byte 0 is now compared in `--ring-sim`, digital includes the oldest word.
  The merge runs after `frozen` rises (about 6 bus clocks); the CPU's first ring read follows a status read and a header, far later.
- Fire path: Schmitt state (`sch` loop) and the edge / `force` / digital-run logic are separate stages (`LATENCY` 4, one more data stage); `arm` is delayed one clock so wp_trig for a given input is unchanged (`scope_capture.py` and `--ring-sim` compare absolute wp_trig).
  Other cuts for the same closure: end-of-post compare on 4 bits plus a registered `left < 16` flag, fill counter with its own enable flop (one pair late, only more conservative), AFE step pulse registered, DDS accumulator as 2 x 16 bit with a registered carry (high half one clock late),
  data registers reset-less (reset fan-out was in the enable path of the staging registers), sine table as `pmi_rom` with the EBR output register (`rom_pmi`, Diamond build only; the Amaranth sims keep the behavioural table, iverilog `sim/tb.v` runs the PMI instance against a model and checks the sine span).
  The 5.2 ns EBR clock-to-out without the output register left 0.1-0.6 ns violations on the sine table in 2 of 3 cost tables.
- Version 10 (STATUS bit 6, measured 2026-12-23, Diamond 3.14): LUT4 1113 / 1280, FF 1051, slices 618 / 640, EBR 7 / 7. Setup errors per `--par-cost`: 2 and 6 none, 3 / 5 / 9 four, 7 seven, 8 sixteen, 1 eighteen, 4 thirty-four (the `core/cap` CE path, 0.003-0.32 ns); the ENCB min-pulse item is present in all. Image written with cost 2.
- Diamond 3.14, LCMXO2-1200HC (measured 2026-12-21): `--par-cost 1` to `9` all meet clkos 125 MHz except the ENCB ODDR min-pulse item; LUT4 1086 / 1280, FF 1026, slices 612 / 640 (95.6 %), EBR 7 / 7, clkos2 64-73 MHz.
  - Step 4 image: only cost 1 met 125 MHz (611 slices). Build recipe: any cost table; `diamond_summary.py` on each out dir.
  - Closure took the cuts above in turn: with the fire-path split alone, cost 1 met and 3 / 5 / 7 failed on the sine table, AFE step, DDS and decimator paths (0.1-0.6 ns each, different per cost table).
- Bench (2026-12-21, `scripts/prefill_bench.py`, AWG square on CH1, versions 5 and 6 on the same unit):
  - Raw trigger position at 1 ms/div, 100 us/div and 10 ms/div: rising edge at frame byte 128 in the frames where the edge is a clean pair; the same +10 byte alternation as version 5 (crude edge finder, not a regression).
  - Digital first frame after `fpga dig on`: 1 kHz 0.24 s (version 5: 0.47 s), 100 Hz 0.23 s (0.47 s), 10 kHz 0.24 s (0.23 s). The frame fetch itself takes 0.23 s, so the floor is 0.23 s.
    A flat stretch is cut into 16384-clock words (131 us), so the version 5 fill of 3072 words took at most 0.4 s, not the 1.5 s estimated from edges only.
  - Known digital columns at 1 ms/div: 192 / 256 in both versions (32 post words reach 4 periods right of the trigger at 1 kHz); not changed by the fill register.
- `0x1F08` version = 6.

## aw2 v8: dual-channel capture (awto-2000#338)
- `0x1F08` version byte is 8. `0x1C14` bit 6 = DUAL, bit 7 = dual trigger channel (0 = ADC half a, 1 = half b). Both set with FAST_CH1 / FAST_CH2 low (each ADC half carries its own channel).
- Ring layout: bytes alternate half a / half b (one pair per clock); each channel owns one ring byte parity, `depth / 2` bytes. No extra EBR: the existing ring is split by parity.
- SAMPLE: one pair per `2^(n+1)` x 4 ns (125 MSa/s per channel at n = 0). MINMAX: (min, min) then (max, max) pair entries; the window starts on a multiple of 4 ring bytes.
- Each channel has its own Schmitt state; the trigger edge comes from the selected channel only. `wp_trig` is in ring bytes as in single mode.
- Parity to channel: CH1 = odd, CH2 = even (`AW2_DUAL_CH1_PAR` = 1, `fpga par 1|2|d` route test on r8, awto-2000#338). Single CH2 routes CH2 to both halves (FAST_CH2).
- Calibration: dual CH1 sits on ADC B, so its bytes take the CH1 B-onto-A trim; CH2 sits on ADC A, the reference of the single-channel cal. No separate dual cal table (dual VDC within 2.8 codes of the DMM after cal, awto-2000#338).
- CH2 offset pin (pad 2) is high-Z until a word is written: `pos_sync` writes the range's nominal word when there is no cal.
- Digital + dual: gateware models it (`rtl/scope_capture.py dig_dual_check`); firmware does not use it yet (digital is single-channel only).
- Resources, Diamond r8: 1076 LUT4, 611 / 640 slices, 7 / 7 EBR; clkos setup +0.256 ns; one ODDR TRACE min-pulse-width error, as r7.
