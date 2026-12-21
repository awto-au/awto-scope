#ifndef A2K_DSP_MEAS_ALL_H
#define A2K_DSP_MEAS_ALL_H

#include <stdbool.h>
#include <stdint.h>

/* The 19 stock scope measurements over one record. Raw results are in record units:
 * ADC codes (absolute, 128 = 0 V) vertically, samples horizontally. a2k_meas_scaled() turns one
 * into SI units given volts per code and seconds per sample. */
enum a2k_meas_item {
	A2K_M_FREQ, A2K_M_PERIOD, A2K_M_MEAN, A2K_M_MAX, A2K_M_MIN, A2K_M_PKPK,
	A2K_M_VTOP, A2K_M_VMID, A2K_M_VBASE, A2K_M_VAMP, A2K_M_RMS,
	A2K_M_OVERSHOOT, A2K_M_PRESHOOT, A2K_M_RISE, A2K_M_FALL,
	A2K_M_PWIDTH, A2K_M_NWIDTH, A2K_M_PDUTY, A2K_M_NDUTY,
	A2K_M_COUNT
};

struct a2k_meas_all {
	bool  ok[A2K_M_COUNT];   /* false: not computable from this record (flat, < 2 periods, ...) */
	float v[A2K_M_COUNT];    /* raw: codes (absolute) / samples / cycles per sample / percent */
};

void a2k_meas_all(const uint8_t *s, uint16_t n, struct a2k_meas_all *out);

/* Longest record a2k_meas_all_env() takes: n / 2 midline bytes on its stack. */
#define A2K_MEAS_ENV_MAX 256u
/* Record of (min, max) byte pairs (aw2 ring frames): timing items come from the pair midlines. */
void a2k_meas_all_env(const uint8_t *s, uint16_t n, struct a2k_meas_all *out);

/* Item name as the stock menu shows it. */
const char *a2k_meas_name(unsigned int item);
/* Scale raw v of item to SI; *unit is "V", "s", "Hz" or "%". */
float a2k_meas_scaled(unsigned int item, float v, float volts_per_code, float sample_s,
		      const char **unit);

#endif /* A2K_DSP_MEAS_ALL_H */
