# CS7721CN-1 DMM chip — interface reference

Chip: CS7721CN-1 (Chipsea / Wuxi China Resources Semico).
Compatible with FS9721_LP3 (Fortune Semiconductor) — same pinout, same protocol.
Datasheets: CS7721 2-page EN | FS9721_LP3 full 32-page EN

---

## Overview

- Σ-Δ ADC with embedded 8-bit MCU, 4000-count, 3¾ digit
- Own 4MHz crystal oscillator (XIN/XOUT pins 61/62) — not clocked by STM32
- Supply: 2.4–3.6V (VDD). Internal charge pump generates VGG (~2×VDD) and VDDA (~3.9V)
- Serial output only (one-way RS232 from chip to STM32)
- Function/range controlled by parallel GPIO inputs (MEA1–4, SELECT, RANGE etc.)
- MEA1–4 etc. driven via **shift register** (not direct GPIO)

---

## STM32 ↔ CS7721 connections

### Serial output — CS7721 → STM32 (one-way)

| CS7721 pin | Signal | STM32 | Confirmed |
|---|---|---|---|
| 64 TXD | RS232 serial data out | PA3 (USART2 RX, 2400 baud) — see `fw_dmm_usart_init` in named.c | [V] |
| 84 ENTX | RS232 output enable (active low) | ? — likely GND-strapped | [?] |

### Control inputs — STM32 → 74HC595 → CS7721

Full code-traced spec: awto-au/awto-2000#240. Driver: `code/a2k_board/src/dmm.c`.

| STM32 pin | Role |
|---|---|
| PE0 | DMM_SR_DATA: 595 serial data, MSB first |
| PC4 | 595 clock, idles high, data on rising edge |
| PE6 | DMM_U9_RCLK: SR1 latch (high pulse) |
| PB0 | DMM_U600_RCLK: SR2 latch (high pulse), selects DCV/ACV/OHM/CAP via MEA lines |
| PB15 | TIM1 CH3N ~110.6 kHz, 54 % high, started at first DMM entry (code-proven). "Powers the isolated DMM side" is a guess, not benched ([gpio-pinout.md](gpio-pinout.md)) |

- Pace: 100 µs per clock phase, 200 µs latch; at 1 µs no frames arrive (optocouplers).
- Ohm, Diode and Continuity share the MEA lines; SELECT cycles Ohm -> Diode -> Continuity -> Ohm, so the presses follow the mode in the latest frame.
- SR1 b4:1 = MEA4:1; SR1 b6 = SELECT button, active low; SR1 b7 pulsed once at first entry (role unknown).
- SR2 = 3 optocoupled signals: b7:6, b5:4 (complement of b7:6), b3:1. Not MEA; role unknown. Reproduce stock values.
- No HOLD, REL or RANGE lines: the meter only auto-ranges; HOLD/REL are software.

---

## MEA1–MEA4 mode truth table

Source: FS9721_LP3 §10.1. Open=1, VSS=0. MEA4=MSB, MEA1=LSB.

| MEA4 | MEA3 | MEA2 | MEA1 | Function |
|---|---|---|---|---|
| 1 | 1 | 1 | 1 | DCV / ACV — SELECT cycles DC↔AC |
| 1 | 1 | 0 | 1 | Ohm / Diode / Cont / Cap — CAP pin selects cap, SELECT cycles others |
| 1 | 0 | 1 | 0 | DCV (no mV range) |
| 1 | 0 | 1 | 1 | DCmV |
| 1 | 0 | 0 | 1 | ACV |
| 1 | 0 | 0 | 0 | 10A DC/AC |
| 1 | 1 | 1 | 0 | mA DC/AC |
| 1 | 1 | 0 | 0 | µA DC/AC |
| 0 | 1 | 1 | 1 | Capacitance |
| 0 | 1 | 0 | 1 | Hz / Duty cycle |
| 0 | 1 | 1 | 0 | ADP input (Additional ADC Positive, pin 10) |
| 0 | 0 | x | x | ADP input (various sub-modes, see §10.2) |

---

## Function sequences (stock, awto-2000#240)

Writes are `value, wait ms`. Shadows start 0xFF.

| Function | Stock fn | Sequence | MEA4:1 |
|---|---|---|---|
| First entry | — | drive on, 300; SR1 FF 50, 7F 50, FF 50; 300; then DC V | — |
| DC V | `fw_dmm_func_dcv` | SR1 F5 50; SR2 CF 50; SR2 C1 50 | 1010 |
| AC V | `fw_dmm_func_acv` | SR1 F3 50; SR2 CF 100; SR2 C1 50 | 1001 |
| DC mV | `fw_dmm_func_dcmv` | SR1 F7 50; SR2 CF 100; SR2 3F 50 | 1011 |
| Ohm | `fw_dmm_func_ohm_cont_diode(6)` | SR1 EF 300; SR2 31 100; SR2 3F 50; SR1 FB 50 | 1101 |
| Diode | same (8) | Ohm + 1 SELECT | 1101 |
| Continuity | same (7) | Ohm + SELECT, 100, SELECT | 1101 |
| Capacitance | `fw_dmm_func_cap` | SR1 EF 100; SR2 31 100; SR2 3F 100 | 0111 |
| DC A / AC A | `fw_dmm_func_a(1/2)` | SR1 F1, 750; SELECT if frame AC (DC A) / DC (AC A) | 1000 |
| DC mA / AC mA | `fw_dmm_func_ma(3/4)` | SR1 FD, 750; same AC/DC rule | 1110 |

- SELECT pulse (`fw_dmm_pulse_select`): SR1 b6 set 50, clear 100, set 50.
- Mode self-check (`fw_dmm_validate_mode_codes`): stock re-sends the sequence when the frame annunciators don't match the function. aw2 does the same, with settle and retry limits.
- A/mA calibration factors live in the MachXO2 UFM; V/Ohm/F have none. Not applied by aw2 yet.

---

## RS232 frame format (CS7721 → USART2/PA3)

Source: FS9721_LP3 §13.

- Direction: CS7721 → STM32 only (one-way)
- Baud: 2400, 8N1
- Frame: 14 bytes
- Each byte: upper nibble = sequence number (1–14), lower nibble = 4 LCD segment bits
- Full frame encodes complete LCD display state (all digit segments + annunciators)
- Sampling: 40kHz. ADC output: 10Hz. After auto-zero: 4Hz

---

## Power and reference pins (board verification)

| Pin | Signal | Typ value | Connect to |
|---|---|---|---|
| 48 VDD | Positive supply | 2.4–3.6V | Battery+ via regulator |
| 44 VSS | Digital GND | 0V | GND |
| 46 AGND | Analog GND | VDD/2 | Internal — decouple only |
| 58 VDDA | Regulated analog out | ~3.9V | Decouple cap only (output) |
| 56 VGG | Charge pump out | ~2×VDD | Decouple cap only (output) |
| 54 CB | Charge pump cap− | — | Cap to CA (pump flying cap) |
| 55 CA | Charge pump cap+ | — | Cap to CB |
| 61 XIN | Crystal in | 4MHz | Crystal |
| 62 XOUT | Crystal out | — | Crystal |
| 89 REFI | ADC reference input | 0.44V rel AGND | R divider from REFO |
| 90 REFO | Bandgap output | 1.25V | Feeds REFI via divider |
| 52 VB | Bias current input | — | R to VSS (sets bias) |
| 59 RLCD | LCD driver adjust | — | R to VSS |

See FS9721_LP3 §15 Diagram 6 (page 15) for the complete reference application schematic
with all component values.

---

## USB DMM status packet (host-facing, post-decode)

The RS232 LCD-segment frame above is decoded by firmware into a compact 14-byte USB status
packet (`fw_usb_dmm_status_pack`, bank `0x01` cmd `0x00` read) — see
[usb-protocol.md](usb-protocol.md) for the full USB command set and
[test-setup.md "DMM Probe Connection"](test-setup.md#dmm-probe-connection-separate-front-end-not-auto-connected)
for how to physically wire a signal into the DMM for testing (its probe jacks are a separate
front-end from the scope/AWG — not USB-switchable).

**Sign/overload byte layout NOT YET CONFIRMED**: byte[4] ("sign/overload flag" per the TSV) stayed
constant across a +1000mV and -1000mV DMM input while the LCD correctly showed the sign, ruling
out "byte[4]=1 means negative". byte[5] toggled between polarities instead — better candidate,
not fully confirmed. See `fw_dmm_mode_xlat` in `ghidra_names_2d82.tsv`.

**Magnitude accuracy confirmed**: DMM digits match AWG DC input to within ~0.2%
(e.g. 1000mV → 0999) — the sign byte is the only unresolved part.
