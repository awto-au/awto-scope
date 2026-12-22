/* aw2 digital mode (fpga/hantek/rtl/scope_capture.py): the ring holds run-length words, little endian,
 * [15:14] = (b, a) bit of every clock in the run; a clock is 2 samples, a first. Run length, by image:
 * image < 9: [13:0] = clocks - 1;  image >= 9 (a2k_dig_set_format(true)): clocks = ([10:0] + 1) << (3 * [13:11]). */
#ifndef A2K_DSP_DIG_DECODE_H
#define A2K_DSP_DIG_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Words oldest first (n_bytes even); word trig_word starts at the trigger sample. Column j shows the level at
 * sample (j - trig_col) << shift counted from the trigger sample: hi / lo, or `unknown` outside the words. */
void a2k_dig_render(const uint8_t *w, size_t n_bytes, unsigned trig_word, uint8_t *out, size_t ncols,
		    unsigned trig_col, unsigned shift, uint8_t hi, uint8_t lo, uint8_t unknown);

/* Same time axis as a2k_dig_render, but one (min, max) pair per window of 2 << shift samples: out[2j] = lowest, out[2j + 1] =
 * highest level in the window, so a pulse shorter than a column still shows. ncols is the byte count (even); the window of
 * pair j starts at sample (2j - trig_col) << shift. A window with no word in it gives (unknown, unknown). */
void a2k_dig_render_mm(const uint8_t *w, size_t n_bytes, unsigned trig_word, uint8_t *out, size_t ncols,
		       unsigned trig_col, unsigned shift, uint8_t hi, uint8_t lo, uint8_t unknown);

/* The same two renders, fed word chunks as they are read (the ring is too big to hold): init with the sample index
 * (from the trigger sample, negative before it) of the first word that will be fed, feed consecutive chunks (even
 * byte counts), then end. Output equals a2k_dig_render / a2k_dig_render_mm over the same words. */
struct a2k_dig_stream {
	uint8_t *out;
	size_t ncols;
	unsigned trig_col, shift;
	uint8_t hi, lo, unknown;
	bool mm;
	int64_t pos;      /* sample index of the next word's first sample */
	size_t j;         /* next column (mm: first column of the open pair) */
	unsigned seen;    /* mm: bit 0 low seen, bit 1 high seen in the open window */
	int sel;          /* dual: symbol bit of this channel; -1: single (a, b are two samples of a clock) */
};
void a2k_dig_stream_init(struct a2k_dig_stream *s, uint8_t *out, size_t ncols, unsigned trig_col, unsigned shift,
			 uint8_t hi, uint8_t lo, uint8_t unknown, bool mm, int64_t first_pos);
/* Dual-channel words (gateware dual + digital): one sample per clock, unit = clock; sel = symbol bit of the channel (0 = a, 1 = b). */
void a2k_dig_stream_init_dual(struct a2k_dig_stream *s, uint8_t *out, size_t ncols, unsigned trig_col, unsigned shift,
			      uint8_t hi, uint8_t lo, uint8_t unknown, bool mm, int64_t first_pos, unsigned sel);
void a2k_dig_stream_feed(struct a2k_dig_stream *s, const uint8_t *w, size_t n_bytes);
void a2k_dig_stream_end(struct a2k_dig_stream *s);
/* Word format of the image in use: false = linear 14-bit run length, true = exponent + mantissa. */
void a2k_dig_set_format(bool ext);

/* Samples of the 2-byte word at w. */
uint64_t a2k_dig_word_samples(const uint8_t *w);

/* Samples covered by words [0, n_bytes / 2). */
uint64_t a2k_dig_samples(const uint8_t *w, size_t n_bytes);

#endif
