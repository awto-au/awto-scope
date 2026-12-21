/* Per-channel gain trim of ADC codes from the unit's stored (stock) calibration.
 * Source: volt-cal float table, docs/hantek/firmware-calibration.md section 2. */
#ifndef A2K_DSP_CAL_H
#define A2K_DSP_CAL_H

#include <stddef.h>
#include <stdint.h>

#define A2K_CAL_MODES    2    /* 0 single-channel, 1 dual-channel acquisition */
#define A2K_CAL_CHANNELS 2
#define A2K_CAL_STEPS    10   /* OEM V/div steps, 10 mV .. 10 V */
#define A2K_CAL_UNITY    0x8000u   /* Q15 1.0 */

struct a2k_cal {
	uint16_t gain[A2K_CAL_MODES][A2K_CAL_CHANNELS][A2K_CAL_STEPS];   /* Q15 */
};

void a2k_cal_unity(struct a2k_cal *c);
/* idx = mode * 20 + ch * 10 + step, as stored; a NaN or out-of-range float becomes unity. */
void a2k_cal_set_gain(struct a2k_cal *c, unsigned int idx, float g);
/* OEM V/div step index for mv per div, -1 if not an OEM step. */
int  a2k_cal_step(uint16_t mv_per_div);
/* Offset DAC words per ADC code at the OEM step (stock typical; the cal measures only the zero word). */
float a2k_cal_words_per_code(int step);
/* Gain for the setting; unity for a bad mode/ch/step. */
uint16_t a2k_cal_gain(const struct a2k_cal *c, unsigned int mode, unsigned int ch, int step);
/* code -> corrected code about A2K_ZERO_CODE (128), unclamped; _inv undoes it. */
int  a2k_cal_fwd(uint16_t gain, int code);
int  a2k_cal_inv(uint16_t gain, int code);
/* In place, clamped to 0..255. */
void a2k_cal_apply(uint16_t gain, uint8_t *s, size_t n);

/* Per-ADC trim of the interleaved pair (awto-2000#318): ADC B (odd ring bytes) mapped onto ADC A's scale,
 * b' = 128 + g * (b - 128) + add. g Q15 (0x8000 = 1), add in 1/16 code. A is the reference and is not touched. */
#define A2K_ADC_FRAC 4
struct a2k_adc_b {
	uint16_t g_q15;
	int32_t  add;
};
uint8_t a2k_adc_b_apply(const struct a2k_adc_b *t, uint8_t b);
/* add that makes B's mean (sum_b / cnt_b) equal A's under gain g; 1/16 code. */
int32_t a2k_adc_b_balance(uint16_t g_q15, int64_t sum_a, uint32_t cnt_a, int64_t sum_b, uint32_t cnt_b);

#endif /* A2K_DSP_CAL_H */
