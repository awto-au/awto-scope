#ifndef A2K_BOARD_FPGA_H
#define A2K_BOARD_FPGA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include "a2k_board/drv.h"

/* aw2_gateware SPI-v2 address map (fpga/hantek/rtl/aw2_gateware.py) */
#define FPGA_CAPTURE_BASE   0x0000u   /* frozen capture ring, address = ring index; a burst wraps within its 256-byte page */
#define FPGA_CAPTURE_DEPTH  256u      /* scope frame length (samples or (min,max) bytes) and the ring of images before version 5 */
#define FPGA_RING_DEPTH     6144u     /* ring of image version >= 5: 6 EBR (4 x 1024 B + 2 x 512 x 16 bit), a multiple of the page */
#define FPGA_REG_STATUS     0x1C00u   /* FPGA_STATUS_* bits */
#define FPGA_REG_CTRL       0x1C01u   /* any write arms a capture */
#define FPGA_REG_WPTRIG     0x1C04u   /* ring index of the trigger sample, 2 bytes LE from image version 5 (1 before) */
#define FPGA_REG_TEDGE      0x1C10u   /* FPGA_EDGE_*; TLEVEL and THYST follow at +1, +2 */
#define FPGA_REG_DECIM      0x1C14u   /* [3:0] log2 decimation: 250 MSa/s >> n; [4] MINMAX (image version >= 2) */
#define FPGA_DECIM_DIGITAL  BIT(5)    /* image version >= 4: ring holds run-length words of the Schmitt bits (level +- hyst), decim must be 0 */
#define FPGA_DECIM_DUAL     BIT(6)    /* image version >= 8: a = one channel, b = the other, each at 125 MSa/s (ring bytes alternate); decim n = 2^n clocks per window */
#define FPGA_DECIM_TSEL_B   BIT(7)    /* dual: trigger on the channel of ring slice b (odd bytes) */
#define FPGA_DECIM_MINMAX   BIT(4)    /* ring holds (min, max) per window of 2^n clocks instead of subsampled A */
#define FPGA_REG_POSTDLY    0x1C18u   /* samples captured after the trigger, 2 bytes LE from image version 5 (1 before) */
#define FPGA_REG_DIGCAP     0x1C1Eu   /* digital: longest run word = 2048 << (3 n) clocks, n 1..4; default 1 (image version >= 9) */
#define FPGA_REG_PRE        0x1C1Au   /* ring bytes written before a trigger counts, 2 bytes LE [12:0], bit 15 enables; 0 = whole ring (image version >= 6) */
#define FPGA_PRE_EN         BIT(15)
#define FPGA_REG_FORCE      0x1C08u   /* bit0: forced trigger, fires once the ring is full (EFB image) */
#define FPGA_REG_AWG_CTRL   0x1E20u   /* [0] run, [3] pin 60 level, [5:4] pin 61 (EFB image) */
#define FPGA_REG_AWG_FREQ   0x1E24u   /* 4 bytes LE, f = word * DDS clock / 2^32 */
#define FPGA_REG_AWG_TAB    0x2000u   /* write-only table, image version >= 7: sample i = 12-bit DAC code, low byte at +2i, bits [11:8] at +2i+1 */
#define FPGA_AWG_PTS        512u      /* table length = one period */
#define FPGA_REG_VER        0x1F08u   /* image version byte: 2 = MINMAX decimation, 3 = no on-chip interleave cal, config regs write-only, 4 = digital mode, 5 = ring 6144 B, 13-bit wp_trig / post, 6 = pre-trigger fill register, 7 = AWG plays an MCU-written 512 x 12 table, 8 = dual-channel capture, 9 = digital words, 10 = STATUS bit 6 DAC_PD readback */
#define FPGA_REG_PWM1       0x1D10u   /* CH1 offset PWM word, 2 bytes LE, pad 3; CH2 at +2, pad 2 */
#define FPGA_REG_FAST       0x1D20u   /* bit0 FAST CH1, bit1 FAST CH2, bit2 drive the CH2 offset pad (EFB image) */
#define FPGA_FAST_CH1       BIT(0)
#define FPGA_FAST_CH2       BIT(1)
#define FPGA_FAST_OFF2      BIT(2)
#define FPGA_REG_AFE1       0x1D00u   /* CH1 front-end byte -> U7 74HC595; CH2 at +1 -> U1 */
#define FPGA_REG_AFE_DIV    0x1D02u   /* 595 shift step = value + 1 fabric clocks, default 31 (EFB image) */
#define FPGA_REG_IDENT      0x1F10u   /* 4 bytes "AW2G" (EFB image) */
#define FPGA_IDENT_LEN      4u
#define FPGA_REG_UNMAPPED   0x1FFFu   /* unmapped: reads FPGA_UNMAPPED_VALUE (alive probe) */
#define FPGA_UNMAPPED_VALUE 0xA5u

#define FPGA_STATUS_ARMED     BIT(0)
#define FPGA_STATUS_TRIGGERED BIT(1)
#define FPGA_STATUS_FROZEN    BIT(2)

#define FPGA_STATUS_AWG_PD    BIT(6)   /* image version >= 10: DAC_PD pad readback, valid while the AWG is stopped; 1 = AWG board fitted (stock STATUS bit 6) */

#define FPGA_EDGE_RISING  0u
#define FPGA_EDGE_FALLING 1u
#define FPGA_EDGE_ANY     2u

/* Front-end byte (OEM REG 0x00/0x01 layout, docs/hantek/fpga-spi.md §3) */
#define FPGA_AFE_COIL_LO   BIT(0)    /* relay coil, ranges <= 200 mV/div */
#define FPGA_AFE_CH_OFF    BIT(1)
#define FPGA_AFE_BW_LIMIT  BIT(2)
#define FPGA_AFE_COIL_HI   BIT(3)    /* relay coil, ranges >= 500 mV/div */
#define FPGA_AFE_DC        BIT(4)
#define FPGA_AFE_RANGE_GND 0xE0u     /* RANGE[7:5] = 111 grounds the input */
#define FPGA_AFE_COILS     (FPGA_AFE_COIL_LO | FPGA_AFE_COIL_HI)

#define FPGA_MAX_BURST FPGA_CAPTURE_DEPTH

struct fpga_trigger {
	uint8_t edge;
	uint8_t level;
	uint8_t hyst;
	uint16_t post;   /* < ring depth - 2; the ring holds depth - post - 2 samples before the trigger */
	uint16_t pre;    /* ring bytes written before the trigger before an edge counts (the frame reads this far back); 0 = fill the ring; needs fpga_has_pre() */
	uint8_t decim;   /* log2; 0 = 250 MSa/s */
	uint16_t auto_ms; /* capture(): no freeze after this long -> write FPGA_REG_FORCE (AUTO sweep); 0 = wait for an edge */
	bool    force;   /* trigger without an edge once the ring has filled (EFB image only) */
	bool    minmax;  /* decim >= 1: (min, max) pairs; needs fpga_has_minmax() */
	bool    dual;    /* both ADC halves are separate channels (no FAST); needs fpga_has_dual() */
	bool    tsel_b;  /* dual: trigger on slice b (odd ring bytes) */
	uint8_t dig_cap; /* digital word cap exponent n (image >= 9, fpga_has_digcap()); 0 = 1: longest word 16384 clocks */
	bool    digital; /* run-length words (a2k/dsp/dig_decode.h), post = bytes after the trigger word's first, even; needs fpga_has_digital() */
};

int              fpga_init(void);
const a2k_drv_t *fpga_status(void);
/* true after loading the AW2G (EFB) image: reads use the SDBRE marker framing; false = V07/fabric. */
void             fpga_set_efb_framing(bool efb);
/* Loaded image implements FPGA_DECIM_MINMAX (version byte read at probe). */
bool             fpga_has_minmax(void);
/* Loaded image implements FPGA_DECIM_DIGITAL (version >= 4). */
bool             fpga_has_digital(void);
/* Loaded image implements FPGA_REG_PRE (version >= 6). */
bool             fpga_has_pre(void);
/* Loaded image implements FPGA_DECIM_DUAL (version >= 8). */
bool             fpga_has_dual(void);
/* Digital words are exponent + mantissa and the cap is settable (image version >= 9). */
bool             fpga_has_digcap(void);
/* Longest digital word of trig, in ns (131072 for image < 9). */
uint64_t         fpga_dig_word_ns(const struct fpga_trigger *trig);
bool             fpga_has_awg_table(void);
/* Loaded image implements FPGA_STATUS_AWG_PD (version >= 10). */
bool             fpga_has_awg_pd(void);
/* Live readback of the gateware ident (FPGA_REG_IDENT) and image version (FPGA_REG_VER) over SPI.
 * -ENODEV if nothing answers or the ident is not "AW2G"; else the SPI error. ident is NUL terminated. */
int              fpga_ident(char ident[FPGA_IDENT_LEN + 1], uint8_t *version);
/* Write FPGA_REG_PRE from t->pre (no-op before version 6). */
int              fpga_write_pre(const struct fpga_trigger *t);
/* Ring depth of the loaded image: FPGA_RING_DEPTH from version 5, else FPGA_CAPTURE_DEPTH. */
uint16_t         fpga_ring_depth(void);
/* Digital mode requested by the user (shell `fpga dig on|off`); the scope backend follows it when the image has it. */
void             fpga_set_digital(bool on);
/* MCU even/odd offset correction of aw2 captures (default on; shell `fpga il on|off`, for A/B benches). */
void             fpga_set_il(bool on);
bool             fpga_il_enabled(void);
bool             fpga_digital_wanted(void);
/* FPGA_REG_DECIM byte for *t. */
static inline uint8_t fpga_decim_byte(const struct fpga_trigger *t)
{
	return (t->dual ? FPGA_DECIM_DUAL | (t->tsel_b ? FPGA_DECIM_TSEL_B : 0) : 0) |
	       (t->digital ? FPGA_DECIM_DIGITAL : t->decim | (t->minmax ? FPGA_DECIM_MINMAX : 0));
}
int              fpga_read(uint16_t addr, uint8_t *buf, size_t n);
int              fpga_write(uint16_t addr, const uint8_t *buf, size_t n);
/* Time the ring needs to fill and the post part to run, x1.25 + SPI poll overhead. */
int64_t          fpga_capture_window_ms(const struct fpga_trigger *trig);
/* Set the trigger, arm, wait for the freeze; *wp_trig = ring index of the trigger sample. */
int              fpga_capture(const struct fpga_trigger *trig, uint16_t *wp_trig);
/* Ring bytes [idx, idx + n) (wrapping at the ring depth) into buf; split into page-bounded bursts. */
int              fpga_ring_read(uint16_t idx, uint8_t *buf, size_t n);
typedef void (*fpga_chunk_fn)(uint8_t *chunk, size_t n, void *ctx);
/* Same range streamed forward: fn gets each page-bounded chunk (<= FPGA_MAX_BURST, in buf, which must hold that; fn may change it). */
int              fpga_ring_stream(uint16_t idx, size_t n, uint8_t *buf, fpga_chunk_fn fn, void *ctx);
/* AWG on the aw2 DDS (EFB image, version >= 7): the FPGA plays a table of final DAC codes at hz <= DDS clock / 2;
 * the MCU computes it. fpga_awg_table holds the output (frequency 0) while it rewrites the table,
 * so fpga_awg_set follows it. pin60 = level on pin 60 (role unconfirmed). hz = 0 stops the output. */
/* Volts -> words, nominal (no cal until #246): amp = trunc(A / 2.5 * 32767), off = 32767 - V / 2.5 * 32767. */
void             fpga_awg_volts(int32_t peak_mv, int32_t off_mv, uint16_t *amp, uint16_t *off);
/* Table from sample(ctx, i), i < FPGA_AWG_PTS, logical -32767..32767 (+ = positive output), scaled by the stock amp/off words:
 * code = round((off - sample * amp / 32767) / 16), clamped to the 12-bit DAC range. Skipped when the table already holds
 * these amp/off and force (shape changed) is false; the cache clears on every image load. -ENOTSUP before image version 7. */
int              fpga_awg_table(int16_t (*sample)(void *ctx, unsigned int i), void *ctx, uint16_t amp, uint16_t off, bool force);
/* Samples [first, first + count) of the table, get(ctx, i) for i < count, scaled as above. first == 0 also holds the output
 * (frequency 0). Invalidates the fpga_awg_table cache. Streamed, so no copy of the samples is kept. */
int              fpga_awg_table_part(unsigned int first, unsigned int count, int16_t (*get)(void *ctx, unsigned int i),
				     void *ctx, uint16_t amp, uint16_t off);
int              fpga_awg_set(uint32_t hz, bool pin60, unsigned int p61);
/* Offset PWM word for channel 0/1 (EFB image): pad high fraction = 1 - word / 65536. Channel 1 also
 * enables its output pad. */
int              fpga_offset_set(unsigned int ch, uint16_t word);
/* Offset PWM word step settle, x1.25 of the bench worst case: bench/results/vpos_settle_bench/20261222-224122.json (awto-2000#319). */
#define FPGA_OFFSET_SETTLE_MS 26
/* Counts fpga_offset_set() calls on the channel: a change means another writer moved the word. */
uint32_t         fpga_offset_gen(unsigned int ch);
/* Set / clear FPGA_FAST_* bits of FPGA_REG_FAST (read-modify-write on the MCU copy; writes only on change). */
int              fpga_fast_set(uint8_t mask, bool on);
/* Front-end settings for one channel. */
struct fpga_afe {
	uint16_t mv_per_div;   /* 10..10000, OEM steps */
	bool     dc;           /* false = AC coupled */
	bool     bw_limit;
	bool     gnd;          /* input grounded */
	bool     off;          /* channel off: CH_OFF parks its samples at the ADC floor, as stock (awto-2000#312) */
};
/* Power-on choice while the relays' state is unknown. */
#define FPGA_AFE_DEFAULT ((struct fpga_afe){ .mv_per_div = 1000, .dc = true })
/* Front-end byte for *a; -EINVAL for a V/div that is not an OEM step. */
int              fpga_afe_cfg(const struct fpga_afe *a, uint8_t *cfg);
/* Smallest OEM V/div step >= mv, or 0 if mv is above the largest. */
uint16_t         fpga_afe_vdiv_ceil(uint32_t mv);
/* Latching AFE relay: coil on for PULSE, off, then SETTLE (OEM fw_fpga_ch1_frontend; shorter: awto-2000#225). */
#define FPGA_AFE_PULSE_MS  50
#define FPGA_AFE_SETTLE_MS 50
/* Set channel 0/1: write cfg with its relay coil bit, wait, write without (latching relay). */
int              fpga_afe_set(unsigned int ch, uint8_t cfg);
/* fpga_afe_cfg + fpga_afe_set, and remember *a for fpga_afe_get. */
int              fpga_afe_apply(unsigned int ch, const struct fpga_afe *a);
/* Coil pulses fpga_afe_apply has issued on channel 0/1 since boot (bench counter). */
uint32_t         fpga_afe_pulses(unsigned int ch);
/* Test hook: while on, that channel's relay write fails and the relays read back unknown. */
void             fpga_afe_test_fail(unsigned int ch, bool on);
/* Last applied settings; -ENODATA if none since boot (latching relays: state unknown). */
int              fpga_afe_get(unsigned int ch, struct fpga_afe *a);

#endif /* A2K_BOARD_FPGA_H */
