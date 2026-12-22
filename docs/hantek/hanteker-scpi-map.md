# hanteker functions and the SCPI command for each

- hanteker 0.5 CLI (`hanteker_cli`) over the stock bulk protocol, against our `hantek_proto.c`, with the SCPI command that does the same (awto-2000#375).
- Bench check over CDC: `scripts/scpi_hanteker_map_bench.py` in awto-2000 (set by SCPI, read back by SCPI); results in `bench/results/scpi_hanteker_map_bench/`.
- Status: existing = SCPI already did it; added = new in this change; gap = no SCPI command, reason given.

| hanteker function | stock cmd (bank/flag/cmd) | SCPI | Status |
|---|---|---|---|
| `device --start` / `--stop` | 0 set `0x0c` | `:RUN` / `:STOP` | existing |
| `device --mode scope\|dmm\|awg` | 3 set `0x00` | none | gap: our Hantek path only stores the value (no screen switch), so SCPI has nothing to match; DMM/AWG are driven directly (`DMM:FUNCtion`, `:SOURce:*`) |
| `scope --time-scale` | 0 set `0x0e` | `:TIMebase:SCALe` | existing |
| `scope --time-offset` | 0 set `0x0f` | `:TIMebase:OFFSet` | existing |
| `scope --trigger-source` | 0 set `0x10` | `:TRIGger:EDGe:SOURce` | existing |
| `scope --trigger-slope` | 0 set `0x11` | `:TRIGger:EDGe:SLOPe` | existing |
| `scope --trigger-mode` | 0 set `0x12` | `:TRIGger:SWEep` | existing |
| `scope --trigger-level` | 0 set `0x14`, `0x18` | `:TRIGger:EDGe:LEVel` | existing |
| `scope` autoset (CLI `-f` path, Scope.exe) | 0 set `0x13` | `:AUToscale` | existing |
| `channel --enable/--disable` | 0 set `0x00` / `0x06` | `:CHANnel<n>:DISPlay` | existing |
| `channel --coupling` | 0 set `0x01` / `0x07` | `:CHANnel<n>:COUPling` | existing |
| `channel --probe` | 0 set `0x02` / `0x08` | `:CHANnel<n>:PROBe` | existing |
| `channel --scale` | 0 set `0x03` / `0x09` | `:CHANnel<n>:SCALe` | existing |
| `channel --enable/--disable-bandwidth-limit` | 0 set `0x04` / `0x0a` | `:CHANnel<n>:BWLimit` | existing |
| `channel --offset` | 0 set `0x05` / `0x0b` | `:CHANnel<n>:OFFSet` | existing |
| `capture` 1 channel, up to 6144 | 0 read `0x16` | `:WAVeform:MODE RAW`, `:WAVeform:DATA?` | existing (CH1 or CH2; both channels on: only the source channel's ring bytes, half the points at twice xinc, awto-2000#392) |
| `capture` 2 channels, up to 3072 each | 0 read `0x16`, `0x17` | `:WAVeform:SOURce CHAN2`, `:WAVeform:DATA?` | existing (256 samples per channel; deeper two-channel capture waits for #338) |
| `awg --type` | 2 set `0x00` | `:SOURce:FUNCtion` (SQU RAMP SIN TRAP ARB1-4) | existing |
| `awg --frequency` | 2 set `0x01` | `:SOURce:FREQuency` | existing |
| `awg --amplitude` | 2 set `0x02` | `:SOURce:VOLTage` (Vpp = 2 x hanteker peak) | existing |
| `awg --offset` | 2 set `0x03` | `:SOURce:VOLTage:OFFSet` | existing |
| `awg --duty-square` | 2 set `0x04` | `:SOURce:FUNCtion:SQUare:DCYCle` | existing |
| `awg --duty-ramp` | 2 set `0x05` | `:SOURce:FUNCtion:RAMP:SYMMetry` | existing |
| `awg --duty-trap-rise/high/low` | 2 set `0x06` | `:SOURce:FUNCtion:TRAPezoid:RISE\|HIGH\|FALL` | existing |
| `awg --start` / `--stop` | 2 set `0x07`... output flag | `:OUTPut ON\|OFF` | existing |
| arb upload (Scope.exe) | 2 set `7` | `:SOURce:ARB<n>:DATA` (RAM only) | existing |
| `print` (model, serial, version) | 3 read `9`, `0x0a`, `0x0c` | `*IDN?`, `:SYSTem:SERial?`, `:SYSTem:INFO?` | existing |
| `print` UID | 3 read `1` | `:SYSTem:UID?` | added |
| settings reads (all `0 read`) | 0 read `0x00`-`0x15` | the matching `?` of each set above | existing |
| DMM mode set / read (Scope.exe) | 1 set, 1 read | `DMM:FUNCtion`, `DMM:MEASure?` | existing |

Stock commands without a hanteker function, not covered by SCPI:

| Stock cmd | Reason |
|---|---|
| 0 set `0x0d` cursor reset | Wire framing of the chunked wave read; `:WAVeform:DATA?` returns the whole record |
| 3 set `0x05` remote on, 3 read `6` remote keys | Scope.exe remote keypad mirror; SCPI has no key stream |
| 3 set `2`-`4` FPGA reprogram, `6`-`0x0c` cal and name-table writes, factory setup | Refused in the Hantek path; SCPI has `:CALibrate:*` and `:SYSTem:SERial` for the supported parts |
| 3 read `0x0b` cal table | No API; `:CALibrate:SHOW?` gives the stored record as text |
