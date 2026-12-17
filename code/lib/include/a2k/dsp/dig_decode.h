/* aw2 digital mode (fpga/hantek/rtl/scope_capture.py): the ring holds run-length words, little endian,
 * [15:14] = (b, a) bit of every clock in the run, [13:0] = clocks - 1; a clock is 2 samples, a first. */
#ifndef A2K_DSP_DIG_DECODE_H
#define A2K_DSP_DIG_DECODE_H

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

/* Samples covered by words [0, n_bytes / 2). */
uint32_t a2k_dig_samples(const uint8_t *w, size_t n_bytes);

#endif
