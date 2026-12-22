# 2000-series — PC↔Device USB Protocol

Sources: static analysis of `HTHardDll.dll` (v2021-08-17, 92 KB, PE32 i386, image base `0x10000000`)
and `Scope.exe` (v2021-08-17, 3.8 MB). Raw disassembly in `tmp/HTHardDll-disasm.txt`.  
Live LAN capture: `tmp/hantek_bridge.log` (2026-06-22, via `vendors/hantek/2d82/scripts/hantek_usb_tcp_bridge.py`).  
Cross-reference: [lucaoli/Hantek](https://github.com/lucaoli/Hantek) (same VID/PID, Linux driver, same packet format).  
Cross-reference: [hkoosha/hanteker](https://github.com/hkoosha/hanteker) (Rust client, same VID:PID
`0x0483:0x2d42`) — independently confirms `IDX=0x00`, `BOH=0x0A`, `AWG_VAL_TYPE_SIN=0x02`, and
distinguishes `TriggerSweep` NORMAL(1)/SINGLE(2) as separate values (see `trigger.md`).  
Cross-reference: MCU↔FPGA SPI protocol — the firmware side of every USB command.

**This document is the OLD/vendor protocol** (RE'd from the existing Hantek firmware/app, for
interoperability and RE reference). For the **NEW clean-room Zephyr firmware's** protocol design
— a fresh, Fluke/SCPI-inspired, streaming-first replacement, not compatible with this one — see
[`../firmware/usb-protocol-design.md`](usb-protocol-design.md).

---

## aw2 firmware implementation (USB personality `hantek`)

Code: `code/a2k_board/src/usb_scope.c` (transport), `code/app/src/remote/hantek_proto.c` (dispatch), `code/lib/src/proto/hantek.c` (parse/pack, host-tested).

**Transport**
- One image, two USB modes, chosen at boot from a UFM record (`UFM_ID_USB_MODE`, 1 byte). Set in Menu > USB mode, or shell `usbmode scpi|hantek` (saves and reboots). The menu change applies at the next boot.
- `scpi` (default): `0x2FE3:0x0100`, SCPI CDC if00, console CDC if02. By-id names unchanged.
- `hantek`: `0x0483:0x2D42`. Interface 0 = vendor class (`0xFF`), bulk OUT `0x02`, bulk IN `0x81`, MPS 64. A spare 8 B bulk OUT `0x01` is declared first so first-free assignment lands the real OUT on `0x02`. SCPI CDC ACM is interface 1-2 (by-id `-if01`). The console CDC port is not registered; shell and logs stay on USART1.
- Packet memory (udc_stm32, 512 B): btable 64 + EP0 128 = 192. scpi: 2 CDC ports x 144 (INT 16, OUT 64, IN 64) = 480. hantek: spare 8 + OUT 64 + IN 64 = 136, one CDC 144, total 472. A 64 B spare OUT would make 528 and fail SET_CONFIGURATION.
- One command in flight: the OUT endpoint is re-armed after the reply. Handler runs on the system workqueue. A reply packet the host does not take within 100 ms is dropped and logged.
- Host tools claim the first interface that opens (hanteker), so the vendor interface is first. The stock Windows driver binds by device VID/PID and may not bind a composite device.

**Command coverage** (`applied` = drives the instrument, `stored` = kept and read back, `refused` = logged, no effect)

| Bank / cmd | State |
|---|---|
| 0 set: run/stop `0x0c`, cursor reset `0x0d`, timebase `0x0e`, trigger level `0x14`/`0x18`, slope `0x11` | applied (`0x18` band bytes ignored) |
| 0 set: channel on/coupling/probe/BW/V/div/position, hpos `0x0f` (150 = centre, 25 per div), source `0x10`, sweep `0x12`, autoset `0x13` | applied via scope_cfg / scope_autoset |
| 0 read `0x00`-`0x14`, `0x15`, `0x16`, `0x17` | served; run, timebase and trigger are read live |
| 1 set mode 0-10, 1 read status | applied / served |
| 2 set type/freq/amp/offset/duty/trapezoid/output | applied via the awg API (all 8 types) |
| 2 set arb upload `7` | scaled with the current amplitude/offset, streamed into the FPGA table (#403) |
| 2 read tags 0-6 | served from the stored set; tag 6 returns the fall fraction (stock returns low) |
| 3 set `0` function, `5` remote | stored (no UI switch) |
| 3 set `1`, `0x0d` | ignored, as stock |
| 3 set `2`-`4` FPGA reprogram, `6`-`0x0c`, `0x0e`/`0x0f` cal, serial, name table, factory setup | refused |
| 3 read `0` function, `1` UID, `6` keys, `9` serial, `0x0a` version (`aw2-<git describe>`), `0x0c` gateware image version read over SPI (no reply if none answers) | served |
| 3 read `7` AWG present | no reply while the AWG is not determined (image version < 10 or the STATUS read failed) |
| 3 read `0x0b` cal table | no reply data (stale re-send, as for a bad band) |
| bank > 3, flag > 1 | ignored |

**Where aw2 differs from stock**
- Arb upload (bank 2 cmd 7): 512 samples scaled and streamed into the FPGA table, no copy kept; stock also writes flash; ours never does (#310, #403). The upload selects ARB<slot>. Amplitude/offset changes on the loaded arb and AWG_TYPE for another arb are refused (counted as refused, logged "upload from PC"): send amplitude/offset before the data.
- Hpos maps to scope_cfg as `(150 - value) * 2` in 1/50 div, clamped to +-250.
- Unhandled reads re-send the previous reply; with none sent yet, nothing.
- `0x16` data: both channels interleaved (CH1 first) when both enabled; total = `[5:7] + [7:9]` bytes, at most 6144, 64 per request. Capture depth is 256 samples per channel: windows up to 256 samples per channel are the centre slice; a larger window ends at the record (256 or 512 B), nothing is repeated. When that is a multiple of 64, the request after the last full packet is answered with a zero length packet. A window that is not larger than the cursor restarts at 0 (stock underflows). First call stops the scope, the last restarts it. An enabled channel without a capture, or no capture newer than the request while running, gives the 12 byte not-ready reply (never 0 V).
- Scope and AWG reads (`0x00`-`0x15`, bank 2 tags) report the live scope / AWG state; a rejected or clamped value is not echoed. Trigger source above 1 (EXT) is ignored.
- `0x17`: one request streams CH1 then CH2 (enabled channels, 256 B each) in 64 B packets, then a zero length packet when the total is a multiple of 64. An enabled channel without a capture gives the 1 byte reply.
- Bank 3 read `7`: bit 0 only (no OR with 2), side effect of switching the AWG off is not reproduced.
- Bank 3 read `9`: serial from the unit UFM, 39 B reply as stock.
- Remote keys: the keypad hands key codes to `hantek_proto_key()` while remote control is on; queue is 16 deep.
- DMM overload: last digit `'L'`, other digits as decoded; not verified against stock.

---

## Device Identification

| Field | Value |
|-------|-------|
| USB VID | `0x0483` — STMicroelectronics |
| USB PID | `0x2D42` — Hantek 2D42 |
| Windows HW ID | `vid_0483&pid_2d42` |
| Driver | `Hantek2D42.sys` (custom Cypress-derived KMD; x86/x64/IA64 in `Driver/`) |
| Bulk EP OUT | `0x02` |
| Bulk EP IN | `0x81` |

DFU (firmware update) mode uses a separate ST standard DFU stack: `STDFU.dll` + `STDFUPRT.dll`.

---

## Transport

`HTHardDll.dll` opens the device via Win32 `CreateFileA` + `ReadFile`/`WriteFile` through
`Hantek2D42.sys` (Cypress EZ-USB derived, NOT WinUSB). Two transports selected by `_dsoHTConnectType@12`:

| Transport | Notes |
|-----------|-------|
| USB bulk | Wrappers at `0x10002060` (write) / `0x10002020` (read) |
| TCP/IP (LAN) | `socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)` inside `HTHardDll.dll`; same 10-byte packet format |

**LAN connection model** (confirmed from live capture 2026-06-22):
- Scope.exe is the TCP **client** — it connects out to the configured device IP:port
- Default IP `192.168.1.1`, port `8899` (stored in `%APPDATA%\HTK-DSO\lan.set`)
- On the test machine `192.168.1.1` is a loopback alias → Scope.exe connects to `vendors/hantek/2d82/scripts/hantek_usb_tcp_bridge.py`
- Click **Connect** manually; *Search LAN device* sends UDP broadcast (bridge does not respond to it)

**`HTLANDll.dll`** — separate DLL with a higher-level API (`dsoLANSetCHAndTrigger`, `dsoLANGetData`, etc.)
that does **not** use the 10-byte format. Likely targets a different 2xx2 variant; the 2D82AUTO uses `HTHardDll.dll` exclusively.

**Sigrok:** the 2D82AUTO is not in libsigrok. `hantek-dso` covers DSO-2090/5200A (Cypress FX2, VID `0x04b4`/`0x04b5`, completely different). This doc is the basis for a new sigrok driver.

---

## Packet Format

Every command is a fixed **10-byte** bulk OUT packet (exceptions: bank 3 cmd 4 and AWG cmd 7 use 64 B):

```
[0]   0x00 / 0x55    transport tag: 0x00=USB path, 0x55=LAN/TCP path
[1]   0x0a / 0x25    packet type:   0x0a=standard (10 B), 0x25=extended (serial number query only)
[2]   bank           0=scope, 1=DMM, 2=AWG, 3=system/calibration
[3]   flag           0x00=SET (write), 0x01=READ (device sends a reply)
[4]   cmd            opcode / selector (meaning depends on bank [2] and flag [3])
[5]   data[0]        payload LSB, or 0x00
[6]   data[1]        payload byte 1, or 0x00
[7]   data[2]        payload byte 2 (TriggerHPos, AWG offset sign, trapezoid), or 0x00
[8]   0x00           padding
[9]   0x00           padding
```

**Flag byte [3]** (`fw_usb_cmd_parser`, build 20210818):
- `0x00` = set/write: firmware applies the command. Most set commands send no reply.
- `0x01` = read: firmware replies on the IN endpoint.
- Corrects earlier notes that had `0x01` = "write-only" (inverted). HTHardDll's internal send helper (below) uses its own `flag` argument with the opposite sense of the wire byte.
- Parser runs only when the ready flag is set; afterwards it clears it and re-arms the OUT endpoint.
- Bank > 3 or flag > 1: ignored, no reply (host times out).
- Selector with no handler: no new reply; `fw_usb_ep_init` resends the previous reply (stale data). Per-bank "unhandled" rules below.

**Response frame** (USB IN): `55 <len> <bank> <cmd> <payload...>`
- `[0]` = `0x55`
- `[1]` = reply length: seen values 5, 6, 7, 0x0b, 0x10, 0x18, 0x19, 0x27, 0x2d (not a constant marker)
- `[2]` = bank echo, `[3]` = cmd/selector echo (bank 3: reply tag, see read table)
- `[4:]` = payload (variable length, terminated by short USB bulk packet)
- Short scope reads: `55 05 00 sel val`.

**Build provenance** used in this doc:
- Firmware-side facts (dispatch, selector maps) = decompiled stock build **20210818** (`decompiled_named.c`, function names cited).
- Live captures and the bench unit = build **2021090901** (version string read via bank 3 read 0x0a).
- Where the two might differ it is stated per item.

---

## Scope Control Commands (bank `0x00`, flag `0x00` = set)

Dispatcher: `fw_usb_scope_param_cmd_dispatch`.
- Every value is one byte in `[5]` unless stated. Firmware reads only `[5]`: earlier "LE uint16" for 0x0e / 0x10 / 0x11 / 0x12 is harmless (high byte ignored).
- `cmd >= 0x19`: ignored, no reply.
- No set command sends a reply (AutoSet blocks the endpoint until done).

### Channel-indexed commands (`cmd = channel x 6 + offset`)

CH1: cmds `0x00-0x05`; CH2: cmds `0x06-0x0b`.

| Offset | DLL export | data[5] meaning | Firmware behaviour |
|--------|-----------|-----------------|--------------------|
| `+0` | `dsoHTSetCHOnOff` | `0`=off, `1`=on | Run state `running==1`: writes `chN_on_flag` and applies. Stopped: writes only the display copy `chN_dispcopy_on`. Then reapplies display mode, timebase, offsets, trigger. |
| `+1` | `dsoHTSetCHCouple` | **`0`=AC, `1`=DC, `2`=GND** | 0 clears front-end bit4, 1 sets it; 2 changes no relay (`fw_apply_chN_coupling`). |
| `+2` | `dsoHTSetCHProbe` | `0`=1x, `1`=10x, `2`=100x, `3`=1000x | Display and scale only; no hardware apply. |
| `+3` | `dsoHTSetCHBWLimit` | `0`=off, `1`=20 MHz limit | `fw_apply_chN_bandwidth_limit` |
| `+4` | `dsoHTSetCHVolt` | V/div step `0..9` (table below) | `fw_apply_ch_frontend`. Valid range 0..9 (not 10). |
| `+5` | `dsoHTSetCHPos` | position + 100 (offset-binary `0..200`) | Stored as `[5]-100`. If this channel is the trigger source, the trigger level moves with it (`fw_apply_trigger_band`). Read-back returns `[5]` unchanged. |

> **Coupling wire order = DLL order**: wire `0`=AC, `1`=DC, `2`=GND, same as the `dsoHTSetCHCouple` API. Earlier text claiming 0=DC/1=AC (wire-swapped vs API) was wrong (audit of `fw_apply_chN_coupling`; matches hanteker).
> **No "chansel" gating**: cmds 0x00-0x03 / 0x06-0x09 are gated only by the run state (cmd 0x0c), as the OnOff row says. Earlier "requires sc_chansel(1) first" rule dropped.

**V/div index table** (valid 0..9):

| Index | V/div | FPGA REG 0x00/0x01 |
|-------|-------|---------------------|
| `0x00` | 10 mV | `0x81` |
| `0x01` | 20 mV | |
| `0x02` | 50 mV | |
| `0x03` | 100 mV | |
| `0x04` | 200 mV | |
| `0x05` | 500 mV | |
| `0x06` | 1 V | |
| `0x07` | 2 V | |
| `0x08` | 5 V | |
| `0x09` | 10 V | `0x68` |

### Global commands (fixed `cmd`)

| `cmd` | DLL export / name | data | Notes |
|-------|-----------|------|-------|
| `0x0c` | `SCOPE_START_STOP` (hanteker) | `[5]`: `0`=stop, `1`=run | **Run/Stop.** Writes `[5]` to `running`, then `fw_scope_apply_all(running)`. ReadAllSet payload `[12]` is this byte. Vendor app never sends it (413 OUT commands, zero hits). An explicit stop->start toggle does NOT fix the NORMAL-mode trigger issue (see `trigger.md`). Not yet re-verified safe for general use in this suite's own code. Earlier "ChanSel / NOT RunStop" labels (GH#62) were wrong. |
| `0x0d` | `sc_rewind` (DLL name `dsoHTSetYTFormat` is wrong) | none | Resets the waveform read cursor (`*g_usb_rx_buf_ptr = 0`). Restarts the cmd 0x16 readout from the start of the buffer. Not a YT/XY/Roll display-format command. |
| `0x0e` | `dsoHTSetTimeDiv` | `[5]`: timebase index `0x00`..`0x21` | `0x00`=5 ns ... `0x21`=500 s. Index >= `0x16` while running switches acquisition to FAST mode (unless INTERLEAVE). |
| `0x0f` | `dsoHTSetTriggerHPos` | 3 bytes, see below | Trigger horizontal position. |
| `0x10` | `dsoHTSetTriggerSource` | `[5]`: `0`=CH1, `1`=CH2 (`2`=EXT per DLL, unverified in firmware) | Also re-applies sweep and trigger coupling. |
| `0x11` | `dsoHTSetTriggerSlope` | `[5]`: `0`=rising, `1`=falling, `2`=both | |
| `0x12` | `dsoHTSetTriggerSweep` | `[5]`: `0`=AUTO, `1`=NORMAL, `2`=SINGLE | Via `fw_apply_trigger_polarity`. `1` doesn't reliably trigger; use `2` for one-shot capture. See `vendors/hantek/2d82/docs/hardware/trigger.md`. |
| `0x13` | `dsoHTScopeAutoSet` | `[5]`=`0x00` | `fw_scope_autoset`; blocks until done. |
| `0x14` | `dsoHTSetTriggerVPos` | `[5]` = level + 100 | Level = `[5]-100`, 25 units/div. Fixed cmd, no channel multiplier. |
| `0x15` / `0x16` / `0x17` | `dsoHTReadAllSet` / `SCOPE_START_RECV` / `dsoHTScopeZeroCali` | - | **Set side (flag 0): no branch matches, no-op, no reply.** Live-tested on build 2021090901: no error, no state change (2026-07-13). These opcodes are read-side only (flag 1, below). hanteker's "0x17 = self-calibration" does not apply to this build. |
| `0x18` | `AltTrigVPos` | `[5]` = level + 100, `[6]` = hysteresis band below, `[7]` = band above | Level as 0x14, plus `fw_trigger_band_set_raw([6],[7])`. |
| `>= 0x19` | - | - | Ignored. |

**TriggerHPos encoding (cmd 0x0f, 3 bytes):**
```
data[5:7] = abs(hpos_raw) x 3   (LE uint16)
data[7]   = 0x01 if hpos_raw < 0, else 0x00
```
(hanteker sends a u32 of 0..300 with 150 = centre; firmware init uses `0x96` = 150.)

**`dsoHTSetCHPos`** sends **two** consecutive packets with the same cmd byte: coarse + fine position.

---

## Scope Read Commands (bank `0x00`, flag `0x01` = read)

Dispatcher: `fw_usb_scope_cmd_dispatch`. Selector = `[4]`.

**Single-parameter reads (`0x00..0x14`):** short reply `55 05 00 sel val`.

| sel | Reply value |
|-----|-------------|
| `0x00..0x04`, `0x06..0x0a` | the matching channel setting (same numbering as the set cmds) |
| `0x05` / `0x0b` | position + 100 |
| `0x0c` | `running` |
| `0x0d` | `trig_params.init_flag`; field meaning unknown, no USB write sets it. **Open.** |
| `0x0e` | timebase index |
| `0x0f` | 7-byte reply (`[1]`=6, tx_len 7): `[4..5]` = absolute value of hpos, `[6]` = sign (1 = negative) |
| `0x10` / `0x11` / `0x12` | trigger source / slope / sweep |
| `0x13` | **no reply** (host times out) |
| `0x14` | trigger level + 100 |
| `0x15` | ReadAllSet, 25-byte reply (below) |
| `0x16` | windowed waveform transfer (below) |
| `0x17` | raw ring dump (below) |
| `>= 0x18` | **no reply** (host times out) |

- Single reads are cheaper than ReadAllSet when one value is wanted.
- hanteker implements only `0x15` / `0x16` for reads.

## System / Calibration Read (bank `0x03`, flag `0x01`)

Handler: `fw_usb_cali_read_handler`. Selector = `[4]`. Scope.exe sends 0x07, 0x09, 0x0a, 0x0c at session start before the init burst.

| `[4]` | Reply (build 20210818) | `[1]` len |
|-------|-------|-----------|
| `0x00` | `.. 03 00 ui_mode`: current function (0=scope, 1=DMM, 2=AWG) | 5 |
| `0x01` | device UID: 3 x u32 big-endian at `[4..15]` | 0x10 |
| `0x06` | key queue: `[3]`=2, key codes from `[4]` up to a terminating 0, then the queue count resets. 64-byte reply. Fills only while remote control is on (bank 3 write 5). | - |
| `0x07` | AWG present: firmware disables AWG output, reads FPGA status; `[3]`=3, `[4]` = bit0 present, **ORed with 2** | 5 |
| `0x09` | serial number, 32 bytes ASCII | 0x27 |
| `0x0a` | firmware version string, 20 bytes ASCII | 0x18 |
| `0x0b` | calibration table by band, see below | 0x2d |
| `0x0c` | FPGA ident `g_fpga_ident_buf[6]` at `[4]` ("HW version") | 5 |
| `0x02..0x05`, `0x08`, `>= 0x0d` | no case: no new reply, stale resend | - |

**Selector 0x0b, calibration table read:**
- Request `[5]` = band 1..6; band 0 or > 6 returns stale data.
- Reply: `[4]` = `0xf0`, then 2 channels x 10 V/div steps x low 16 bits (LE) at `[5 + ch*20 + step*2]`; only the low 16 bits of each int32 DAC code.
- Bands (debug strings `bias_up0/up1/dn0/dn1/z0/z1`; same bands as bank 3 write 0x0b):

| Band | Table offset | Meaning |
|------|--------------|---------|
| 1 | `+0xa0` | +100-count offset DAC code, single-channel mode |
| 2 | `+0xf0` | +100-count code, dual-channel mode |
| 3 | `+0x140` | -100-count code, single |
| 4 | `+0x190` | -100-count code, dual |
| 5 | `+0x00` | zero code, single |
| 6 | `+0x50` | zero code, dual |

- Older "AC_low / AC_mid / AC_hi1 / AC_hi2 / DC_1x / DC_10x" band names are wrong. Table layout: [firmware-calibration.md](firmware-calibration.md).
- Lets a user back up the DAC cal over USB without SWD.

**Selector 0x07 build note:** the live capture below (build 2021090901) shows `[4]=01`, so the OR-with-2 seen in 20210818 may be specific to that build. Check on the unit. hanteker's `read_has_generator` rejects `[4] > 1`, which fails only if the OR shows up.

**Live capture (build 2021090901, 2026-06-22):**

| cmd[4] | byte[1] | Request (hex) | Response (hex) | Decoded |
|--------|---------|---------------|----------------|---------|
| `0x07` | `0x0a` | `55 0a 03 01 07 00 00 00 00 00` | `00 00 03 03 01` (5 B) | AWG present: `[3]`=3, `[4]`=1 (no header `0x55`; format differs) |
| `0x09` | `0x25` | `55 25 03 01 09 00 00 00 00 00` | `55 19 03 09 <ascii>` (39 B) | Serial number: `"CN<digits>-70"` (ASCII, NUL-padded) |
| `0x0a` | `0x0a` | `55 0a 03 01 0a 00 00 00 00 00` | `55 19 03 0a <ascii>` (24 B) | Firmware version: `"2021090901"` (2021-09-09 rev 01) |
| `0x0c` | `0x0a` | `55 0a 03 01 0c 00 00 00 00 00` | `55 19 03 0c 07` (5 B) | HW version: `7` |

- The `0x25` in byte[1] of the serial query signals an extended response.
- The replies show `[1]`=0x19 for the 24-39 B replies in the capture vs 0x18 / 0x27 from the C; the capture value is as seen on the wire, not reconciled.

---

## FPGA Reprogram Sequence (bank `0x03`, cmd `0x02`/`0x03`/`0x04`)

Sent only by `dsoUpdateFPGA` (`HTHardDll.dll` export, gated behind a magic-tagged caller argument —
see [app.md](app.md) "FPGA Update" for the full app-side trace). Full byte-level trace done
2026-07-13 by static disassembly of `HTHardDll.dll`; cross-referenced against the firmware-side
`fw_usb_cali_write_handler` sub-commands already documented in `vendors/hantek/2d82/ghidra/ghidra_names_2d82.tsv`
— confirmed exact match, no discrepancies.

**STEP 1/2 — two standard 10-byte header packets, no payload:**
```
55/00 0a 03 00 02 00 00 00 00 00   cmd=2: begin-config ack (firmware sets a flag only)
55/00 0a 03 00 03 00 00 00 00 00   cmd=3: ISC enable + erase (firmware runs MachXO2 unlock sequence)
```
App sleeps 3000 ms after these two sends (`KERNEL32!Sleep`) before starting page programming, to
cover the firmware's internal busy-poll/delay sequence during ISC enable+erase.

**STEP 3 — extended 64-byte packet, repeated once per 48 bytes of bitstream data:**
```
[0]      0x00                  transport tag
[1]      0x0a                  standard-format tag (same byte value as the 10-byte format's [1],
                                even though this packet is 64 bytes, not 10 — not a length field)
[2]      0x03                  bank
[3]      0x00                  flag (set)
[4]      0x04                  cmd: program page
[5:0x35) up to 48 bytes         bitstream data, 3× 16-byte MachXO2 PROG_INCR_NV pages back-to-back
                                (final packet may be shorter than 48 bytes if the bitstream length
                                 is not a multiple of 48; all earlier packets are always full 48 B)
[0x35]   0x00 / 0x01           LAST-PACKET FLAG — 1 only on the final packet of the transfer, 0
                                otherwise. NOT a page counter (host sets it purely from "is this the
                                last packet", firmware just checks this one byte to trigger cleanup)
[0x36:0x40) 0x00               padding
```
This is a **new, extended packet variant not covered by the base 10-byte format** documented above
— the first 5 bytes are a strict prefix of the standard header, but the payload region extends to
64 bytes total. Confirmed this is the only bank/cmd combination in the entire DLL that uses this
longer format (exhaustive scan of `HTHardDll.dll`'s packet-construction call sites, 2026-07-13).

**Firmware-side handling** (see `ghidra_names_2d82.tsv` `fw_usb_cali_write_handler` for the full
sub-command table): on `[4]==4`, programs 3× `fw_machxo2_prog_incr` calls (16 bytes each, at
`rx_pkt+5`, `rx_pkt+5+0x10`, `rx_pkt+5+0x20`) then checks `rx_pkt[0x35]`; if 1, runs
`fw_machxo2_prog_done` → `fw_fpga_sspi_isc_reset` → `fw_machxo2_isc_erase` → `fw_machxo2_refresh`
and clears the in-progress flags, ending the reprogram sequence.

---

## AWG / DDS Commands (bank `0x02`)

Source: [lucaoli/Hantek](https://github.com/lucaoli/Hantek) + firmware audit of `fw_usb_awg_write` / `fw_usb_awg_readback` (build 20210818).

### Set (flag `0x00`, `fw_usb_awg_write`), selector `[4]`

| `[4]` | Name | Data | Notes |
|-------|------|------|-------|
| `0x00` | `AWG_TYPE` | `[5]`=type `0..7` | `0`=Square, `1`=Ramp, `2`=Sine, `3`=Trap, `4-7`=Arb1-4. Only rebuilds the output table if the type changed. Send LAST (after freq/amp/offset): sending it first against an already-matching stored type is a silent no-op. See `hantek_proto.set_awg()`. |
| `0x01` | `AWG_FREQ` | `[5:9]`=LE uint32 Hz | |
| `0x02` | `AWG_AMP` | `[5:7]`=LE uint16 mV, zero-to-peak, open-circuit | **`[7]` is ignored: no sign byte.** Firmware applies the per-unit AWG cal: REG1c = A × scale / 2.5 × 32767 ([firmware-calibration.md](firmware-calibration.md)). |
| `0x03` | `AWG_OFF` | `[5:7]`=LE uint16 mV, `[7]`=1 means negative | DC offset. |
| `0x04` | `AWG_SQUARE_DUTY` | `[5]`=**u8 percent** | Capture below sends `0x32` = 50 %. |
| `0x05` | `AWG_RAMP_DUTY` | `[5]`=**u8 percent** | Ramp symmetry. |
| `0x06` | `AWG_TRAP_DUTY` | `[5]`=rise %, `[6]`=high/flat %, `[7]`=fall %, each u8 | Capture below sends `14 28 14` = 20/40/20. |
| `0x07` | `AWG_SHAPE` | arbitrary upload, see below | 64-byte packet. |
| `0x08` | `AWG_START` | `[5]`=`0`/`1` | `0`=stop, `1`=enable output (`fw_fpga_awg_enable()`). **No separate bank-3 "AWG mode select" handshake is needed or sent by the real app** (an earlier hypothesis was checked against a live vendor capture and removed from `hantek_signal_chain_test.py`). |
| `>= 0x09` | - | - | Ignored. |

**Cmd 7, arbitrary waveform upload:**
- `[5]` = slot `1..4`. Slot 1 forces the waveform type to 4 (ARB1).
- Packet byte `[1]` = total packet length; data bytes = `[1] - 6`, starting at `[6]`.
- Samples are int16, big-endian on the wire (firmware swaps each pair).
- Firmware accumulates across packets. At >= `0x400` bytes (512 samples) it stores the slot to flash (`fw_awg_arb_wave_flash_store_ch`), rebuilds the table and resets the counter.
- `[5]` outside 1..4 aborts: table rebuild, counter reset.
- Quirk: in the `[5]==1` branch the write pointer advances by `data_count` while the copy loop steps by 2: fine only if `data_count` is even.
- Not implemented by hanteker (either fork).

### Readback (flag `0x01`, `fw_usb_awg_readback`)

Reply `55 07 02 tag v0 v1 v2 v3 55`; selector `[4]` = tag.

| sel / tag | Reply |
|-----------|-------|
| `0` | type |
| `1` | frequency u32 |
| `2` | amplitude x1000, u16 |
| `3` | offset x1000, absolute value; `[6]` = sign (selector 3 IS the offset readback) |
| `4` | square duty % |
| `5` | ramp duty % |
| `6` | rise, flat, **low** fraction x100 |
| `>= 7` | header written, tag and value **stale** |

- Quirk: selector 6 returns `pulse_low_frac` but write 6 sets `pulse_fall_frac`, so a trapezoid readback does not round-trip.

**CONFIRMED real command order (2026-07-14, live usbmon capture of vendor Scope.exe enabling a 1kHz/2Vpp sine on CH2):**
```
00 0a 02 00 01 e8 03 00 00 00   # AWG_FREQ = 1000 Hz
00 0a 02 00 02 d0 07 00 00 00   # AWG_AMP  = 2000 mV
00 0a 02 00 05 32 00 00 00 00   # AWG_RAMP_DUTY (sent even for sine -- vendor app always writes full param set)
00 0a 02 00 04 32 00 00 00 00   # AWG_SQUARE_DUTY (ditto)
00 0a 02 00 06 14 28 14 00 00   # AWG_TRAP_DUTY (ditto)
00 0a 02 00 03 00 00 00 00 00   # AWG_OFF = 0 mV
00 0a 02 00 00 02 00 00 00 00   # AWG_TYPE = 2 (sine) -- sent LAST, forces table rebuild
00 0a 02 00 08 01 00 00 00 00   # AWG_START = 1 (enable)
```
Byte[0]=`0x00` on real USB (`0x55` is the LAN tag); `55 0a ...` examples elsewhere show byte LAYOUT only.

---

## System / Calibration Write (bank `0x03`, flag `0x00`)

Handler: `fw_usb_cali_write_handler`. Selector = `[4]`. Calibration targets and persistence: [firmware-calibration.md](firmware-calibration.md).

| `[4]` | What it does |
|-------|--------------|
| `0x00` | **Function switch**, function in `[5]`: `0`=scope, `1`=DMM, `2`=AWG. Only switches the active subsystem/screen: it does NOT electrically connect the DMM front-end to the scope or AWG (see [test-setup.md "DMM Probe Connection"](test-setup.md#dmm-probe-connection-separate-front-end-not-auto-connected)). AWG checks the live FPGA status bit6; with no AWG board it shows a "no AWG" box and waits ~1.2 s. Scope.exe sends it twice at the end of init. |
| `0x01`, `0x0d`, `>= 0x10` | Ignored (`0x0d` is built by the unused `ddsSDKSetOptions` export, see open question 6). |
| `0x02` / `0x03` / `0x04` | MachXO2 FPGA reprogram steps (next section). Busy-poll has no timeout (GH#193). |
| `0x05` | **Remote control**: `[5]`=1 on / 0 off, written to SRAM `0x2000d3da`; also resets the key-queue count (`0x2000d3f1`) to 0. While on, the main loop (`fw_app_main`) sends key codes to the USB key queue (read `0x06`) instead of the UI and only runs the USB parser. Earlier "AWG-present override" label was wrong. |
| `0x06` | Voltage calibration factors (5 channels x int16 fields), then `fw_fpga_write_config(1)`. |
| `0x07` | AWG calibration: amplitude scale from `[7..8]`, offset trim from `[5..6]` (sign `[9]`), stored to UFM. Formulas: [firmware-calibration.md](firmware-calibration.md). |
| `0x08` | Current-shunt calibration `[5..6]`. |
| `0x09` | Serial number, 32 bytes at `[5]`, saved to UFM. |
| `0x0a` | `fw_scope_full_reinit(10)` = HTHardDll `dsoFactorySetup` (DLL adds `Sleep(3000)` then ReadAllSet). **Effect not yet traced**: what state it resets is unknown. |
| `0x0b` | Calibration table write, `[5]` = band 1..6 (band table under read selector `0x0b` above); band 6 also saves to MCU flash. |
| `0x0c` | Name-table write; unchecked slot index `[5]` is an out-of-bounds bug (GH#191). |
| `0x0e` / `0x0f` | DMM DC mA / AC mA calibration `[5..6]`, then `fw_fpga_write_config(2)`. |

- All writes except `0x00` and `0x05` modify flash or UFM: do not send from general tooling.
- hanteker sends none of these except `0x00`, `0x05`.

---

## DMM Commands (bank `0x01`)

Source: `vendors/hantek/2d82/scripts/dmm.py`, `vendors/hantek/2d82/scripts/hantek_signal_chain_test.py`, firmware `fw_dmm_mode_select_from_usb_cmd` /
`fw_usb_dmm_status_pack`. Confirmed live 2026-07-14 (device re-enumerated after fixing the
byte[0] transport-tag bug documented above; all commands below use byte[0]=`0x00`).

### Mode set (flag `0x00`, `fw_dmm_mode_select_from_usb_cmd`)

The mode is carried in the **cmd byte `[4]`**, not `[5]` (`dmm.py` sends it this way).

| `[4]` | Function | `[4]` | Function |
|-------|----------|-------|----------|
| `0` | AC A | `6` | AC V |
| `1` | DC A | `7` | Capacitance |
| `2` | AC mA | `8` | Resistance |
| `3` | DC mA | `9` | Continuity |
| `4` | **DC mV** (not "Hold") | `10` | Diode |
| `5` | DC V | `>= 11` | no-op |

- Distinct from bank-3 write 0 (function switch above), which only selects the active subsystem.
- Mode entry is NOT instant: firmware re-inits/autoranges (`fw_dmm_range_set()` etc.); allow ~1.5 s settle before reading status.
- Confirmed live 2026-07-14 (byte[0]=`0x00` transport tag).

### Status read (flag `0x01`, `fw_usb_dmm_status_pack`)

The cmd byte `[4]` is ignored (`dmm.py` sends 0). 14-byte reply:

| Byte | Meaning |
|------|---------|
| `[0]` | `0x55` |
| `[1]` | `0x0b` (length) |
| `[2]` | `0x01` (bank echo) |
| `[3]` | mode (same numbering as the set command) |
| `[4]` | `1` = DC (rx2[0] bit2), `2` = AC (bit3), `0` otherwise |
| `[5]` | `1` = negative (rx2[1] bit3) |
| `[6]` | decimal-point position `3`/`2`/`1` from rx2[3]/[5]/[7] bit3. **No default**: stale when none of those bits is set. |
| `[7..10]` | 4 digits (0-9; `'L'` = overload; 0xF-family for blank/dash segments) |
| `[11]` | prefix: `0` n, `1` u, `2` m, `3` k, `4` M, `5` none |
| `[12]` | unit: `0` A, `1` V, `2` ohm, `3` F, `4` none |
| `[13]` | `0x55` trailer |

- Decode matches hanteker and supersedes the earlier "UNCONFIRMED" `[4]`/`[5]` and "5-way flag" `[11]`/`[12]` notes.
- Consistent with a live check: byte[4] stayed `1` (DC) for +1000 mV and -1000 mV; byte[5] toggled `0`->`1` with the sign. `dmm.py`'s sign decode should use `[5]`.
- Digit magnitude confirmed: AWG DC 500/1000/2000 mV into the DMM decoded to 0498/0999/2000 (within ~0.2 %).

---

## Waveform Data (cmd `0x16` — `SCOPE_START_RECV`)

Source: `lucaoli/Hantek` + firmware `fw_usb_scope_cmd_dispatch` selector `0x16` (bank 0, flag 1). Full firmware behaviour in the last section.

The PC requests waveform data in 64-byte chunks by sending repeated `0x16` commands:

```
[5:7]  LE uint16  start offset into capture buffer
[7:9]  LE uint16  sample count requested
```

End position = `[5:7] + [7:9]` (hanteker sends the two per-channel lengths). Device returns up to 64 ADC bytes per call, advancing
an internal pointer. When pointer ≥ uVar12, the scope re-arms for the next capture.

**Scope.exe parameters — CORRECTED 2026-07-14** via live usbmon capture of the real vendor
Scope.exe: `01 0a 00 01 16 b0 04 b0 04 14` (byte[0]=`0x01`, the one exception to the
byte[0]=0x00-for-USB rule — see Packet Format above; byte[9]=`0x14`, meaning not yet traced).
- start = `0x04b0` = 1200, count = `0x04b0` = 1200
- total = 1200 bytes = **19 packets** of 64 bytes (18 full + 1 partial)
- This matches the FPGA-side "windowed live-view" read size (`0x4b0` samples/channel per
  display refresh) documented in
  [waveform-readback.md](waveform-readback.md#1-two-independent-read-paths--same-wire-command),
  not the full 6144-byte-per-channel capture size.
- The previously-documented `55 0a 00 01 16 b0 10 60 09 14` (start=`0x10b0`=4272,
  count=`0x0960`=2400, "105 packets") was transcribed from a `vendors/hantek/2d82/scripts/hantek_capture.py` comment
  citing static disassembly, never re-verified against live traffic, and does not match what the
  real app actually sends — kept below crossed out for history, do not use these values.
  ~~start = `0x10b0` = 4272, count = `0x0960` = 2400, total = 6672 bytes = 105 packets~~

**ADC encoding**: offset-binary — `0x80`=0 V, `0x00`=−FS, `0xFF`=+FS.

**Throughput**: MCU main loop polls USB at ~20 Hz (50 ms/command). See
`vendors/hantek/2d82/scripts/hantek_signal_chain_test.py`'s `sc_recv()`/`adc_capture()` for a confirmed-working
capture implementation (live-tested 2026-07-14, full AWG→scope→capture round trip verified);
`vendors/hantek/2d82/scripts/hantek_capture.py` predates the byte[0] and start/count corrections above and has not
been re-verified.

**"Not ready" response** (trigger not yet fired): `00 00 ff ff 00 00 ff ff 00 00 ff ff` (alternating pattern).

---

## ReadAllSet Response Layout (bank 0, read selector `0x15`)

Response: `55 19 00 15 <21-byte payload>` = 25 bytes total, `[4..24]`.

Sent by Scope.exe on connect to read the device's persisted state from the previous session. The app immediately overwrites with a full init burst.

Layout from `fw_usb_scope_cmd_dispatch` (audit of build 20210818; the live capture below, build 2021090901, fits it):

| Payload | Frame | Field |
|---------|-------|-------|
| p[0..5] | `[4..9]` | CH1: on, coupling (0=AC, 1=DC, 2=GND), probe (0=1x..3=1000x), BW limit, V/div step, position + 100 |
| p[6..11] | `[10..15]` | CH2: same fields |
| p[12] | `[16]` | **running** (Run/Stop, set cmd 0x0c); not a channel selector |
| p[13] | `[17]` | `trig_params.init_flag` (same unknown field as single read 0x0d) |
| p[14] | `[18]` | timebase index |
| p[15..16] | `[19..20]` | trigger hpos, int16 LE, two's complement |
| p[17] | `[21]` | trigger source (0=CH1, 1=CH2) |
| p[18] | `[22]` | trigger slope (0=rising, 1=falling, 2=both) |
| p[19] | `[23]` | trigger sweep (0=AUTO, 1=NORMAL, 2=SINGLE) |
| p[20] | `[24]` | trigger level + 100 |

- Earlier layout (ChanSel at p[12], "hpos lo/hi" at p[13..14], "sign lo/hi" at p[15..16]) was wrong from p[12] on.
- Live capture (build 2021090901, 2026-06-22), payload `00 01 00 01 06 95 00 01 00 00 06 64 00 00 0e 96 00 00 00 00 95`: p[12]=0 (stopped), p[13]=0, p[14]=`0x0e`, p[15..16]=`96 00` (hpos 150), p[20]=`0x95`.

---

## Session Init Sequence (live capture 2026-06-22)

Captured via `vendors/hantek/2d82/scripts/hantek_usb_tcp_bridge.py`. Full sequence for session starting 18:54:48.

### Step 1 — Device info queries
```
OUT: 55 0a 03 01 07 00 00 00 00 00   → DeviceStatus
IN:  00 00 03 03 01

OUT: 55 0a 00 01 15 00 00 00 00 00   → ReadAllSet (read persisted state)
IN:  55 19 00 15 00 01 00 01 06 95 00 01 00 00 06 64 00 00 0e 96 00 00 00 00 95

OUT: 55 0a 03 01 0a 00 00 00 00 00   → FirmwareVersion
IN:  55 19 03 0a 32 30 32 31 30 39 30 39 30 31 00...  ("2021090901")

OUT: 55 0a 03 01 0c 00 00 00 00 00   → HWVersion
IN:  55 19 03 0c 07

OUT: 55 25 03 01 09 00 00 00 00 00   → SerialNumber
IN:  55 19 03 09 43 4e <digits…> 2d 37 30 00...  ("CN<digits>-70")
```

### Step 2 — Scope parameter init burst (17 commands, packed)
```
55 0a 00 00 00 01   CH0.OnOff    = 1
55 0a 00 00 05 95   CH0.Pos      = 0x95
55 0a 00 00 01 00   CH0.Couple   = 0 (DC)
55 0a 00 00 02 00   CH0.Probe    = 0 (1×)
55 0a 00 00 03 00   CH0.BWLimit  = 0
55 0a 00 00 04 06   CH0.Volt     = 6 (1 V/div)
55 0a 00 00 06 01   CH1.OnOff    = 1
55 0a 00 00 0b 31   CH1.Pos      = 0x31
55 0a 00 00 07 00   CH1.Couple   = 0 (DC)
55 0a 00 00 08 00   CH1.Probe    = 0 (1×)
55 0a 00 00 09 00   CH1.BWLimit  = 0
55 0a 00 00 0a 06   CH1.Volt     = 6 (1 V/div)
55 0a 00 00 14 95   TriggerVPos  = 0x95
55 0a 00 00 0f 96   TriggerHPos  = 0x96
55 0a 00 00 10 00   TriggerSrc   = 0 (CH1)
55 0a 00 00 12 00   TriggerSweep = 0 (Auto)
55 0a 00 00 11 00   TriggerSlope = 0 (rising)
55 0a 00 00 0e 0c   TimeDiv      = 0x0c
```

### Step 3 — Init finalisation
```
55 0a 03 00 00 00 00 00 00 00   bank3 set 0: function = scope, sent twice
55 0a 03 00 00 00 00 00 00 00
55 0a 02 00 08 00 00 00 00 00   bank2 AWG_START = 0 (output off)
```
The bank 2 cmd 8 command is the final init step: explicit "AWG output off" default (open question 2).

### Step 4 — Running (waveform acquisition loop)
```
OUT: 55 0a 00 01 16 b0 10 60 09 14   → SCOPE_START_RECV (every ~400 ms)
IN:  64 bytes ADC data                  (00×64 = no triggered capture; alternating 00/ff pattern = trigger not yet fired)
```

---

## Internal Send Helper (`0x10004440`)

All `dsoHTSet*` functions share this helper:

```
push arg6   ; flag:      selects packet[3] (see note below)
push arg5   ; data_len:  bytes to copy from arg4 into packet[5..]
push arg4   ; out_ptr:   pointer to receive read-back value (or NULL)
push arg3   ; cmd_byte:  placed at packet[4]
push arg2   ; data_value: written LSB-first into packet[5..]
push arg1   ; device_idx: selects USB device handle
call 0x10004440
add esp, 0x18
```

- Note: this helper's earlier "0 = write-only / 1 = read-back" reading of `arg6` is inverted relative to the firmware, where wire `[3]`: 0 = set, 1 = read. Live init burst sends `[3]=0` for sets.

Steps: zero 64-byte buffer → write header `[0]=0x00 [1]=0x0a [2]=0x00 [3]=flag` → write cmd/data → call `0x10002060` (USB write) → if `arg6≠0`: call `0x10002020` (USB read) → store at `*out_ptr`.

**`dsoHTReadAllSet`** (`0x10002230`) does **not** use this helper — calls write and read directly.

---

## Waveform-Read Commands: selectors `0x16` and `0x17` (bank 0, flag 1)

Firmware: `fw_usb_scope_cmd_dispatch` (build 20210818). **`0x16` and `0x17` are separate branches** (earlier "same shared path" claim was wrong: `0x16` has its own branch, only `0x17` reaches the `< 0x18` raw dump).

### `0x16`: windowed waveform

**Request:** `00 0a 00 01 16 <data[5:9]> 00 00`
- `[5:7]` + `[7:9]` (LE uint16 each) are added to give the end position.

**Response:** 1-64 bytes per call
- Up to 64 samples from the internal buffer `DAT_08031bf8`, advancing a read cursor.
- Firmware resamples/processes samples from the FPGA capture buffers (MCU applies `sample - zero_offset - 0x80`).
- ADC encoding: offset-binary (`0x80`=0 V, `0x00`=-FS, `0xFF`=+FS).

**State handling:**
- If the scope is running, the **first call stops it**.
- At cursor 0, capture not ready (`fw_scope_acq_state_set` returns -1): 12-byte reply `00 00 ff ff 00 00 ff ff 00 00 ff ff`, cursor reset to 0.
- Otherwise: up to 64 bytes from the current cursor, cursor advances.
- Cursor reaches the end position: firmware re-arms:
  1. Cursor reset to 0.
  2. `fw_scope_apply_all(1)`.
  3. `TriggerHPos = 0x96`.
  4. Re-apply trigger edge.
  5. Backlight on, acquisition-run flag set.
- Set cmd `0x0d` resets the cursor to 0 at any time: use it to recover a cursor that fell out of step.

**Client use:**
```
Loop:
  Send: 00 0a 00 01 16 <start_lo start_hi count_lo count_hi> 00 00
  Recv: N bytes (1-64)
  If N == 12 and "00 00 ff ff ..." pattern: not yet triggered, retry
  Else: accumulate N bytes; if N < 64: capture complete, break
```

### `0x17`: raw ring dump

**Request:** `00 0a 00 01 17 00 00 00 00 00` (no payload).

- Calls `fw_fpga_read_end_addr`, then streams the raw un-decimated rings at `g_usb_scope_state_ptr + ch_idx*0x1800` (up to 0x1800 = 6144 B/channel): CH1 then CH2, active channels only (`fw_scope_ch_active_count()`).
- Back-to-back 64-byte packets, without waiting for the host.
- Length is bounded by `fw_fpga_read_end_addr(v)` (trigger/timebase), not a fixed 6144 B. Live-tested on build 2021090901: consistently ~1300 B. Treat as correct, not truncated.
- A short final read is normal completion; do not retry past it.
- Both channels off: single `0x55` byte (fuzz-tested 2026-07-13).
- Practical content difference vs `0x16` is not characterised: do not assume `0x17` gives more samples without comparing byte counts. `vendors/hantek/2d82/scripts/hantek_proto.sc_recv_raw()` implements the request.
- hanteker documents `0x17` as a memory dump / sample count; stock streaming drops packets, so it is unused there.
- **Flag 0 vs flag 1:** this section is flag 1 (read). Set cmd `0x17` (flag 0, `dsoHTScopeZeroCali`) is a firmware no-op on this build: same cmd byte, different flag, non-overlapping meaning.

---

## Open Questions

| # | Question | Status | Resolution |
|---|----------|--------|------------|
| 1 | Bank `0x03` cmd `0x00` (×2 at end of init) — purpose | **RESOLVED (2026-07-13)** | `fw_usb_cali_write_handler` (0x08031c40), byte[4]==0 dispatches further on byte[5]: 0=scope, 1=DMM, 2=AWG function switch (gated on a live FPGA SPI status re-read for AWG hardware presence — not a stored/spoofable flag). The two init-time calls are almost certainly `[5]==0` (scope mode select) sent twice, or scope+one other mode select during app startup. Full sub-command table (byte[4] 0-0xf) now in `vendors/hantek/2d82/ghidra/ghidra_names_2d82.tsv` — no capability/model gate found in the full audit (see GH #145). |
| 2 | Bank `0x02` reg `0x08` finaliser — purpose | **RESOLVED** | `fw_usb_awg_write` (0x080314a0) sub-command `0x08` = `AWG_START`: `[5]`=`0`/`1` enables/disables AWG output (see AWG table above). The init-time call with all-zero payload is `AWG_START=0` — an explicit "ensure AWG output is off" safety default at session start, not a legacy/undocumented path. |
| 3 | Bank 3 read `0x07` (AWG present): `[4]` bit meanings beyond bit0 | **Partly resolved** | Firmware: `[3]`=3, `[4]` = bit0 present, ORed with 2 (build 20210818). Live build 2021090901 reply `00 00 03 03 01` shows `[4]=01`: OR-with-2 may be build-specific, check on the unit. |
| 8 | Read selector `0x0d` (`trig_params.init_flag`, ReadAllSet p[13]): meaning | **Open** | No USB write sets it. |
| 9 | Bank 3 write `0x0a` (`dsoFactorySetup`, `fw_scope_full_reinit(10)`): effect | **Open** | Not yet traced. |
| 4 | Trigger source index→FPGA REG 0x17 bits[7:2] mapping | **Trace needed** | Hook `fw_fpga_trigger_edge` in Renode; cycle DLL trigger-source values (0/1/2 = CH1/CH2/EXT) and log REG writes. |
| 5 | Timebase divisor values per index | **Full table empirically measured 2026-07-14** (`vendors/hantek/2d82/scripts/hantek_samplerate_probe.py --sweep-all`) — supersedes GH#48/#172's "unrecoverable" conclusion | The flash pointer `g_dat_16a0`/`0x080116a0` does NOT point to a divisor table — GH#48 and #172 (live SWD capture) both conclusively found `0x20001FC0` holds unrelated SRAM pointers/calibration data, not divisors, and static/SRAM recovery is a dead end. **This table sidesteps that entirely** by measuring the cmd-0x16 USB *readback* rate empirically (AWG known-frequency + cycle-counting in the 1200-sample capture window) instead of trying to read the FPGA-side divisor value directly. **Important distinction**: this is the effective *readback* rate, not the scope's real ADC rate (250 MSa/s 1ch / 125 MSa/s 2ch per the vendor datasheet) — cmd 0x16 returns a decimated/resampled window, not raw ADC samples (cmd 0x17 shares the same buffer/limitation, see "cmd 0x17" above). **Methodology caveat**: all measurements used AWG amplitude 1500mV, an inherited default from earlier ad-hoc probing this session, not deliberately chosen for this specific sweep — worth re-checking if borderline/implausible rows matter to you. 3 of 26 measured rows were discarded as implausible (rate implies a negative divisor, a measurement artifact of the cycle-counting method at fast probe bands, not real data); 1 index (`0x18`) got no measurement at all (no AWG frequency low enough completed a full cycle in the window). Indices `0x1a`-`0x21` were not measured (sweep stopped for time; the trend through `0x19` was already well past the region relevant to picking a faster default).<br><br>**Full results** (rate=effective readback MS/s, "—"=discarded/no data):<br>`0x00`=231.6, `0x01`=—, `0x02`=**243.2 (fastest reliable, 3/5 usable)**, `0x03`=—, `0x04`=231.6, `0x05`=—, `0x06`=194.6, `0x07`=70.9, `0x08`=48.6, `0x09`=18.7, `0x0a`=11.8, `0x0b`=4.7, `0x0c`=1.7 (prior suite default), `0x0d`=1.0, `0x0e`=0.58, `0x0f`=0.19, `0x10`=0.060, `0x11`=0.049, `0x12`=0.019, `0x13`=0.0081, `0x14`=0.0049, `0x15`=0.0019, `0x16`=0.0019, `0x17`=0.001 (1/5 usable, low confidence), `0x18`=no data, `0x19`=1.459 (1/5 usable, non-monotonic vs `0x18`, low confidence).<br><br>**Recommendation**: `vendors/hantek/2d82/scripts/hantek_proto.configure_scope_channel` now takes an optional `tb_idx` param (still defaults to `0x0c` for compat with existing tuned settle/retry timing) — pass `tb_idx=0x02` explicitly for captures needing to resolve content above ~1MHz without the aliasing seen at `0x0c` (Open Question #7's bimodal-capture problem was very likely this exact aliasing, not a separate bug). Higher indices remain useful for low-frequency/DC work where a longer time window matters more than sample density. Raw data: `tmp/samplerate_sweep.csv`, loaded via `vendors/hantek/2d82/scripts/hantek_samplerate_load_sqlite.py` into `tmp/samplerate_sweeps.sqlite3` (label `careful-settle`) for diffing against future re-measurements.<br><br>**Settle-time methodology confirmed load-bearing, 2026-07-14.** Re-ran the full `--sweep-all` sweep with reduced settle time (1.0s→0.2s) and retry budget (60→15, `--settle-s`/`--retries`/`--csv-out`, loaded as SQLite label `fast-settle`) purely to check whether the careful timing was actually necessary or just conservative. It was necessary: **6 of 34 indices came back physically implausible under fast settling (negative implied divisor / rate exceeding the 250MHz clock) versus 0 under careful settling**, and of the indices both runs could measure, nearly every one diverged 15-220% — including the fastest reliable index (`0x02`: 243.2 MS/s careful vs. 426.7 MS/s fast, a result that isn't even self-consistent with `0x02`'s neighbours). **Do not reduce settle time below 1.0s / retries below 60 for this measurement** — the FPGA/ADC pipeline needs real time to re-lock after a timebase or AWG-frequency change, and readings taken before it settles are wrong, not just noisier. Fast-settle results are in `tmp/samplerate_sweep_fast.csv` / SQLite label `fast-settle` for reference only — not to be treated as usable data. |
| 6 | App/firmware mismatch: does any DLL export construct a bank/cmd the firmware doesn't handle? | **RESOLVED (2026-07-13), correction 2026-07-13, full internal trace added 2026-07-13** | `HTHardDll.dll` export `ddsSDKSetOptions` (ordinal 8, `_ddsSDKSetOptions@8`, code at RVA `0x43c0`) constructs a bank `0x03` cmd `0x0d` packet — a sub-command **absent from both `fw_usb_cali_read_handler` and `fw_usb_cali_write_handler`'s dispatch chains** (dead/unhandled on both sides per their TSV entries). However, **`Scope.exe` never imports `ddsSDKSetOptions`** (checked its full IAT) — this export is unused by the shipped GUI app; it appears to be SDK-only surface (the `ddsSDK*` export family, separate from the `dsoHTSet*`/`dsoGetHTMeasure` families Scope.exe actually uses) for third-party programmatic AWG control. No other bank value beyond `0x00`–`0x03` is constructed anywhere in `HTHardDll.dll` (exhaustive scan of all 18 packet-header-fill call sites in the DLL). `dsoUpdateFPGA` (bank 3, cmd 0x02→0x03→0x04, the FPGA reprogram sequence) is gated behind a magic-tagged value (`ptr & 0xfff00000 == 0x56700000`) that the CALLER OR's onto its own state — **confirmed NOT read from the bitstream file** (see full trace in "FPGA Reprogram Sequence" section above and `app.md` "FPGA Update"). **Correction:** `dsoUpdateFPGA` is *not* updater-exclusive — `Scope.exe` imports it too (IAT slot `0x474190`, single call site `0x43ea63`, same magic-tag gate), reachable via a genuinely hidden `WM_KEYDOWN`-triggered dialog (Ctrl+Alt+C / Ctrl+Alt+F, dialog resource #178 "UpdateFPGA", no menu/toolbar path). See `app.md` "Hidden hotkey" section for the full trace; the underlying reprogram sequence and gate are identical between `Scope.exe` and `HT2000Update.exe` — same call, not a different/safer USB command sequence. The cmd 0x02/0x03/0x04 wire sequence itself (packet-by-packet) is now fully traced and cross-referenced against the firmware side with no discrepancies found — see "FPGA Reprogram Sequence" above. |
| 7 | Analog bandwidth / high-frequency capture reliability | **Partial data — 2026-07-14** | Clean flat plateau 1kHz–1MHz (median span ~50-52/255, `vendors/hantek/2d82/scripts/hantek_awg_characterize.py`, median-of-5 per point, raw arrays logged in `tmp/awg_characterize.log`). Rolloff starts ~500kHz-2MHz, but raw data ≥2MHz is bimodal (either full signal or near-zero, nothing between) in both BWLimit=0/1 — do not quote a -3dB number above ~1-2MHz until root-caused (leading hypothesis: aliasing from the unconfirmed timebase index `0x0c`, row 5). BW-limit does show a small consistent effect where data is clean (100kHz-1MHz: BWLimit=1 runs ~2-3 counts lower than BWLimit=0). |

---

DLL export list, Wine setup, and app files: [app.md](app.md).
