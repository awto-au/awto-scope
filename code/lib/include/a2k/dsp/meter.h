/* Meter readings from accumulated scope frames: DC mean, AC RMS, AC+DC RMS, period.
 * Integer only; samples are ADC codes about A2K_ZERO_CODE (frames are already gain-corrected). */
#ifndef A2K_DSP_METER_H
#define A2K_DSP_METER_H

#include <stdbool.h>
#include <stdint.h>

/* Keeps cnt * sumsq inside 64 bits for 256-sample frames. */
#define A2K_METER_MAX_FRAMES 128u
/* Zero trim unit: 1/16 code. */
#define A2K_METER_ZERO_Q 16

typedef struct {
	int64_t  sum;        /* sum of w * (code - 128), w in Q8 */
	uint64_t sumsq;      /* sum of w * (code - 128)^2 */
	uint64_t cnt;        /* sum of w */
	uint64_t period_q8;  /* sum of per-frame periods, samples Q8 */
	uint32_t frames;
	uint32_t periodic;   /* frames whose window was a whole number of periods */
	uint32_t period_n;   /* frames that gave a period */
} a2k_meter_acc_t;

typedef struct {
	bool     valid;
	bool     whole;      /* every frame windowed to whole periods */
	uint32_t frames;
	uint32_t n_eff;      /* effective sample count */
	int32_t  mean_uv;    /* DC mean, zero-trimmed */
	uint32_t acrms_uv;   /* RMS about the mean */
	uint32_t rms_uv;     /* RMS including DC */
	uint32_t period_q8;  /* mean period, samples Q8; 0 = none */
} a2k_meter_t;

void a2k_meter_reset(a2k_meter_acc_t *a);
/* Add one frame. period_q8 = signal period in samples Q8 (0 = unknown: window is all n). */
void a2k_meter_add(a2k_meter_acc_t *a, const uint8_t *s, uint16_t n, uint32_t period_q8);
/* uv_per_code = V/div (mV) * 40; zero_q = residual offset in 1/16 code to remove. */
void a2k_meter_result(const a2k_meter_acc_t *a, uint32_t uv_per_code, int32_t zero_q, a2k_meter_t *out);
uint32_t a2k_meter_isqrt(uint64_t x);

#endif /* A2K_DSP_METER_H */
