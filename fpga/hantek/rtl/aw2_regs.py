"""aw2_gateware constants: SPI-v2 register map, version, ring geometry."""

CMD_READ, CMD_WRITE = 0x03, 0x02
P_CMD, P_AHI, P_ALO, P_DATA = range(4)
# register map (SPI-v2, see fpga-spi-v2.md)
R_STATUS, R_CTRL   = 0x1C00, 0x1C01
R_WPTRIG           = 0x1C04           # wp_trig [7:0]; [12:8] at +1 (version >= 5)
R_TEDGE, R_TLEVEL, R_THYST = 0x1C10, 0x1C11, 0x1C12
R_DECIM            = 0x1C14           # [3:0] log2 decimation, [4] MINMAX (min/max pair per window), see decimate.py,
                                      # [6] dual: a = CH1, b = CH2 (awto-2000#338), [7] dual trigger channel (0 = a, 1 = b),
                                      # [5] digital mode (run-length words in the ring, decimation 0), see scope_capture.py
R_POSTDLY          = 0x1C18           # post [7:0]; [12:8] at 0x1C19 (version >= 5)
R_FILL             = 0x1C1A           # pre-trigger fill + post, ring bytes [7:0]; +1: [4:0] high, bit 7 enable (version >= 6); off = whole ring
R_DIGCAP           = 0x1C1E           # [2:0] digital: longest word = 2048 << (3 * n) clocks, 1..4 (default 1 = 16384 clocks) (version >= 9)
R_AFE1, R_AFE2     = 0x1D00, 0x1D01   # CH1/CH2 front-end byte -> U7/U1 74HC595
R_AFE_DIV          = 0x1D02           # shift step = value + 1 fabric clocks (default 31)
AFE_DIV_INIT       = 31
# byte-frontend (Diamond) variant only
R_PWM1L, R_PWM1H   = 0x1D10, 0x1D11   # CH1 offset PWM word (pin 3)
R_PWM2L, R_PWM2H   = 0x1D12, 0x1D13   # CH2 offset PWM word (pin 2, drive enabled by R_FAST bit 2)
R_FAST             = 0x1D20           # bit0 FAST CH1 (pin 4), bit1 FAST CH2 (pin 99), bit2 drive CH2 offset PWM (pin 2)
R_FORCE            = 0x1C08           # bit0: forced trigger (fires once the ring is full)
R_AWG_CTRL         = 0x1E20           # [0] run + DAC_PD low, [3] pin 60 level (role unconfirmed),
                                      # [5:4] pin 61: 0 low, 3 high, 1/2 DAC-rate clock
R_AWG_FREQ         = 0x1E24           # 4 bytes LE; f = word * 125 MHz / 2^32
R_AWG_TAB          = 0x2000           # AWG table, write-only: sample i at +2i (low byte) and +2i+1 (bits [11:8]), committed on the odd byte
AWG_PTS            = 512              # one period of final DAC codes (12 bit), played by the phase counter
R_VER, R_PLL       = 0x1F08, 0x1F09   # version byte, bit0 = PLL lock
RING_END           = 0x1800           # ring reads below this address (6144 B); registers from 0x1C00
R_IDENT            = 0x1F10           # 4 bytes "AW2G"
IDENT = b"AW2G"
VERSION = 10       # 10 STATUS bit 6 = DAC_PD pad readback (AWG board present, as stock);  9 digital words {sym, e[2:0], m[10:0]} = (m + 1) << (3 e) clocks, cap R_DIGCAP;  8 dual-channel capture (R_DECIM [7:6]);  2 MINMAX decimation; 3 no on-chip interleave cal (MCU balances A/B); 4 digital mode; 5 ring 6144 B; 6 pre-fill reg; 7 AWG plays an MCU-written 512 x 12 table
RING_DEPTH = 6144  # byte-frontend ring: 4 x 1024 B + 2 x 512 x 16 bit = 6 EBR (the AWG table is the 7th)
POST_BITS = 13
AWG_MEM = "awg_init.mem"    # pmi_ram_dp init file (mid-scale), written next to the emitted Verilog
