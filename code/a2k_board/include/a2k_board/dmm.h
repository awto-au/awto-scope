#ifndef A2K_BOARD_DMM_H
#define A2K_BOARD_DMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include "a2k_board/drv.h"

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

#define DMM_FLAG_AC    BIT(0)
#define DMM_FLAG_DC    BIT(1)
#define DMM_FLAG_AUTO  BIT(2)
#define DMM_FLAG_DIODE BIT(3)
#define DMM_FLAG_BEEP  BIT(4)
#define DMM_FLAG_HOLD  BIT(5)
#define DMM_FLAG_REL   BIT(6)
#define DMM_FLAG_BAT   BIT(7)   /* low-battery annunciator */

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

struct dmm_stats {
	uint32_t frames_ok;
	uint32_t frames_bad_seq;  /* resync events: a byte arrived out of sequence */
};

int dmm_init(void);
/* Front end (hardware builds): 74HC595 register n (0, 1) write/shadow; DC volts setup. */
void dmm_sr_write(unsigned int n, uint8_t v);
uint8_t dmm_sr_get(unsigned int n);
void dmm_dc_volts(void);
const a2k_drv_t *dmm_status(void);

/* Newest complete frame decoded. Returns 0, -EAGAIN (no frame yet) or the decode result:
 * -EOVERFLOW for DMM_OVERLOAD, -EBADMSG for DMM_INVALID. *seq gets the frame number. */
int dmm_reading_get(struct dmm_reading *out, uint32_t *seq);
/* Raw low nibbles of the newest frame. */
int dmm_frame_get(uint8_t out[DMM_FRAME_LEN]);
void dmm_stats_get(struct dmm_stats *out);

/* Decode 14 frame nibbles (FS9721_LP3 datasheet section 13). */
int dmm_decode(const uint8_t nib[DMM_FRAME_LEN], struct dmm_reading *out);
/* "-1.234 kOhm" style text; returns snprintf's result. */
int dmm_reading_format(const struct dmm_reading *r, char *buf, size_t len);
const char *dmm_unit_name(enum dmm_unit unit);

#endif /* A2K_BOARD_DMM_H */
