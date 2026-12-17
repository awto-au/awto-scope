# FPGA redesign plan — 2D82AUTO scope gateware

A clean-room reimplementation of the scope FPGA gateware, replacing the OEM's
dumb-ring-buffer design with an on-chip capture/trigger/decimate/AWG engine.
This plan turns the exploration in `fpga/explore/` + the research in
`fpga-scope-research.md` into an ordered build toward real hardware.

## Fixed constraints (decided)

- **Part is fixed and un-changeable** — it is soldered on the scope. It is a
  **genuine Lattice LCMXO2-1200HC** (IDCODE 0x012BA043; prjtrellis and
  nextpnr-machxo2 target it natively). Fixed resources: **1280 LUT4, 7×9-kbit EBR**.
  (The *overclockable Geehy part on this board is the MCU* — a Geehy APM32F103VET6,
  an STM32F103 clone — **not** the FPGA.)
- **Goal: ONE bitstream with every feature** (not personalities). The budget
  says it's feasible but tight — see below. **Personalities are the fallback**,
  used only for the one genuine contention (deep-capture depth vs arbitrary-AWG
  table, both want EBR). SRAM-load swap (~19 ms, reverts on power-cycle) is there
  if needed.
- **Overclock headroom is a design lever.** The OEM already runs this Lattice part
  well past its datasheet nominal — the AD9288 at 250 MSPS (vs 40 MSPS rated) on a
  250 MHz CLKOP fabric clock — so real Fmax headroom above nominal MachXO2 spec is
  demonstrated on this board. Characterize real Fmax on the unit (Phase 1); the
  extra fabric speed buys **faster SPI oversampling → higher readout rate**,
  **higher capture sample rate**, and **deeper DSP pipelines**. Treat any clock
  above nominal as measured-and-validated, never assumed.
- **Toolchain: open-source** — Amaranth HDL → yosys → nextpnr-machxo2 →
  prjtrellis → `.bin`. This is what `explore/` already emits and sims. Diamond
  only if a hardened EFB block (die-temp path is external anyway; USERCODE/config
  WISHBONE) truly needs vendor instantiation.
- **Host link: SPI-v2** (`fpga-spi-v2.md`) — STM32F103 SPI1, ~18 MHz reliable /
  up to 36 MHz pushed (~2.25–4.5 MB/s). Capture-fast-freeze-read-slow.
- **All work lives in awto-2000** (`fpga/`), pluribus is only the sim harness.

## Can every feature fit in ONE bitstream?

Planning budget (2026-07): yosys synthesis of the explore/ blocks + estimates for
the rest, vs a MachXO2-1200:

| | LUT4 | EBR |
|---|---|---|
| ProcAWG + LineCompressor + ReactiveAWG + SPI-v2 (synth) | 772 | 0 |
| capture + trigger + averager + min/max + cal + segments + arb-AWG (est) | ~430 | 7 |
| **Total** | **~1234 / 1280 (96%)** | **7 / 7** |

Measured, placed (`fpga/hantek/scripts/fit_report.py --all-seeds`, 2026-12-13, awto-2000 #227):
`aw2_gateware` = SCK-clocked SPI-v2 slave + 2-wide front end (one AD9288 A/B pair per
125 MHz clock = 250 MSa/s) + interleave-cal + power-of-two decimator + 128×16 capture ring
+ 2-sample Schmitt trigger + 2 AFE 74HC595 drivers, on LCMXO2-1200HC-4TG100C, I/O
unconstrained, yosys 0.70, nextpnr 0.11.1, constraint 125 MHz:

| TRELLIS_COMB | TRELLIS_FF | DP8KC (EBR) | Fmax fabric clk (4 seeds) | Fmax SCK |
|---|---|---|---|---|
| 751 / 1280 (59 %) | 556 / 1280 (43 %) | 1 / 7 | 126.0–130.6 MHz | 45.1–51.4 MHz |

- Ring is in EBR only with a synchronous read port (an async port put it in
  distributed RAM: 128 of 160 RAM LUTs). 16-bit words with byte write enables; reads
  stay per sample (byte), so the SPI-v2 ring map is unchanged.
- Trigger: both samples compared per clock (nibble compares, then combine), Schmitt
  state threaded a → b, first crossing wins. Ring data is delayed to match, so
  `wp_trig` is the first sample past the level.
- Paths that had to be cut for 125 MHz: 8-bit threshold compares (LUT tree + routing),
  clamp of corrected B (sign/bit-8 select instead of compares), decimator and
  interleave-cal window-end compares (registered flags), post-trigger countdown
  (precomputed pair count + registered last flag).
- Remaining worst path: capture FSM next-state (3 LUTs); margin is 1–4 %.
- SCK path: rising-edge state → falling-edge MISO load (half period). Register
  reads are muxed at the rising edge; the falling edge sees EBR clock-to-out
  (5.2 ns) + a 2:1 mux. F103 SPI1 maxes at 36 MHz (PCLK2/2).
- nextpnr-machxo2 0.11.1 fails dedicated clock routing on some placements (seed 5 here);
  `fit_report.py` retries seeds and logs the one used.

**Everything fits in one bitstream — EBR is not actually a constraint.** The key
realisation: for the all-in-one goal, **capture depth is irrelevant** — the ring
is the *elastic residual*, not a fixed budget line. Allocate the fixed EBR
consumers first (cal LUT ~1, arbitrary-AWG table ~1, compression token buffer),
and the capture ring simply takes **whatever EBR is left**. On-chip
line-compression makes even a 1–2 block ring deep in *effective* terms (435× on
flat, ~30× typical), so a small ring costs nothing in practice. There is no
deep-capture-vs-AWG contention — you just don't max the ring.

So the only real budget line is **LUT4 logic ≈ 1234 / 1280 (96%)**, which is
tight for place-and-route + timing (want ~15–20% slack) but **trims easily**:
share the SPI-v2 core, fold the AWG modes behind one mux, drop unused trigger
types, reuse the accumulator between averager and compressor. Target ~85%.

- **Personalities become unnecessary** for the cram goal — everything co-fits.
  Keep a "pure-scope, whole-7-EBR capture" personality only as an *optional*
  extra-depth mode for someone who wants it, not as a requirement.
- **Resources are fixed** at 1280 LUT4 / 7 EBR (genuine LCMXO2-1200) — budget
  against these exactly; there is no clone-bonus upside to hope for.
- **Overclock does NOT change area** — higher Fmax buys speed (SPI/capture/DSP
  depth), not LUT4/EBR. Orthogonal to the cram question.

## Overclocking opportunities

The FPGA is a genuine Lattice LCMXO2-1200HC, but the OEM already clocks it past
its datasheet nominal (AD9288 at 250 MSPS vs 40 MSPS rated; 250 MHz CLKOP fabric
clock), so real Fmax headroom above the nominal MachXO2 spec is demonstrated on
this board. **Overclock buys speed, not area** (no extra LUT4/EBR) — so it does
NOT help the cram budget, but it *does* buy:

1. **Faster SPI readout** — a soft SPI slave needs fabric ≥ ~4× SCK; more Fmax
   → higher sustainable SCK → the frozen-buffer readout drains faster.
2. **Higher capture sample rate** — if the PLL/ADC path can push, deeper live
   record per unit time.
3. **Deeper DSP pipelines / more clocks per sample** — averaging, min/max,
   compression, and the self-cal loops get more cycles per sample, so heavier
   on-chip processing fits the sample budget.
4. **Faster background self-cal** — more measurement windows/sec → the
   interleave/noise/BIST checks converge and refresh quicker.

**Characterize on the real unit** (a Phase-1 task): ramp the PLL, find the
ceiling with margin, validate across temperature. Never assume above-nominal
clocks — treat every overclocked rail as measured-and-validated.

## Verification strategy (every phase)

1. **Self-checking Amaranth sim** — each block asserts its own behaviour (the
   `explore/` pattern), run in CI-style before synthesis.
2. **pluribus harness** — `scripts/sim_replacement.py` for iverilog runs;
   co-sim against **CAND-A** (`replacement/aw2_scope.v`) as the datapath oracle
   where they overlap.
3. **Synthesis gate** — yosys `synth_lattice -family xo2 ; stat` for LUT4/EBR/FF
   budget after each block; fail if over budget.
4. **Hardware bring-up via SRAM load** — every milestone is loadable on the real
   unit non-destructively (reverts on power-cycle), so each phase is validated on
   silicon, not just in sim.

---

## Phase 0 — Foundations  ✅ (done this session)

Research (Red Pitaya / ThunderScope / debug-SPI / JTAG / open-scope protocols),
the hardware pin map, SPI-v2 spec, CAND-A + sim harness, and self-checked
prototypes for every major block (`explore/`): cal LUT, line compressor,
procedural + reactive AWG, min/max display path, personalities model, SPI-v2
debug interface. These are the proofs-of-concept each phase below hardens.

## Phase 1 — MVP capture scope  ⟵ FIRST BUILD

The minimal real, triggered, readable scope — the spine everything bolts onto.

- **ADC front-end** — latch the parallel AD9288 bytes (ch A/B), DDR-merge the
  interleaved phases on ENCA/ENCB → one sample stream per channel. (Simpler than
  ThunderScope's LVDS deserialization — parallel CMOS.)
- **Circular capture buffer** — one EBR ring per channel; continuous write;
  latch `wp_trig` at trigger; keep filling `post_delay` samples; freeze.
  Pre-trigger is free (already in the ring). (Red Pitaya scheme.)
- **Trigger engine** — Schmitt comparator + programmable level/hysteresis, edge
  select rising/falling/any; latency-aligned to the pipeline; 3-FF sync +
  debounce on any external trigger.
- **SPI-v2 control + readout** — the `spi_debug.py` core + the scope registers
  (`0x1C10+`): arm → poll status → read `wp_trig` → burst-read the window.
- **Deliverable:** a real, triggered trace captured and read over SPI on the
  actual unit. **Characterize part Fmax here** (ramp the PLL, find the overclock
  ceiling) — it sets the budget for later phases.
- **Verify:** self-sim + co-sim vs CAND-A capture path + SRAM-load on hardware.

## Phase 2 — On-chip DSP (the value the OEM never shipped)

- **Power-of-2 accumulate-and-dump averager** — adder + shift, no multiplier
  (Red Pitaya `rp_decim`). Anti-alias filter + **high-res mode** (left-shift
  before summing keeps gained bits → 8-bit AD9288 → ~12 ENOB at 256×).
- **Min/max envelope decimation** — per display column keep min AND max so
  glitches survive (our upgrade over RP's aliasing drop-decimator;
  `explore/display_path.py`).
- **Per-range cal LUT** — offset+gain correction (interleave mismatch) applied
  *before* any compression (`explore/wave_compress.py` `CalLut`). Loaded by the
  STM32 per range over SPI-v2.
- **Verify:** ENOB measurement in sim; min/max catches an injected glitch; cal
  restores compressibility.

## Phase 3 — Deep + advanced capture

- **Line/level compression** — the streaming swinging-door/RLE compressor
  (`explore/wave_compress_amaranth.py` `LineCompressor`) for deep effective
  memory (DC 435×, ramp 60×). Add CYCLE/BUCKET tokens to lift PWM/sine.
- **Segmented memory** — divide the ring into N segments, per-segment trigger
  re-arm + 64-bit timestamp (ThunderScope eventEngine idea) — capture many rapid
  events with zero dead-time.
- **Personalities (fallback only)** — the budget shows everything crams into one
  bitstream EXCEPT deep-capture-depth + arbitrary-AWG-table contend for the last
  EBR. If we can't resolve that in one bitstream (ring-shrink + compression, or
  procedural-AWG-default), ship those two as a bitstream-swap pair
  (`explore/personalities.py`): deep-scope vs AWG-arbitrary. Everything else
  (trigger, DSP, compression, procedural/reactive AWG, SPI-v2) stays in the base.

## Phase 4 — AWG

- **Procedural generators** — square/PWM/triangle/sine from a description
  (`explore/awg_procedural.py`: 282 LUT4, 0 EBR, 0.3% sine). Frees R6C20.
- **Reactive AWG** — trigger off a live channel → delay → response; mirror; math
  (`explore/reactive_awg.py`).
- **Arbitrary + streaming** — SPI-loaded table for arbitrary waveforms; RLL token
  stream for sparse/patterned (the LineCompressor run in reverse).

## Phase 5 — Debug / interface completion

- **Full SPI-v2** — die temp (external I2C sensor; MachXO2 has no on-die sensor),
  chip ID via EFB WISHBONE, pin status, GPIO drive (folds in the old spy-bitstream
  probing). Register map + behaviour: [fpga-spi-v2.md](fpga-spi-v2.md).
- **JTAG-over-SPI bridge** — SPI → 4 GPIO to an *external* target's TAP
  (~200 LUT, MPSSE/remote_bitbang framing). Not the FPGA's own TAP. Spec:
  [fpga-spi-v2.md](fpga-spi-v2.md) §"Capabilities beyond the OEM"; rationale:
  [fpga-scope-research.md](fpga-scope-research.md) §3.

---

## Dependency map

```
Phase 1 (capture+trigger+SPI-v2)  ── foundation for everything
   ├─ Phase 2 (avg / min-max / cal)      needs the capture engine
   │     └─ Phase 3 (compression / segments / personalities)
   ├─ Phase 4 (AWG)   mostly independent — can run in parallel
   └─ Phase 5 (debug/JTAG)   builds on the SPI-v2 core (already prototyped)
```

## Risk register

| Risk | Mitigation |
|------|-----------|
| **-1200 too small** once trigger+buffer+DSP+compress land | Personalities (ship features per-bitstream); measure LUT/EBR per block at each synth gate; drop optional blocks per mode. |
| **Overclock instability** | Characterize Fmax on the real unit with margin; validate at temperature; never assume above-nominal clocks. |
| **EFB in the open-source flow** | Die-temp is external (no EFB needed); USERCODE/config via WISHBONE may need Diamond for the EFB macro — isolate to Phase 5, keep the fabric open-source. |
| **Open-source toolchain fidelity on hardware** | The part is genuine Lattice LCMXO2-1200 (yosys/nextpnr-machxo2/prjtrellis target it natively; bitstream decodes cleanly) — low risk, but validate each bitstream on hardware via SRAM load before trusting. |
| **SPI readout bandwidth (~4.5 MB/s)** | Capture-freeze-read + on-chip decimation/compression; never stream full-rate. |

## Immediate next step

Assemble Phase 1: the capture top (AD9288 front-end + circular buffer + trigger
+ SPI-v2 control/readout) as one synthesizable Amaranth design, self-checked and
co-sim'd against CAND-A, then synth-gated for LUT/EBR budget — ready for the
first SRAM-load bring-up on the unit.

## Clock plan, interleave balance, front-end control (awto-2000#324)

Blocks: `fpga/hantek/rtl/capture/{clkplan,ilv_bal,afe_ctl}.py`. Counts: `fpga/hantek/scripts/capture_synth.py [--fmax]`
(yosys 0.70, nextpnr 0.11.1, LCMXO2-1200HC-4TG100C, 2026-12-17, block alone, I/O wrapped in a shift register + XOR tree, 125 MHz target).

### Clock plan
- Crystal 25 MHz on pad 1 (inferred from the V07 bitstream PLL decode, unmeasured: awto-2000#315). Absolute time and rate accuracy follow it.
- PLL limits (DS-02056 Table 3.29, Fig 2.7): fIN/fPFD 7-400 MHz, fVCO 200-800, fOUT 1.5625-400, CLKI/CLKFB divider 1-40, output dividers 1-128, tLOCK 15 ms (17.5 ms second column). LVTTL33 I/O toggle max 150 MHz (Table 3.26).
- Plan = OEM, known to lock: CLKI 1, CLKFB 10, CLKOP 2 -> VCO 500 MHz. CLKOP 250 and CLKOS3 250 (AWG), CLKOS 125 = `cap`, CLKOS2 62.5 (spare).
- `cap` (CLKOS): ENCA/ENCB ODDR SCLK and the capture fabric. ENCA D0/D1 = 0,1; ENCB = 1,0 (antiphase, as the OEM lift). Both pads: LVTTL33, drive 24, fast slew (aw2-pins.tsv).
- ENC stays fixed at 125 MHz; rates come from decimation (`decim.py`), so ADC clock phase never changes with timebase. Not reproduced: stock arm 4/9/0x31 (100 / 50 / 10 MS/s) ENC divides.
- Ladder (N = decimation, per ADC half; single-channel interleave is 2x): N 1, 2, 5, 10, 20, 50, 100 ... gives 125, 62.5, 25, 12.5, 6.25, 2.5, 1.25 MS/s ...; interleaved 250, 125, 50, 25, 12.5, 5, 2.5. Every step is a finite decimal.
- Fallback if `cap` does not close at 125 MHz: CLKOS_DIV 5 = ENC 100 MHz (200 MS/s interleaved, 100 per channel); `PLAN_100` in clkplan.py.
- Ceiling: PLL and I/O allow ENC 150 MHz (VCO 300 / 600 configs exist, `search()`), fabric does not (below).
- Fabric Fmax at 125 MHz is the limit. Blocks alone (seed 1-2): ilv_bal 133 MHz, ilv_bal + pair outputs 110, afe_ctl 107, decim 57, dig_enc 62. decim and dig_enc need pipelining (or `cap` 62.5 MHz with 2 samples/clock) before a 125 MHz plan holds.
- Capture-edge phase: ADC data delay vs ENC is unmeasured. PLL dynamic phase pins (`phase_sel`, `phase_dir`, `phase_pulse`) are wired so a bench scan can step the capture phase; DPHASE_SOURCE = ENABLED. PHASESEL encoding and step size are from TN-02157, which is not in /vendors: verify before use.
- Lock: `LockMon` on the crystal clock; timeout = 1.25 x 17.5 ms = 546875 clocks at 25 MHz, `lost` is sticky. `cap` reset is held until LOCK (2-FF release).

### SPI clock-domain crossing
- `sck` runs only while CS is low and is asynchronous to `cap`.
- sck -> cap config (`CfgXfer`): value held in the SCK domain, a toggle crosses through 2 FF, `cap` copies the held value. Needs writes >= 4 `cap` clocks apart; SPI framing gives >= 8 SCK clocks (166 ns at 48 MHz). Simulated with 48 / 125 MHz clocks, patterns that expose torn words.
- cap -> sck values: single bits through a 2-FF synchroniser; the SCK domain advances them during the command bytes, so read them in the data phase. Multi-bit (skew, pointers, counters): `SnapXfer`, request in one transaction, read in a later one; the snapshot only changes on a request. No ack toggle crosses back, since SCK may be idle.
- Early MISO launch for 48 MHz (awto-2000#322) lives in the `sck` domain; not part of these blocks.

### Interleave merge and balance (`ilv_bal.py`)
- One pair per `cap` clock, A (even) first. `ilv` = 0: A and B pass as two channels.
- skew = mean(B_g - A) per window of 2^6/8/10/12 pairs, Q.2; B -= round(skew), clamped to 0-255. Open loop; first window after `restart` loads directly, then IIR (`mu` 0-3). Rounding residual <= 0.5 LSB.
- Per-capture policy (Dan 2026-12-17): `track` is high while armed and drops at the trigger, so the correction is fixed over the record; `restart` at arm keeps the previous skew until the first window finishes (new window 64 pairs = 0.5 us at W 6). `one_shot` measures one window per arm. `off_set` preloads (UFM delta, manual mode).
- Mean(B-A) of a signal with slope includes the half-sample time skew; the estimate is exact only over whole periods or flat signals. Same limit as stock `fw_cali_ch_balance_check`.
- Gain hook, default off: B +/-= (B - 128) >> (g_s + 4), steps 6.2 / 3.1 / 1.6 / 0.8 %. Estimate from a raw capture (`ilv` = 0) on the CPU, or `pp_a` / `pp_b` (option). Final form waits for the #318 characterisation (offset vs gain, per range, vs temperature).
- Apply delay: new skew reaches the data 7 pairs after a window's last pair (model `APPLY_DELAY`). Latency 5 clocks (6 with pair outputs).
- Options: `with_pp` (+65 LUT4, +24 CCU2), `with_pair` pair sum / min / max for a 1-sample-per-clock decimator.
- Counts, 1 instance: 170 LUT4, 205 FF, 57 CCU2 (about 284 LUT4 equivalents, CCU2 = 2).
- Open: decim.py takes one sample per clock; a 250 MS/s single channel needs a 2-wide decimator or the pair outputs.

### Front-end control (`afe_ctl.py`)
- U7 = CH1 (DS 8, SRCLK 10, RCLK 9), U1 = CH2 (DS 62, SRCLK 64, RCLK 63) per aw2-pins.tsv (bench #275). DS and SRCLK are shared, RCLK per chip. A frame shifts both registers, only the chip whose RCLK rises takes it. RCLK idles high, low during the shift.
- Write with a coil bit (0 or 3): frame(value), wait `pulse`, frame(value & ~0x09), wait `settle`. Write without: one frame. CPU polls `busy`.
- One job at a time: the two coils never conduct together. Latest write to a queued channel wins.
- `pulse` = `settle` = 48 ticks of 2^17 clocks (1.05 ms at 125 MHz) = 50.3 ms: stock's 50 ms (`FPGA_AFE_PULSE_MS`). The relay part is unidentified and the shortest working pulse is unbenched (#225), so no datasheet value exists to take 10 % from.
- SRCLK 3.9 MHz (16 clocks per half): 74HC595 fmax is 6 MHz at VCC 2 V (NXP) and VCC is untraced; a byte costs 2 us against 50 ms waits.
- Counts: 130 LUT4, 61 FF, 18 CCU2.

### Overlap with existing rtl (aw2)
- `interleave_cal.py`: same mean(B-A) estimator, continuous LMS, fixed 64-pair window, whole-LSB steps, gain only as ppA-ppB readout. `ilv_bal.py` adds Q.2 resolution, track/hold/one-shot per capture, preload, gain trim; use it as the replacement in the new design, keep `interleave_cal.py` for aw2.
- `afe_shift.py`: one 595 shifter, firmware times the coil pulse. `afe_ctl.py` has the same pads and protocol for both chips plus the pulse sequencer; `AfeShift` stays in aw2.
- PLL: `diamond/aw2/aw2_top.v` holds the same EHXPLLJ settings; `ClockPlan` replaces it in an Amaranth top.
