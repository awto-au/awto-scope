# 2D82AUTO — USB Protocol Testing

Reference doc for `vendors/hantek/2d82/scripts/hantek_test_protocol.py` and `vendors/hantek/2d82/scripts/hantek_adc_watch.py`.

## Physical setup

```
AWG output BNC ──T-piece──► CH1 BNC input
                         └──► multimeter (optional, for AWG amplitude verification)
```

## Packet format

- 10-byte bulk OUT packets: `[0x55][0x0a][bank][flag][cmd][d0][d1][d2][d3][d4]` (USB path uses `0x00` as byte 0).
- **Flag: `0x00` = set, `0x01` = read.** Reply `[1]` = length.
- Full command reference (every bank/flag/selector, replies, build provenance): [usb-protocol.md](usb-protocol.md).

| bank | flag | firmware handler | purpose |
|------|------|------|---------|
| 0 | 0 | `fw_usb_scope_param_cmd_dispatch` | scope set |
| 0 | 1 | `fw_usb_scope_cmd_dispatch` | scope read (single params, ReadAllSet, waveform) |
| 1 | 0 / 1 | `fw_dmm_mode_select_from_usb_cmd` / `fw_usb_dmm_status_pack` | DMM mode set / reading |
| 2 | 0 / 1 | `fw_usb_awg_write` / `fw_usb_awg_readback` | AWG set / readback |
| 3 | 0 / 1 | `fw_usb_cali_write_handler` / `fw_usb_cali_read_handler` | system, calibration |

## Scope control test notes (bank=0x00, flag=0x00)

Command table: [usb-protocol.md "Scope Control Commands"](usb-protocol.md#scope-control-commands-bank-0x00-flag-0x00--set). Test-relevant points:

- **Run/Stop is cmd 0x0c** (`[5]`: 0=stop, 1=run), not a channel selector (GH#62 resolved).
- **Gating is the run state**: while stopped, OnOff (0x00 / 0x06) writes only the display copy. There is no "sc_chansel first" requirement; the old rule is dropped.
- Coupling: `0`=AC, `1`=DC, `2`=GND.
- V/div: valid indices `0..9` (not 10).
- Position / trigger level: wire value = value + 100; read-back returns the wire value.
- TrigSlope has 3 values (0 rise, 1 fall, 2 both).
- 0x0d = waveform read-cursor reset (not YTFormat).
- 0x15 / 0x16 / 0x17 on flag 0: no-op (ZeroCali is not implemented on this build).
- 0x18: level + 100 plus `[6]`/`[7]` hysteresis below/above.
- 0x13 AutoSet blocks the endpoint during processing.
- Waveform capture: [usb-protocol.md "Waveform Data"](usb-protocol.md#waveform-data-cmd-0x16--scope_start_recv); 0x16 stops the scope on its first call and re-arms when the window is read.

## ReadAllSet (select 0x15, flag=0x01)

25-byte reply, payload `[4..24]`. Layout: [usb-protocol.md "ReadAllSet Response Layout"](usb-protocol.md#readallset-response-layout-bank-0-read-selector-0x15). Notes for the test script:
- p[12] = **running** (Run/Stop), not "chansel" (`read_allset()` in the test script mislabels it; fix label).
- p[13] = init_flag; p[14] = timebase; p[15..16] = hpos int16.

## Volt/div index table

Valid indices 0..9 = 10 mV .. 10 V in 1-2-5 steps; table in [usb-protocol.md](usb-protocol.md#channel-indexed-commands-cmd--channel-x-6--offset). The table previously here (2 mV..5 V, 11 entries) did not match the firmware.

## AWG commands (bank=0x02, flag=0x00)

Selector map, encodings and readback: [usb-protocol.md "AWG / DDS Commands"](usb-protocol.md#awg--dds-commands-bank-0x02). Test-relevant points:
- Type: `0`=square, `1`=ramp, `2`=sine, `3`=trapezoid, `4..7`=arb1..4 (the older 0..10 type list here was wrong).
- Amplitude has no sign byte; offset has (`[7]`=1 negative).
- Duties are u8 percent in `[5]`.
- Send TYPE last; `0x08` = output enable.

## Device info queries (bank=0x03, flag=0x01)

Selectors, reply formats and build notes: [usb-protocol.md "System / Calibration Read"](usb-protocol.md#system--calibration-read-bank-0x03-flag-0x01). Replies are not fixed 64 B: length is `[1]`.

## ADC encoding

Offset-binary: `0x80` = 0V, `0x00` = -FS, `0xFF` = +FS.

Waveform capture: Scope.exe reads 1200-sample windows (19 x 64 B packets); the "105 x 64 B = 6720 B, address `0x10b0` / count `0x0960`" figure here earlier was not verified live (see usb-protocol.md "Waveform Data").

## Mode switch (bank=0x03, set cmd=0x00)

`[5]`: `0`=scope, `1`=DMM, `2`=AWG; switches the active UI screen.

## Outstanding / open questions

| issue | topic |
|-------|-------|
| #62 | resolved: cmd 0x0c is Run/Stop (see usb-protocol.md) |
| #30 | 74HC595 output bit -> relay assignment not yet mapped |
| #43 | 74HC595 Q-output -> relay/AFE wiring needs board trace |
| #48 | Timebase divisor table at flash 0x080116a0 not yet extracted |
| #49 | REG 0x17 trigger source bits not fully decoded |
| #56 | Timebase divisor sweep + EDGE_POL polarity + trig_level encoding |
| #254 | read selector 0x0d `init_flag` meaning; bank 3 write 0x0a (`dsoFactorySetup`) effect |
| - | `read_allset()` in test script labels p[12] "chansel": correct name is `running` |

## Scripts

### `vendors/hantek/2d82/scripts/hantek_test_protocol.py`

Exhaustive round-trip test suite. 63 tests, all PASSED as of 2026-06-23.

```
python3 vendors/hantek/2d82/scripts/hantek_test_protocol.py
python3 vendors/hantek/2d82/scripts/hantek_test_protocol.py --no-init      # skip init_scope
python3 vendors/hantek/2d82/scripts/hantek_test_protocol.py --skip-capture # skip waveform capture
```

Log: `tmp/hantek_test_protocol.log`

### `vendors/hantek/2d82/scripts/hantek_adc_watch.py`

Cycles through volt/div, coupling, and BW limit settings every 3 seconds. Each `SEND` line in the log has an exact timestamp — listen for relay clicks and match them to the log to determine which USB command triggers which relay.

```
python3 vendors/hantek/2d82/scripts/hantek_adc_watch.py
python3 vendors/hantek/2d82/scripts/hantek_adc_watch.py --interval 5.0
python3 vendors/hantek/2d82/scripts/hantek_adc_watch.py --kill
```

Log: `tmp/hantek_adc_watch.log` (SEND lines only)

Sequence: CH0 volt/div × 11 → CH0 couple × 3 → CH0 BWlimit × 2 → timebase sweep per volt step → same for CH1. ~230 steps at 3s = ~11 minutes.
