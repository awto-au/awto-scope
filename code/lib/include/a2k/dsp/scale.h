/* ADC codes -> volts, sample index -> seconds, timebase steps, SI text.
 * Nominal 25 codes/div; scope frames are already gain-corrected by a2k/dsp/cal.h. */
#ifndef A2K_DSP_SCALE_H
#define A2K_DSP_SCALE_H

#include <stddef.h>
#include <stdint.h>

/* Nominal: OEM calibration targets 0 / +-100 codes = centre / +-4 div (fw_calibrate). */
#define A2K_ZERO_CODE      128
#define A2K_CODES_PER_DIV  25
#define A2K_VDIV           8      /* vertical divisions on screen */
#define A2K_HDIV           12     /* horizontal divisions on screen */
#define A2K_SAMPLE_PS      4000u  /* 250 MSa/s: AD9288 A/B slices at 125 MHz, interleaved */
#define A2K_DECIM_MAX      15     /* gateware 0x1C14 log2 limit (rtl/decimate.py) */

/* 1-2-5 timebase steps, ns/div: the stock step set. */
extern const uint64_t a2k_tb_ns[];
extern const uint8_t  a2k_tb_count;
/* Every stock step is reachable on aw2. */
#define A2K_TB_AW2_COUNT 34
/* aw2 captures roll from this step: a 12 div screen is longer than the ring at decim 15 (805 ms). */
#define A2K_TB_AW2_ROLL 22
/* Steps from this index up are drawn in roll mode (stock). */
#define A2K_TB_ROLL_FIRST 23

/* Smallest log2 decimation whose depth-sample record spans A2K_HDIV * tb_ns; -1 if none. */
int   a2k_tb_decim(uint64_t tb_ns, uint16_t depth);
/* Index of the smallest step >= ns, or -1 if ns is above the largest. */
int   a2k_tb_ceil(float ns);
/* 10^e by repeated multiply (powf() pulls in double math). */
float a2k_pow10f(int e);
/* Seconds per sample at log2 decimation d. */
float a2k_sample_s(uint8_t decim);
/* Volts per ADC code at mv_per_div. */
float a2k_volts_per_code(uint16_t mv_per_div);

/* v with an SI prefix (p..M) and 3 significant digits, e.g. "1.20V", "500mV", "85.3ns". */
void  a2k_fmt_si(char *buf, size_t n, float v, const char *unit);

#endif /* A2K_DSP_SCALE_H */
