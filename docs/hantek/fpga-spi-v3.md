# SPI-v3 - host link for the new capture gateware

Slave in Amaranth: `fpga/hantek/rtl/capture/spi_slave.py` (link layer, register file, window port), register table `spi_regmap.py`.
Supersedes [fpga-spi-v2.md](fpga-spi-v2.md) for the new design (v2 stays as the aw2 / V07 reference). Issue: awto-2000#322.

## Electrical and timing

- Mode 0 (CPOL 0, CPHA 0), MSB first. MCU SPI1 96 MHz / 2 = 48 MHz target. Pins as v2: SCK 31, MOSI 49, MISO 32, nCS 27.
- Whole link layer is clocked by SCK (domain `sck`), async-reset by nCS (frame state clears while nCS is high).
- **MISO is launched one bit early, on the SCK rising edge.** The bit the master samples at rising edge n+1 leaves the FPGA at edge n.
  - MISO is stable from one rising edge to the next; it never changes on the falling edge.
  - nCS fall to first response bit is not on the critical path: response starts 32 edges after nCS fall.
  - MISO output enable = nCS low (Hi-Z when high; the SSPI config port shares the bus with another CS).

| Launch | Time available for tSTCO | tSTCO max 14 ns (#317) |
|---|---|---|
| falling edge (v2) | half period 10.42 ns | -3.58 ns: fails |
| rising edge, one bit early (v3) | full period 20.83 ns | +6.83 ns left for MCU input setup, trace, pad skew |

- The +6.83 ns is not yet checked against APM32 SPI1 MISO setup; needs a bench scope capture at 48 MHz (open question 1).
- Placed fabric timing of the slave (nextpnr 0.11, `fpga/hantek/scripts/spi_slave_fit.py`, I/O unconstrained): SCK domain 83-92 MHz (2 seeds routed), fabric domain 108-114 MHz. Pad delays not included.

## Frame

All fields big-endian; all lengths multiples of 4 bytes. nCS low for the whole frame.

```
READ  (n = 1..256 words)   MOSI:  H0  | 0      | 0 x n   | 0
                           MISO:  0   | H0 echo| D0..Dn-1| CRC
WRITE (1 word)             MOSI:  H0  | D0     | CRC
                           MISO:  0   | H0 echo| CRC (slave's, over H0 D0)
H0 = CMD[8] | ADDR[16] | LEN[8]     CMD 0x03 READ, 0x02 WRITE; ADDR = 32-bit word address; LEN = n-1 (READ), 0 (WRITE)
```

- Read frame = 4 + 4 + 4n + 4 bytes. 256-word frame: 8288 bits = 172.7 us at 48 MHz. 8 KB (2048 words) = 8 frames = 1.38 ms plus CS gaps.
- Addresses auto-increment per word inside a read frame. Reads return data as 32-bit words; narrow registers are zero-extended.
- The echo word doubles as the turnaround (data for word 0 is fetched while it is sent).
- Unknown CMD, or WRITE with LEN != 0: frame ignored, MISO stays 0, counted in `ERRS.frame`.
- Reserved: CMD 0x06 WRITE_STREAM (burst write into idempotent windows such as AWG_MEM; each word applied as received, CRC result in `ERRS`); CMD 0x05 STATUS and 0x0A JTAG from v2 stay reserved. Not implemented.

## CRC

- CRC-32/MPEG-2: poly 0x04C11DB7, init 0xFFFFFFFF, MSB first, no reflection, no final XOR. Check value of "123456789" = 0x0376E6E7 (checked in the self-test).
- Read: CRC covers the response from the echo word through the last data word, sent MSB first as the last word. The master feeds echo + data + CRC and must get 0 (residue); it also compares the echo with H0 it sent.
- Write: CRC covers H0 D0 as sent by the master. The slave commits only when the CRC matches, at the last bit of the CRC word; otherwise nothing changes and `ERRS.wrcrc` counts. The slave sends its own CRC in the same word; the master compares it with its own (confirms the slave saw the same bits).
- Late or missing data (window source over its latency contract): the slave still sends a frame, with the first CRC bit inverted, so the master rejects it. `ERRS.late` counts.
- MCU side:
  - STM32F1 CRC unit has the same polynomial and init but takes 32-bit words, first byte of a word on the wire = bits 31:24. DMA'd bytes read little-endian, so each word needs REV before writing `CRC->DR`. About 1 cycle per word extra; 2048 words stay well under the 1.4 ms transfer.
  - The APM32F103 CRC unit is assumed identical to STM32F1; not verified (open question 2). Software table or bitwise fallback is the same polynomial.

## Clock-domain crossing and constraints

- SCK domain -> fabric: single bits cross as toggles through 2-FF synchronisers (request, write commit, CRC error, late, frame start/done); 16/32-bit buses (`addr`, write data) are read in the fabric only after the matching toggle, and are not rewritten before the next frame.
- Fabric -> SCK domain: `ack` toggle through 2 FF in the SCK domain; `hold` (32-bit read word) and `hold_bad` are quasi-static and sampled at the load edge.
- Read pipeline: word k+1 is requested at the load edge of word k, so each word has 31 SCK periods. Budget used = 28 periods = 583 ns at 48 MHz.
  - Fabric path: request sync 3 + capture 1 + decode 1 + window wait up to 11 + ack 1 = 17 clocks; needs fabric clock >= 30 MHz (17 / 583 ns = 29.2 MHz). Self-test runs 30 to 200 MHz.
  - Window contract: ack within `EXT_LAT_MAX` = 8 fabric clocks of the request pulse (EBR read 2 + arbiter 2 + 4 spare); slave timeout = 1.25 x = 10. Expiry: word = 0, `hold_bad`, CRC inverted, `ERRS.late`++.
  - `ext_rd_data` must be 0 except in the ack clock (it is ORed with the register read value).
- SCK may pause between bytes; the SCK-domain state only counts edges. nCS-high gap between frames >= 6 fabric clocks (sync 2 + 1 + commit/capture + margin); 8 clocks + 40 ns used in the self-test.
- Timing constraints to give nextpnr / Diamond: `hold`, `hold_bad`, `addr`, `dat` -> SCK domain and SCK -> fabric buses are multi-cycle / false paths (toggle-qualified).
- `ERRS` (0x1004) = three saturating 8-bit counters: [7:0] write CRC, [15:8] frame (short frame, unknown CMD/LEN, unmapped or reserved address), [23:16] read late/timeout. Clear with any write to `CLR_ERRS` (0x1005).

## Address map

32-bit word addresses. Page = addr >> 8. Generated from `spi_regmap.TABLE` (`python3 spi_regmap.py --md`). Rows marked `reserved` read 0 and ignore writes (counted in `ERRS.frame`) until their owner flips `impl` and wires the signal.

| Addr | Name | Acc | Bits | Impl | Owner | v2 address | Note |
|---|---|---|---|---|---|---|---|
| `0x1000` | ID | RO | 32 | yes | #322 |  | 0x48543244 'HT2D' |
| `0x1001` | VERSION | RO | 32 | yes | #322 | 0x1F08 | [31:24] protocol major, [23:0] gateware build |
| `0x1002` | CAPS | RO | 32 | yes | #322 |  | feature bits: 0 decim, 1 digital mode; blocks add bits |
| `0x1003` | SCRATCH | RW | 16 | yes | #322 |  | loopback test |
| `0x1004` | ERRS | RO | 24 | yes | #322 |  | saturating 8-bit counters: [7:0] write CRC, [15:8] frame/address, [23:16] read late/timeout |
| `0x1005` | CLR_ERRS | WP | 1 | yes | #322 |  | any write clears ERRS |
| `0x1100` | CAP_CTRL | WP | 4 | reserved | #325 | 0x1C01 arm, 0x1C08 force | bit0 arm, bit1 stop, bit2 force trigger, bit3 re-arm |
| `0x1101` | CAP_CFG | RW | 16 | reserved | #325 |  | mode single/normal/auto/roll, per-channel enable, region select |
| `0x1102` | CAP_STATUS | RO | 16 | reserved | #325 | 0x1C00 | armed, triggered, done, overrun, pre-fill done |
| `0x1103` | CAP_WP | RO | 16 | reserved | #325 |  | pool write pointer (words) |
| `0x1104` | CAP_TRIG_PTR | RO | 32 | reserved | #323 | 0x1C04 wp_trig | trigger position: word + sub-sample index (raw resolution) |
| `0x1105` | CAP_POST | RW | 32 | reserved | #323 | 0x1C18 | post-trigger count |
| `0x1106` | CAP_RGN_BASE | RW | 16 | reserved | #325 |  | record region base (words) |
| `0x1107` | CAP_RGN_LEN | RW | 16 | reserved | #325 |  | record region length (words) |
| `0x1108` | CAP_RD_PTR | RW | 16 | reserved | #325 |  | roll mode read pointer; overrun flag in CAP_STATUS |
| `0x1200` | CH1_ACQ_CFG | RW | 8 | yes | #316 | 0x1C14 log2 decim (global) | [1:0] decim mode (0 SAMPLE 1 MINMAX 2 AVG 3 HIRES), [6:2] AVG/HIRES shift, [7] digital mode (dig_enc.py) |
| `0x1201` | CH1_DEC_N_M1 | RW | 24 | yes | #316 |  | window length - 1 (decim n_m1) |
| `0x1202` | CH1_DIG_THR | RW | 16 | yes | #316 |  | [7:0] lo, [15:8] hi (dig_enc Schmitt) |
| `0x1203` | CH1_CAL_OFFS | RW | 16 | reserved | #324 |  | per-range offset (#189 cal), signed |
| `0x1204` | CH1_CAL_GAIN | RW | 16 | reserved | #324 |  | per-range gain (#189 cal) |
| `0x1300` | CH2_ACQ_CFG | RW | 8 | yes | #316 |  | [1:0] decim mode (0 SAMPLE 1 MINMAX 2 AVG 3 HIRES), [6:2] AVG/HIRES shift, [7] digital mode (dig_enc.py) |
| `0x1301` | CH2_DEC_N_M1 | RW | 24 | yes | #316 |  | window length - 1 (decim n_m1) |
| `0x1302` | CH2_DIG_THR | RW | 16 | yes | #316 |  | [7:0] lo, [15:8] hi (dig_enc Schmitt) |
| `0x1303` | CH2_CAL_OFFS | RW | 16 | reserved | #324 |  | per-range offset (#189 cal), signed |
| `0x1304` | CH2_CAL_GAIN | RW | 16 | reserved | #324 |  | per-range gain (#189 cal) |
| `0x1400` | TRIG_CFG | RW | 16 | reserved | #323 | 0x1C10 edge | source, edge/slope, mode (analog/digital) |
| `0x1401` | TRIG_LEVEL | RW | 16 | reserved | #323 | 0x1C11 |  |
| `0x1402` | TRIG_HYST | RW | 16 | reserved | #323 | 0x1C12 |  |
| `0x1403` | TRIG_HOLDOFF | RW | 32 | reserved | #323 |  |  |
| `0x1404` | TRIG_AUTO_TO | RW | 32 | reserved | #323 |  | AUTO timeout |
| `0x1405` | TRIG_DIG_PAT | RW | 16 | reserved | #323 |  | digital trigger pattern / edge |
| `0x1500` | CLK_CFG | RW | 16 | reserved | #324 |  | PLL / sample clock source |
| `0x1501` | CLK_STATUS | RO | 16 | reserved | #324 | 0x1F09 PLL lock | PLL lock |
| `0x1502` | ILV_CFG | RW | 16 | reserved | #324 |  | interleave merge enable / order |
| `0x1503` | ILV_OFFS | RW | 16 | reserved | #324 | 0x1F04 measured offset | per-ADC offset match |
| `0x1504` | ILV_GAIN | RW | 16 | reserved | #324 |  | per-ADC gain match |
| `0x1600` | FE_CH1 | RW | 8 | reserved | #324 | 0x1D00 | CH1 74HC595 byte (U1), OEM REG 0x00 layout |
| `0x1601` | FE_CH2 | RW | 8 | reserved | #324 | 0x1D01 | CH2 74HC595 byte (U7), OEM REG 0x01 layout |
| `0x1602` | FE_FAST | RW | 4 | reserved | #324 | 0x1D20 | FAST pins |
| `0x1603` | FE_OFFS1 | RW | 16 | reserved | #324 | 0x1D10-11 | CH1 offset PWM |
| `0x1604` | FE_OFFS2 | RW | 16 | reserved | #324 | 0x1D12-13 | CH2 offset PWM |
| `0x1605` | FE_BUSY | RO | 1 | reserved | #324 |  | 595 shift in progress |
| `0x1606` | FE_DIV | RW | 8 | reserved | #324 | 0x1D02 | aw2_gateware: shift step = value + 1 fabric clocks |
| `0x1607` | FE_CFG | RW | 2 | reserved | #324 | 0x1D03 | aw2_gateware: bit0 LSB first, bit1 invert byte |
| `0x1608` | FE_RAW1 | RW | 4 | reserved | #324 | 0x1D04 | aw2_gateware bench bit-bang CH1: [0] DS [1] RCLK [2] SRCLK [3] pads follow |
| `0x1609` | FE_RAW2 | RW | 4 | reserved | #324 | 0x1D05 | aw2_gateware bench bit-bang CH2 |
| `0x1700` | AWG_CTRL | RW | 8 | reserved | #322 |  | enable, run, trigger source |
| `0x1701` | AWG_DIV | RW | 32 | reserved | #322 |  | sample-rate divider |
| `0x1702` | AWG_LEN | RW | 16 | reserved | #322 |  | table length (words) |
| `0x1703` | AWG_AMP | RW | 16 | reserved | #322 |  |  |
| `0x1704` | AWG_OFFS | RW | 16 | reserved | #322 |  |  |
| `0x1800` | META_CLK_SRC | RO | 8 | reserved | #325 |  | sample clock source |
| `0x1801` | META_N | RO | 32 | reserved | #325 |  | decimation window of this record |
| `0x1802` | META_MODE | RO | 16 | reserved | #325 |  | decimator + digital mode per channel |
| `0x1803` | META_TRIG_IDX | RO | 32 | reserved | #325 |  | trigger index in record |
| `0x1804` | META_START_BLK | RO | 16 | reserved | #325 |  | record start block |
| `0x1900` | FC_CTRL | RW | 8 | reserved | #325 |  |  |
| `0x1901` | FC_GATE | RW | 32 | reserved | #325 |  | gate time in clocks |
| `0x1902` | FC_CNT1 | RO | 32 | reserved | #325 |  |  |
| `0x1903` | FC_CNT2 | RO | 32 | reserved | #325 |  |  |
| `0x1A00` | SEG_COUNT | RW | 16 | reserved | #325 |  |  |
| `0x1A01` | SEG_CUR | RO | 16 | reserved | #325 |  |  |
| `0x1F00` | PIN_STATUS | RO | 32 | reserved | #322 |  | I/O pad levels |
| `0x1F01` | GPIO_DRIVE | RW | 32 | reserved | #322 |  | unknown-pin probing |
| `0x1F02` | TEMP | RO | 16 | reserved | #322 |  | external I2C sensor |
| `0x1F03` | USERCODE | RO | 32 | reserved | #322 |  | EFB WISHBONE |
| `0x1F04` | IDENT | RO | 32 | reserved | #322 | 0x1F10 | aw2_gateware ident 'AW2G' |
| `0x1F05` | DBG_WR | RO | 16 | reserved | #322 | 0x1F28 | aw2_gateware ring pair write address |

| Window | Base | Words | Acc | Owner | Note |
|---|---|---|---|---|---|
| POOL | `0x0000` | 4096 | RO | #325 | capture pool as a bit-packed 32-bit word stream (18-bit pool words, MSB first) |
| AWG_MEM | `0x2000` | 2048 | WO | #322 | AWG sample table; streamed write (WRITE_STREAM, reserved) |


### Extending (#323 trigger, #324 clock / front end, #325 pool / roll / segments / metadata / freq counter)

- Append `Reg` rows to `TABLE` in `spi_regmap.py` (`r(page, offset, name, access, width, ...)`); keep your page; set `impl=True`.
- `RegFile` then creates the register: RW -> `regs.q[name]` (output), RO -> `regs.ro[name]` (drive it, or give `const=`), WP -> `regs.wp[name]` strobe + `regs.wp_d[name]`.
- Memories: add a `Window` (power-of-two size, aligned) and answer on `ext_rd_req` / `ext_addr` / `ext_rd_ack` / `ext_rd_data` (read) or take `ext_wr_stb` / `ext_wdata` (write). The window decode is by address high bits only.
- Cost of a register: about 1.3 LUT4 per stored bit (read mux + CE) plus its flip-flops; `python3 fpga/hantek/scripts/capture_synth.py` re-counts.
- Never move an address; add `CAPS` bits for new blocks.

## Overlap with the existing gateware and merge path

- `aw2_gateware.py` already implements SPI-v2: byte frames, same SCK-domain architecture (`spi` async-reset by nCS, `spicfg` persistent config, `spi_n` falling-edge MISO), paged decode, toggle CDC for arm. It is the V07-era design and stays untouched.
- `SpiCore` replaces the `spi` / `spi_n` front end: it is the same architecture with MISO moved to the rising edge, 32-bit words and CRC. The `v2 address` column in the table maps each aw2 register (trigger, arm/force, post delay, AFE 595 bytes + DIV/CFG/RAW, offset PWM, FAST, version, PLL lock, ident, debug) to its v3 row, so `scope_capture`, `afe_shift`, `interleave_cal`, `decimate`, `selftest`, `noise_check` plug in through `regs.q` / `regs.ro` without register-file changes.
- Differences to resolve in the merge: v2 registers are bytes (v3 pads to 32 bits: PWM 0x1D10-11 pair becomes one 16-bit `FE_OFFS`); aw2 `0x1C14` is one global log2 subsample while v3 has per-channel `decim.py` windows (`decimate.py` stays as the full-rate 2-wide subsampler in front, or is replaced by `decim.py`; decision for the capture-pipeline merge); `capture/decim.py`, `dig_enc.py` are new blocks with no aw2 equivalent.
- aw2's firmware (`fpga_spi`, 24 MHz) keeps working against aw2; v3 needs new firmware framing (word frames, CRC, REV for the MCU CRC unit).
- `docs/hantek/fpga-replacement-design.md` proposes the hardened EFB SPI slave instead of a fabric decoder. v3 is a fabric slave: the early MISO launch and the CRC need control of the MISO flop, which the EFB byte-wise WISHBONE port does not give. EFB stays the path for USERCODE / UFM. Whether the EFB slave could reach 48 MHz was not evaluated (open question 6).

## Resources (yosys 0.70, xo2, `capture_synth.py`, 2026-12-17, commit of this doc)

| block | LUT4 | FF | CCU2 | EBR |
|---|---|---|---|---|
| `spi_core` (link layer + CDC, no registers) | 165 | 172 | 15 | 0 |
| `spi_slave` (core + register file with SYS, 2 x channel rows, error counters, window decode) | 365 | 373 | 27 | 0 |

- CCU2 = 2 LUT4 each: core is about 195, top about 420 LUT4-equivalent of 1280.
- About 110 of the top-level FF are the per-channel decimator / digital-mode configuration (they exist in any design); the rest of the register file grows by the table above.
- No RAM: write staging is the 32-bit data shift register.

## Self-check

`python3 fpga/hantek/rtl/capture/spi_slave.py` (log `<repo>/tmp/logs/capture_spi_slave.log`): Amaranth sim, SCK 20.8333 ns, fabric clock 30, 40, 48, 50, 77, 100, 133, 200 MHz.

- Bit-level master drives nCS, MOSI, SCK; MISO checked byte-exact against the Python model (`read_expect`, `write_expect`) and by the CRC residue.
- MISO monitor: sampled before each rising edge, 1 ps after it, just before and just after the falling edge; any change off the rising edge fails (checked to trigger on a deliberately broken copy).
- Cases: ID / VERSION / CAPS read, write + read back, bad-CRC write not committed, bad LEN and unknown CMD ignored with MISO idle, unmapped read and write counted, window reads of 1, 16, 256 words and 64 words with random inter-byte pauses up to 60 ns, late source (CRC rejected, `late` counted), `CLR_ERRS`, back-to-back frames at the minimum nCS gap.
- Not covered: pad delays (tSTCO is a figure from #317, not simulated), metastability, real MCU timing.

## Open questions (for Dan)

1. Bench check at 48 MHz of the +6.83 ns budget: APM32 SPI1 MISO setup plus trace; scope capture of MISO vs SCK at the FPGA pin and at the MCU pin.
2. CRC unit: confirm APM32F103 `CRC->DR` is 32-bit-word only with the STM32F1 polynomial / init; otherwise run the check in software.
3. CRC polynomial: CRC-32/MPEG-2 chosen to match the MCU hardware unit. CRC-16 would save about 16 FF + 16 LUT4 in the link layer but loses the hardware check.
4. Fabric clock floor 30 MHz depends on the clock plan (#324).
6. EFB SPI slave vs fabric slave for the new design: v3 assumes fabric; EFB 48 MHz capability and its MISO timing unevaluated.
5. Write granularity: one word per frame (11 bytes overhead for 4 data bytes). Fine for registers; the AWG table needs WRITE_STREAM, deferred until the AWG block.
