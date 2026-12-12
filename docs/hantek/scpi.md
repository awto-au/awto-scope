# SCPI remote control

The aw2 firmware speaks SCPI text. The commands are IEEE 488.2 common commands plus a subset of the Rigol DS1000Z command set.

- Parser: [j123b567/scpi-parser](https://github.com/j123b567/scpi-parser), BSD-2, vendored in `code/third_party/scpi-parser/`.
- Commands: `code/app/src/remote/scpi_cmds.c`. Transports: `code/app/src/remote/scpi_port.c`.
- Decision record: awto-2000#226 (SCPI over CDC ACM now; USBTMC later on the same parser).

## Transports

| Transport | How | Notes |
|---|---|---|
| USB CDC ACM | `/dev/ttyACM*`, any baud, lines end in `\n` | The only CDC port. `usb_diag` is off because it would share `cdc_acm_uart0`. Not yet tested on hardware. |
| UART shell | `scpi <line>` on USART1 | Same parser, separate error queue. Binary bytes print as `\xNN`. This is how Renode tests it (Renode has no USB). |

- Replies end in `\r\n` (the scpi-parser default).
- Separate commands with `;`.

## Units before calibration

- Vertical values are **ADC codes** (0..255; 0x80 is about the input zero). Volts need the AFE calibration.
- Horizontal values are **samples**. Seconds need the sample clock and timebase (awto-2000#227).
- Rigol tools read these numbers as volts and seconds. Until calibration exists, scale them in the host script.
- When a measurement is not available, the reply is `9.9E37` (Rigol's convention).

## Commands

| Command | Reply / effect |
|---|---|
| `*IDN?` | `awto,2D82AUTO,0,aw2-<ver>` |
| `*RST` | Trigger set to level 128, rising edge, acquisition running. Front-end relays are not changed. |
| `*TST?` | `0` if the FPGA answered at boot, else `1` |
| `*CLS` `*ESE[?]` `*ESR?` `*OPC[?]` `*SRE[?]` `*STB?` `*WAI` | IEEE 488.2 (library) |
| `SYSTem:ERRor[:NEXT]?` `SYSTem:ERRor:COUNt?` `SYSTem:VERSion?` | SCPI-99 (library) |
| `STATus:QUEStionable[:EVENt]?` `:ENABle[?]` `STATus:PRESet` | SCPI-99 (library) |
| `:RUN` / `:STOP` | Start or stop acquisition. Each reading command takes the newest frame and requests the next one. |
| `:TRIGger:EDGe:SLOPe POSitive\|NEGative\|RFALl` `[?]` | FPGA trigger edge |
| `:CHANnel<1\|2>:SCALe <V>` `[?]` | Rounded up to the next OEM step (10 mV..10 V, 1-2-5). Above 10 V gives -222. |
| `:CHANnel<n>:COUPling AC\|DC\|GND` `[?]` | GND keeps the AC/DC relay where it was |
| `:CHANnel<n>:BWLimit 20M\|OFF` `[?]` | `20M` is Rigol's token. The 2D82 filter corner has not been measured. |
| `:WAVeform:SOURce CHAN1` `[?]` | CH1 only: the capture ring holds one channel |
| `:WAVeform:FORMat BYTE` `[?]` | BYTE only |
| `:WAVeform:POINts?` | `256` |
| `:WAVeform:DATA?` | IEEE 488.2 block `#3256` + 256 codes, oldest first, trigger at sample 128 |
| `:MEASure:ITEM? <item>[,CHAN1]` | `VMAX VMIN VPP VAVG VRMS` (codes), `PERiod RTIMe FTIMe` (samples), `FREQuency` (1/sample), `PDUTy` (0..1). VRMS is AC RMS about the mean. |

Channel queries before any setting since boot return -230 "Data corrupt or stale". The relays latch, so their power-up state is unknown. A setting made with the shell command `fpga afe` counts as known.

## Not yet

- `:TRIGger:EDGe:LEVel`, `:TIMebase:*` and `:WAVeform:PREamble?`: these need volts and seconds.
- `:SINGle`, `:TRIGger:STATus?`, CH2 capture, DMM (Agilent 34401) and AWG (Rigol DG) dialects.
- USBTMC: Zephyr's class is device_next only (awto-2000#226).

## Testing

- Renode: start `hantek_emu.py --binary tmp/app_build/zephyr/zephyr.elf --fpga aw2 start`, then run `vendors/hantek/2d82/scripts/scpi_renode_check.py`. Both are in awto-2000.
- Hardware, over the USB port: `python3 -c "import serial; s=serial.Serial('/dev/ttyACM0'); s.write(b'*IDN?\n'); print(s.readline())"`. Not yet run.
