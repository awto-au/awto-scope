/* CS7721 / FS9721_LP3 DMM frame decode. Pure C, host-tested (lib/tests/test_fs9721.c). */
#ifndef A2K_DSP_FS9721_H
#define A2K_DSP_FS9721_H

#include <stddef.h>
#include <stdint.h>

/* CS7721 / FS9721_LP3 serial frame: 14 bytes, byte i = (i+1) << 4 | 4 LCD-segment bits */
#define DMM_FRAME_LEN 14
#define DMM_DIGITS    4
#define DMM_DIGIT_BLANK 0xFFu

enum dmm_status {
	DMM_OK = 0,
	DMM_OVERLOAD,     /* "OL" on the LCD; unit and flags are still valid */
	DMM_INVALID,      /* a digit segment pattern that is not a digit */
};

enum dmm_unit {
	DMM_UNIT_NONE = 0,
	DMM_UNIT_VOLT,
	DMM_UNIT_AMPERE,
	DMM_UNIT_OHM,
	DMM_UNIT_FARAD,
	DMM_UNIT_HERTZ,
	DMM_UNIT_PERCENT,
};

#define DMM_FLAG_AC    (1u << 0)
#define DMM_FLAG_DC    (1u << 1)
#define DMM_FLAG_AUTO  (1u << 2)
#define DMM_FLAG_DIODE (1u << 3)
#define DMM_FLAG_BEEP  (1u << 4)
#define DMM_FLAG_HOLD  (1u << 5)
#define DMM_FLAG_REL   (1u << 6)
#define DMM_FLAG_BAT   (1u << 7)   /* low-battery annunciator */

struct dmm_reading {
	enum dmm_status status;
	int32_t count;            /* signed displayed digits, e.g. -1234 for "-1.234" */
	int8_t exp10;             /* value = count * 10^exp10 (decimal point and prefix applied) */
	uint8_t frac_digits;      /* digits after the decimal point, 0..3 */
	int8_t prefix_exp10;      /* unit prefix: -9 n, -6 u, -3 m, 0, 3 k, 6 M */
	enum dmm_unit unit;
	uint16_t flags;           /* DMM_FLAG_* */
	uint8_t digits[DMM_DIGITS];   /* 0..9, DMM_DIGIT_BLANK, most significant first */
};

/* Decode 14 frame nibbles (FS9721_LP3 datasheet section 13). */
int dmm_decode(const uint8_t nib[DMM_FRAME_LEN], struct dmm_reading *out);
/* "-1.234 kOhm" style text; returns snprintf's result. */
int dmm_reading_format(const struct dmm_reading *r, char *buf, size_t len);
const char *dmm_unit_name(enum dmm_unit unit);

#endif /* A2K_DSP_FS9721_H */
