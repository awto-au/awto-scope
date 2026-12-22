/* AWG waveform math shared by the V07 table writer, the screen preview and host tests.
 * Samples are logical (+ = positive output); the V07 table wants them negated, BE. */
#ifndef A2K_DSP_AWG_WAVE_H
#define A2K_DSP_AWG_WAVE_H

#include <stdbool.h>
#include <stdint.h>

#define A2K_AWG_PTS   512      /* table length (stock) */
#define A2K_AWG_FULL  32767    /* logical sample at full scale */
#define A2K_AWG_PEAK_MAX_MV 2500   /* |offset| + peak limit, stock clamp */
#define A2K_AWG_SLOTS 4

enum a2k_awg_type {
	A2K_AWG_SQUARE,   /* same order as the stock USB type byte */
	A2K_AWG_RAMP,
	A2K_AWG_SINE,
	A2K_AWG_TRAP,
	A2K_AWG_ARB1,
	A2K_AWG_ARB2,
	A2K_AWG_ARB3,
	A2K_AWG_ARB4,
	A2K_AWG_TYPES,
};

/* duty[]: square = duty[0]; ramp symmetry = duty[0]; trapezoid rise/high/fall = duty[0..2] (percent) */
struct a2k_awg_shape {
	uint8_t type;
	uint8_t duty[3];
};

#define A2K_AWG_IS_ARB(t) ((t) >= A2K_AWG_ARB1)

/* Per-type frequency limits, Hz. */
uint32_t a2k_awg_freq_max(unsigned type);
#define A2K_AWG_FREQ_MIN 1u

/* Arrow step at hz: decade growth. */
uint32_t a2k_awg_freq_step(uint32_t hz);
/* hz moved dir (+1/-1) arrow steps of mult x step, clamped to [min, max of type]. */
uint32_t a2k_awg_freq_move(unsigned type, uint32_t hz, int dir, unsigned mult);

/* DDS word for hz at the V07 equivalent DDS clock (DDS_HZ). */
uint32_t a2k_awg_dds_word(uint32_t hz);

/* Duty fields valid (square/ramp 1..99; trapezoid each >= 1, sum <= 100)? */
bool a2k_awg_duty_ok(const struct a2k_awg_shape *s);

/* Logical sample idx (0..A2K_AWG_PTS-1) of a non-arb shape; arb types return 0. */
int16_t a2k_awg_sample(const struct a2k_awg_shape *s, unsigned idx);

#endif
