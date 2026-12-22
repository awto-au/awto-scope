# SCPI remote control

The aw2 firmware speaks SCPI text. The commands are IEEE 488.2 common commands plus a subset of the Rigol DS1000Z command set.

- Parser: [j123b567/scpi-parser](https://github.com/j123b567/scpi-parser), BSD-2, vendored in `code/third_party/scpi-parser/`.
- Commands: `code/app/src/remote/scpi_cmds.c`. Transports: `code/app/src/remote/scpi_port.c`.
- Decision record: awto-2000#226 (SCPI over CDC ACM now; USBTMC later on the same parser).

## Transports

| Transport | How | Notes |
|---|---|---|
| USB CDC ACM | `/dev/ttyACM*` (`cdc_acm_uart0`), any baud, lines end in `\n` | SCPI port. `usb_diag` is off because it would share `cdc_acm_uart0`. The second CDC port (`cdc_acm_uart1`) is the console mirror, not SCPI. Not yet tested on hardware. |
| UART shell | `scpi <line>` on USART1 (6 Mbaud on hardware) | Same parser, separate error queue. Binary bytes print as `\xNN`. This is how Renode tests it (Renode has no USB). |

- Replies end in `\r\n` (the scpi-parser default).
- Separate commands with `;`.
- Reply path (`scpi_port.c`): output waits for TX space and shares the TX-ready IRQ ring (a closed host DTR counts as `tx_drop_closed`); input is held back by NAK when the shell/parser is behind, not dropped (`rx_throttled`).
- `usb stats` (shell): per-port `rx tx tx_drop_full tx_drop_closed tx_hwm rx_throttled` for `acm0(scpi)` and `acm1(console)`.

## Units

- Volts use a **nominal** scale until per-range calibration exists: code 128 = 0 V, 25 codes per division (`lib/include/a2k/dsp/scale.h`). Source: OEM `fw_calibrate` targets 0 / ±100 codes = centre / ±4 div. Real offset and gain errors are not corrected yet.
- Seconds: 250 MSa/s (AD9288 A/B at 125 MHz) >> log2 decimation. The timebase picks the smallest decimation whose 256-sample record covers 12 divisions.
- A reading command waits for a capture started after it arrives, so it reflects the current settings. Timeout = 1.25 × 2 × (2 records + one 33 ms status poll); on expiry it returns the newest frame and logs a warning. Stopped: the newest frame.
- When a measurement is not available, the reply is `9.9E37` (Rigol's convention).
- Every query replies, even on error: the error is queued (`SYST:ERR?`) and the reply is `9.9E37`; `:WAV:DATA?` replies an empty block `#10`.
- Captures come from aw2_gateware or, if it is not answering, the stock V07 design (both channels).

## Commands

| Command | Reply / effect |
|---|---|
| `*IDN?` | `awto,<model>,<serial>,aw2-<git describe of the build>`. Model `2D82AUTO` with AWG, `2C82AUTO` without, `2?82AUTO` while the AWG is not determined (`unit_id_model()`; FPGA STATUS bit 6 = DAC_PD pad readback as stock, read once at boot with the AWG stopped, image version >= 10; older images stay `2?`); serial = Hantek serial from the UFM record `UFM_ID_SERIAL` (set by `:SYSTem:SERial` or shell `serial`), else the MCU UID in hex (`unit_id.c`; shell `id` shows both). Same string is the USB serial; a changed serial reaches USB at the next enumeration (reset). |
| `*RST` | Default scope setup (both channels 1 V/div DC, trigger code 128, rising, Auto sweep, 1 µs/div, position 0, Y-T), acquisition running. |
| `*TST?` | `0` = all checks pass, else the sum of the failed ones: 1 gateware ident+version not read back, 2 UFM page 0 not readable, 4 DMM link not up at boot, 8 no valid scope cal record, 16 AWG determined absent. The AWG itself is not tested (no detection). |
| `*CLS` `*ESE[?]` `*ESR?` `*OPC[?]` `*SRE[?]` `*STB?` `*WAI` | IEEE 488.2 (library) |
| `*OPC?` | Blocks until the DMM function switch and the scope's pending change have settled, then `1` (IEEE 488.2: always `1`). If the internal hang guard expires, it still replies `1` and pushes -200 to the error queue; check `SYSTem:ERRor?`. |
| `SYSTem:ERRor[:NEXT]?` `SYSTem:ERRor:COUNt?` `SYSTem:VERSion?` | SCPI-99 (library) |
| `SYSTem:DFU` | Hand over to the stock bootloader's USB DFU (0483:df11); no reply. Same as the serial shell's `dfu`. Error -200 if the bootloader image is not a known one. |
| `STATus:QUEStionable[:EVENt]?` `:ENABle[?]` `STATus:PRESet` | SCPI-99 (library) |
| `:RUN` / `:STOP` | Start or stop acquisition. |
| `:TRIGger:EDGe:SLOPe POSitive\|NEGative\|RFALl` `[?]` | FPGA trigger edge |
| `:TRIGger:EDGe:LEVel <V>` `[?]` | CH1 volts. Stored as an ADC code, so it moves with V/div. Outside codes 8..247 gives -222. |
| `:TIMebase[:MAIN]:SCALe <s>` `[?]` | Rounded up to the next 1-2-5 step, 5 ns..500 s/div (34 steps). 200 ms/div and slower roll. Above 500 s gives -222. aw2: the 6144 B ring covers up to 50 ms/div (decim 15, 805 ms; both channels on: the dual ring holds 369 ms, so 50 ms/div shows 7.4 of 12 div); from 100 ms/div the MCU rolls one point per screen / 256 (mean of a forced capture), the history advances by the points that fell due. |
| `:TIMebase[:MAIN]:OFFSet <s>` `[?]` | Trigger point delay, +-5 div; positive moves the trigger left. The capture places the trigger at that frame sample (decimation goes coarser until the ring holds the position); -222 beyond +-5 div, and in roll and digital mode (no placement; `?` reads 0). |
| `:TIMebase:MODE MAIN\|XY` `[?]` | Y-T or X-Y (CH1 across, CH2 up); the query reports `ROLL` at 200 ms/div and slower. |
| `:CHANnel<1\|2>:SCALe <V>` `[?]` | Rounded up to the next OEM step (10 mV..10 V, 1-2-5). Above 10 V gives -222. |
| `:CHANnel<n>:COUPling AC\|DC\|GND` `[?]` | GND grounds the input (RANGE[7:5]=111) and captures it for real, no synthetic line; the AC/DC relay is set to DC (stock leaves it where it was) |
| `:CHANnel<n>:BWLimit 20M\|OFF` `[?]` | `20M` is Rigol's token. The 2D82 filter corner has not been measured. |
| `:CHANnel<n>:DISPlay ON\|OFF` `[?]` | Trace shown / hidden (capture is always dual on V07). |
| `:CHANnel<n>:INVert ON\|OFF` `[?]` | Inverts the captured samples about code 128; measurements follow. |
| `:CHANnel<n>:PROBe 1\|10\|100\|1000` `[?]` | Display scaling only (volts, V/div label). |
| `:CHANnel<n>:OFFSet <V>` `[?]` | Trace position at the current scale, +-4 div; moves the trace in the offset DAC (display shift on a unit without a scope cal). |
| `:TRIGger:SWEep AUTO\|NORMal\|SINGle` `[?]` | Auto force-triggers after the pre-trigger fill, `AUTO` until an edge ends a capture (`TD`). Normal waits for an edge (`WAIT`, the last frame stays; `:TFORce` gives one frame). Single waits once, then stops (`STOP`); `:RUN` re-arms. The meter always reads in Auto. |
| `:TRIGger:EDGe:SOURce CHAN1\|CHAN2` `[?]` | Selects the channel the level refers to. With one channel on the trigger follows it (as stock); `?` reads the channel the trigger acts on. |
| `:TRIGger:STATus?` | `AUTO`, `WAIT`, `TD`, `RUN` (roll), `STOP` |
| `:TFORce` / `:TRIGger:HALF` / `:SINGle` / `:AUToscale` | Force one capture, level to the middle of the source trace, single capture, autoset |
| `:WAVeform:SOURce CHAN1\|CHAN2` `[?]` | A channel that was not captured (off) answers -240 to `:WAV:DATA?`, `:WAV:PRE?`, `:MEAS:ITEM?` (empty block / 9.9E37); roll returns only the real points so far (`:WAV:POINts?`, preamble count). |
| `:WAVeform:FORMat BYTE` `[?]` | BYTE only |
| `:WAVeform:MODE NORMal\|RAW` `[?]` | RAW = full depth of the aw2 ring: `:WAV:DATA?` streams the 6,144 B ring of the next capture (below); NORMal (default) = the 256-byte frame; `*RST` sets NORMal. Per port. The V07 backend, a stopped scope and image versions < 5 stay on the frame (stopped: `:WAV:DATA?` in RAW is an error, -200, with a zero block) |
| `:WAVeform:RAW:FIRSt?` | `0` / `1`: converter of sample 0 of the last RAW `:WAV:DATA?` block on this port (0 = ADC A, 1 = ADC B; sample i is converter `(FIRSt + i) mod 2`). Analog dual (one ADC per channel): `0` |
| `:WAVeform:POINts?` | `256`; `6144` in RAW on the aw2 ring |
| `:WAVeform:PREamble?` | `0,0,256,1,xinc,xorigin,0,yinc,0,128`: Rigol order. t = i·xinc + xorigin (trigger at t = 0); V = (code − 128)·yinc. RAW: type 2, points 6144, xinc = ring byte period, xorigin = −3072·xinc |
| `:WAVeform:DATA?` | IEEE 488.2 block `#3256` + 256 codes, oldest first, trigger at sample 128 (the gateware fires at level + 8 codes rising, level - 8 codes falling: the signal crosses the level itself 8 codes' worth of slope earlier). The record can span more than the 12 screen divisions. RAW (aw2): block `#46144` + the whole ring in time order (oldest first, wrapped at the write pointer), trigger at byte 3072; a RAW read makes the capture fill the whole ring before the trigger, so all 6,144 bytes are one continuous record (digital mode: only the pre-trigger words the frame needs are fresh); the converter of byte 0 is `:WAV:RAW:FIRSt?` (even ring bytes = ADC A, odd = ADC B; interleaved single-channel records can start on either); the bytes as the ADCs wrote them (no cal gain, ADC B trim or invert; calibrated data is NORMal; GND is the real grounded input, RANGE[7:5]=111); (min, max) pairs at decim >= 2 (as the frame, at the capture's own decimation: no reduction to the screen span); digital mode = run-length words. Streamed in 256 B chunks, never buffered whole; waits for a capture that starts after the query (up to the fresh-frame limit, else -200 and a zero block). |
| `:MEASure:ITEM? <item>[,CHAN1\|CHAN2]` | `VMAX VMIN VPP VTOP VBASe VAMP VMID VAVG VRMS` (V, probe included), `PERiod RTIMe FTIMe PWIDth NWIDth` (s), `FREQuency` (Hz), `OVERshoot PREShoot PDUTy NDUTy` (fractions), over the whole 256-sample record. VRMS is about zero. `9.9E37` if not computable. |
| `:MEASure:ITEM? VDC\|VACRMS\|VTRMS\|MFREQuency[,CHAN1\|CHAN2[,<frames>]]` | Meter readings over `<frames>` fresh captures (1..128, default 32; one if stopped): DC mean, AC RMS, AC+DC RMS (V), frequency (Hz). Windowed to whole periods. See meter.md. |
| `:SOURce:FUNCtion[:SHAPe] SQUare\|RAMP\|SINusoid\|TRAPezoid\|ARB1..ARB4` `[?]` | AWG waveform (query: `SQU RAMP SIN TRAP ARB1..4`). Frequency is clamped to the type's maximum. aw2 gateware: SIN/SQU/RAMP only, others -221. ARBn selects only the arb loaded in the FPGA table, else -300 (upload from PC, #403). |
| `:SOURce:ARB<n>:DATA #<n><len><int16 LE ...>` | Scale 1..512 points with the current amplitude/offset and stream them into the FPGA table (no copy kept on the unit, no readback `:SOURce:ARB<n>:DATA?`), held to the 512-point table, then select ARB<n>; -222 if the length is odd or over 512 points. Amplitude/offset changes on the loaded arb and selecting another arb return -300 "Arb not loaded: upload from PC"; send amplitude/offset first (#403). Line buffer 1056 bytes, a 512-point line is 1049 B; a longer line pushes -363 and is dropped up to its LF, the next line is parsed (#402). |
| `:SOURce:FREQuency[:FIXed] <Hz>` `[?]` | 1 Hz up to square 10 MHz, ramp 1 MHz, sine 25 MHz, trapezoid 5 MHz, arb 25 MHz; above that -222. V07: DDS word = Hz x 2^32 / 250 MHz. |
| `:SOURce:VOLTage[:AMPLitude] <Vpp>` `[?]` | AWG peak-to-peak (Rigol DG). Peak = Vpp/2; peak + \|offset\| <= 2.5 V (stock clamp), else -222. Words from the unit's stored cal (MachXO2 UFM 0x29C..0x2A4: REG1c = peak x cal / 2.5 x 32767), 1.0 / 0 if none. Applied to whichever FPGA design answers (aw2 or stock V07). |
| `:SOURce:VOLTage:OFFSet <V>` `[?]` | AWG offset. REG1e = 32767 - (off + trim) x cal / 2.5 x 32767. Same 2.5 V clamp. |
| `:SOURce:FUNCtion:SQUare:DCYCle <pct>` `[?]` | Square duty, 1..99 |
| `:SOURce:FUNCtion:RAMP:SYMMetry <pct>` `[?]` | Ramp symmetry (rising share of the period), 1..99 |
| `:SOURce:FUNCtion:TRAPezoid:RISE\|HIGH\|FALL <pct>` `[?]` | Trapezoid segment shares, each >= 1, sum <= 100 (the rest is the low level); defaults 25/25/25. Lower another field first to make room. |
| `:OUTPut ON\|OFF` `[?]` | Output on writes shape, frequency, amplitude and offset (V07: table, REG18, REG1c/1e, REG02 bit6); off writes amplitude 0 and clears REG02 bit6. Starts off. Defaults: sine 1 kHz, 1 V peak, 0 V. |
| `:SOURce:PCOMp[:STATe] ON\|OFF` `[?]` | Probe comp: ON loads the stock AWG factory defaults (SQU, 1 kHz, 2 V peak = 4 Vpp, 50 %, 0 V) and switches the AWG output on; OFF switches it off. Query = 1 only while the AWG is on with exactly those settings. Gen-Out BNC; no separate pin (awto-2000#385). Shell: `pcomp [show\|on\|off]`; Menu row "Probe comp". |
| `DMM:HOLD ON\|OFF` `[?]` | Same state as the DMM screen's HOLD key; `DMM:MEASure?` returns the frozen reading. Entering the DMM screen clears it. |
| `*SAV <1\|2>` / `*RCL <n>` | Custom1 / Custom2 scope setup (channels, trigger, timebase). Saves to the UFM log once persistence is armed; -200 otherwise or if the slot is empty. Other slots give -222. |
| `:SAVE:WAVeform <1>` / `:LOAD:WAVeform <1>` | Stored waveform, one RAM slot. Load stops the run and shows the stored frame; measurements and `:WAV:DATA?` read it. |
| `:ACQuire:DIGital ON\|OFF` `[?]` | Digital mode: the channel(s) recorded as 2-level high / low run lengths (the trigger comparator, thresholds below); frame bytes are the high / low code, a column no word covers is mid-scale. Persisted with the scope settings (`fpga dig on` in the shell is not); OFF after menu Default. Marked `DIG` on the scope screen; menu Time > Digital. Timebases: every step to 1 s/div on an image >= 9 (words carry long runs, see fpga-spi-v2.md); an older image is limited to 20 ms/div (flat levels cost a word per 131 us), slower gives no frame there. A slow frame takes about the screen time (12 divisions), longer than the fresh-frame wait of a fast one. ON on an image without digital mode gives -221. Dual (both channels on): both channels' bits, one sample per 8 ns clock, one threshold pair for both channels converted with the trigger source's calibration. |
| `:ACQuire:DIGital:FAMily V1P8\|V3P3\|V5\|V12\|CUSTom` `[?]` | Digital-mode thresholds from a logic family, and both channels' V/div set so the supply level fits the +-4 div window (1.8 V: 0.5 V/div, 3.3 V: 1 V, 5 V: 2 V, 12 V: 5 V). Low / high input volts: V1P8 0.63 / 1.17 (JESD8-7A 1.8 V CMOS: VIL 0.35 VDD, VIH 0.65 VDD); V3P3 0.8 / 2.0 (JESD8-B LVTTL / LVCMOS: VIL 0.8, VIH 2.0); V5 1.5 / 3.5 (5 V CMOS, 74HC at 5 V: VIL 0.3 VDD, VIH 0.7 VDD; picked over TTL 0.8 / 2.0 so it differs from V3P3 and suits rail-to-rail 5 V outputs, a TTL-only output (VOH min 2.4 V) needs V3P3); V12 3.6 / 8.4 (no standard for 12 V logic: CD4000B-series 0.3 VDD / 0.7 VDD at VDD = 12 V; a 12 V automotive line reads 0 to 14.4 V). Default V3P3. Persisted. TTL-only outputs (VOH min 2.4 V) use V3P3. Menu Time > Logic > cycles the family. |
| `:ACQuire:DIGital:THReshold:LOW\|HIGH <V>` `[?]` | Custom thresholds (volts at the input, low < high else -221); setting either selects CUSTom. The gateware's digital bit is the trigger Schmitt (level +- hysteresis): level = middle, hysteresis = half the span, so in digital mode the thresholds replace the analog trigger level and the trigger is the digital edge (Slope setting, trigger source). A threshold outside the ADC window at the current V/div gives no frame. The screen shows `L<low> H<high>` in place of the trigger level. Menu Time > Logic >: Low / High select, Up / Down edit (a tenth of the V/div per press), Custom persisted. |
| `:ACQuire:MDEPth <256>` `[?]` | The capture holds 256 points; the query returns 256 and any other value gives -224. |
| `:AUTomotive:PRESet <id>` | Applies a preset by the id `auto list` prints (front end, timebase, trigger, CH1 on, CH2 on when the preset uses it). Unknown id gives -222; -240 if the relays did not take the front end within the bound while the scope runs; -200 for a preset that needs trigger position or AUTO sweep until the scope honours them (the rest is applied). |
| `:CALibrate:STARt [unix]` / `:STATus?` / `:ABORt` | Background calibration + verify (awto-2000#246, `calibration-process.md`): AWG vs DMM, scope per V/div vs AWG. Needs the AWG wired to CH1 and the DMM. `STATus?` = `IDLE\|RUNNING\|DONE\|FAILED\|ABORTED,"step"`; -200 if already running. |
| `:CALibrate:STATus?` | Replies `state,"step","stage",elapsed_ms,stage_no,stage_n` (state IDLE\|RUNNING\|DONE\|FAILED\|ABORTED). |
| `:CALibrate:VERify:STARt` / `:VERify?` | Linearity verify of the stored cal without recalibrating; `VERify?` = `RUNNING`, or `PASS\|FAIL\|NONE "summary"`, then one text per range: INL, gain error, offset. A FAIL marks the record invalid. |
| `:CALibrate:TIMes?` | `"<stage> <ms>"` per finished stage of the last run. |
| `:CALibrate:SHOW?` | The stored record as texts: valid, run no., date, temp, vbat, AWG gain/offset, group gains, word and zero per range, last verify. |
| `:CALibrate:DIFF?` | What the last run changed vs the record before it (old>new, delta); nominal when none. Last text is "N values unchanged". |
| `:SYSTem:BACKlight <1..10>` `[?]` | Menu backlight level. |
| `:SYSTem:BACKlight:TIMeout <0\|30\|60\|90\|120>` `[?]` | Dim timeout in seconds, 0 = never; the menu steps. |
| `:SYSTem:POWer:AUTOoff <0\|5\|10\|20\|30>` `[?]` | Auto power-off in minutes, 0 = never; the menu steps. |
| `:SYSTem:BEEPer ON\|OFF` `[?]` | Key sound. |
| `:SYSTem:SERial "<text>"` | Store the Hantek serial as a UFM log record (appends one record, no erase); 3..31 printable chars, no spaces, must contain `-`. Errors: -104 data type (not a string), -240 rejected or write failed. Kept across `persist_compact`. |
| `:SYSTem:SERial?` | The serial `*IDN?` reports (the UID hex when none is stored). |
| `:SYSTem:BUILD?` | `"<git describe --dirty>","<build date>","<slot0 SHA-256 prefix>"`: identity of the running image. Regenerated every build; the hash is the MCUboot image hash (`none` if the slot has no image header). Shell: `fwver`. `*IDN?` version field is `aw2-<git describe --dirty>`. |
| `:SYSTem:INFO?` | `"<model>","aw2 <git> <date>","n/a","<FPGA>"`; no PCB revision is readable. FPGA is read back live: `AW2G v<image version>`, or `none` when no gateware answers. |
| `:SYSTem:UID?` | MCU 96-bit UID, 24 hex digits (stock bank 3 read 1). |
| `:SYSTem:USBMode SCPI\|HANTek` / `?` | USB personality (2FE3:0100 SCPI + shell, or 0483:2D42 Hantek); saved, applied by a cold reboot 100 ms after the reply. |
| `:SYSTem:STACks?` | Bench: one `"<thread>,<size>,<unused>"` text per thread stack (main, sysworkq, usbd, scpi_usb, ...), `isr`, and the last arena owner (`cal`, `can`); bytes, from the INIT_STACKS fill. Read by `scripts/stack_tour.py` (awto-2000#404). Works in both USB modes. |
| `:SYSTem:BATTery?` | `<level 0..4>,<charging 0\|1>`; the 5-bar gauge's top two bars both report 4. |
| `:CURSor:MODE OFF\|MANual` `[?]` | Cursors on the scope screen. |
| `:CURSor:MANual:SOURce CHAN1\|CHAN2` `[?]`, `:TYPE VOLTage\|TIME` `[?]` | Cursor channel and axis shown. |
| `:CURSor:MANual:CAY\|CBY <V>` `[?]`, `:CAX\|CBX <s>` `[?]` | Cursor A / B on each axis, at the shown scale (volts include probe, time includes trigger delay). 256 positions across the graticule; off the graticule gives -222. |
| `:CURSor:MANual:YDELta?` `XDELta?` `IXDELta?` | B - A in volts, B - A in seconds, 1 / XDELta (`9.9E37` if zero). |
| `:FPGA:IMAGe:BEGin CFG,<34800>,<crc32>` | Write the MachXO2 config flash (CFG sector only): erases at BEGin (about 1.2 s), DATA blocks are programmed as they arrive (no RAM buffer), END checks the received CRC32, reads the flash back, compares, then programs DONE. -222 wrong length, -230 CRC mismatch, -221 no BEGin; END never succeeds unverified. Host: awto-2000 `fpga_cfg_write.py` (1.7 s total, awto-2000#399). |
| `:FPGA:IMAGe:BEGin DIAG\|CAN,<length>,<crc32>` | The upload IS the open: stops acquisition, shows the mode's loading screen, then streams the image into the FPGA SRAM (no RAM buffer; CS stays low across DATA calls, idle limit CONFIG_AW2_FPGA_IMG_IDLE_MS). -222 length 0 / over CONFIG_AW2_FPGA_IMG_MAX, -221 a stream or the mode is already active. |
| `:FPGA:IMAGe:DATA #<block>` | Clocks bytes into the open stream, at most about 1,000 per line (SCPI input line 1,056 B). -222 more than begun, -221 no stream open (also after an idle abort). |
| `:FPGA:IMAGe:END` | Checks length and zlib CRC32 (-230), the FPGA's DONE and USERCODE (-240), then finishes the mode open before it returns. Any failure: SCPI error, REFRESH back to the scope image in config flash, mode closed. Shell equivalent: `fpga img begin <diag\|can> <len> <crc hex>`, `put <hex>` (100 B per line), `end`, `info`. |
| `:FPGA:IMAGe?` | `"DIAG"\|"CAN"\|"NONE",<length>,<crc32>`: the streamed image of the open mode. Host tool: awto-2000 `scripts/fpga_image_tool.py`. |
| `:CAN:OPEN` / `:CAN:CLOSe` | CAN mode (CONFIG_AW2_CAN_MODE, docs/hantek/fpga-can.md): same as Menu > CAN; open loads the uploaded CAN image (none held: error -241 at once) and parks the scope; close restores it. Returns after the state changed (limit 3 s). |
| `:CAN:STATus?` | `open,frames,ok,err,fpga_drop,ring_lost,rate,locked` (rate 0..3 = 1M 500k 250k 125k). `fpga_drop` = frames the FIFO could not store, `ring_lost` = frames overwritten before `:CAN:FRAMe?` read them. |
| `:CAN:RATe R1M\|R500K\|R250K\|R125K\|AUTO`, `:CAN:INPut DIFF\|CH1\|CH2` | Bit rate (AUTO scans, locks on a CRC-good frame); DIFF = CH1 CAN-H minus CH2 CAN-L. Input change resets the thresholds to the ISO 11898-2 values. |
| `:CAN:FRAMe?` | Next frame not yet read, candump style `(sec.usec) can0 123#1122` (`R<dlc>` for remote), error flags appended (`CRC FORM ACK STUF SHRT FD LONG`); empty string when none. |
| `:CAN:HEALth?` | Integers: rc (0 ok, -61 no edge), input, bit ns (-1), Vdiff rec / dom mV, common mode rec / dom mV, rise, fall, skew ns, overshoot H, undershoot L mV (-1 = not measured), then value mV and result (1 PASS, 2 FAIL) per check. Limits: docs/hantek/fpga-can.md. |
| `:CAN:FIND?` | Search input, polarity, levels, rate; replies `<rc>,"<what was found or seen>"` (rc 0 = frames decode). Up to about 18 s (6 input and polarity candidates x 4 rates x 700 ms). |

Channel queries before any setting since boot queue -230 "Data corrupt or stale" and reply `9.9E37`. The relays latch, so their power-up state is unknown. A setting made with the shell command `fpga afe` counts as known.

## Not yet

- Calibrated volts (per-range offset and gain), 1-2-5 sample rates on the aw2 gateware (decimation is powers of two only).
- DMM (Agilent 34401) dialect.
- USBTMC: Zephyr's class is device_next only (awto-2000#226).

## Testing

- Renode: start `hantek_emu.py --binary tmp/app_build/zephyr/zephyr.elf --fpga aw2 start`, then run `vendors/hantek/2d82/scripts/scpi_renode_check.py`. Both are in awto-2000.
- Hardware, over the USB port: `python3 -c "import serial; s=serial.Serial('/dev/ttyACM0'); s.write(b'*IDN?\n'); print(s.readline())"`. Not yet run.
