#ifndef A2K_DSP_MEASURE_H
#define A2K_DSP_MEASURE_H

#include <stdbool.h>
#include <stdint.h>

/* Measurements over one capture record, in the units the record carries:
 * ADC codes vertically, sample indices horizontally. Volts need the AFE
 * calibration, seconds the sample rate: scale at the display.
 * Algorithms ported from OpenScope-2C53T firmware/src/ui/scope_measure.c (GPL-3). */

/* Below this peak-to-peak (codes) duty/cycles/edges would be counting noise. */
#define A2K_MEASURE_MIN_PP 8u

typedef struct {
	bool     valid;          /* record had >= 2 samples */
	uint8_t  min, max, pp;
	uint8_t  pp_robust;      /* pp with a trimmed tail (>= 1 sample) off each end */
	float    mean;           /* codes */
	float    ac_rms;         /* standard deviation about the mean, codes */

	bool     level_valid;    /* pp >= A2K_MEASURE_MIN_PP; every field below needs it */
	float    duty_pct;       /* time above (min+max)/2; over whole cycles when cycles_valid */
	uint16_t cycles;         /* Schmitt crossings (hysteresis pp/8) after sample 0, max of rising/falling */
	bool     cycles_valid;   /* >= 2 crossings in one direction */
	bool     period_valid;
	float    period_samples; /* interpolated first->last crossing span / periods, both directions pooled */
	bool     rise_valid, fall_valid;
	float    rise_samples;   /* low-to-high threshold of the trimmed span, first rising edge */
	float    fall_samples;   /* high-to-low threshold, first falling edge */
} a2k_measure_t;

void a2k_measure(const uint8_t *samples, uint16_t n, a2k_measure_t *out);

#endif /* A2K_DSP_MEASURE_H */
