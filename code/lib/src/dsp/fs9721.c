/* CS7721 / FS9721_LP3 frame decode: FS9721_LP3 datasheet section 13, cross-checked with
 * sigrok src/dmm/fs9721.c. OEM digit table (fw_dmm_cs7721_decode_digits 0x0802a06c) matches. */
#include "a2k/dsp/fs9721.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define SEG_L     0x68u   /* the "L" of "0L" (overload) */
#define SEG_BLANK 0x00u

static int seg_to_digit(uint8_t seg)
{
	static const uint8_t table[10] = { 0x7D, 0x05, 0x5B, 0x1F, 0x27, 0x3E, 0x7E, 0x15, 0x7F, 0x3F };

	for (int d = 0; d < 10; d++) {
		if (table[d] == seg) {
			return d;
		}
	}
	return -1;
}

#define NB(n, b) ((nib[(n)] >> (b)) & 1)

int dmm_decode(const uint8_t nib[DMM_FRAME_LEN], struct dmm_reading *out)
{
	struct dmm_reading r = { .status = DMM_OK };
	bool overload = false, invalid = false, seen_digit = false;
	int32_t count = 0;

	/* annunciators */
	r.flags |= NB(0, 3) ? DMM_FLAG_AC : 0;
	r.flags |= NB(0, 2) ? DMM_FLAG_DC : 0;
	r.flags |= NB(0, 1) ? DMM_FLAG_AUTO : 0;
	r.flags |= NB(9, 0) ? DMM_FLAG_DIODE : 0;
	r.flags |= NB(10, 0) ? DMM_FLAG_BEEP : 0;
	r.flags |= NB(11, 1) ? DMM_FLAG_REL : 0;
	r.flags |= NB(11, 0) ? DMM_FLAG_HOLD : 0;
	r.flags |= NB(12, 0) ? DMM_FLAG_BAT : 0;

	r.prefix_exp10 = NB(9, 2) ? -9 : NB(9, 3) ? -6 : NB(10, 3) ? -3 :
			 NB(9, 1) ? 3 : NB(10, 1) ? 6 : 0;
	r.unit = NB(12, 2) ? DMM_UNIT_VOLT : NB(12, 3) ? DMM_UNIT_AMPERE :
		 NB(11, 2) ? DMM_UNIT_OHM : NB(11, 3) ? DMM_UNIT_FARAD :
		 NB(12, 1) ? DMM_UNIT_HERTZ : NB(10, 2) ? DMM_UNIT_PERCENT : DMM_UNIT_NONE;

	/* digits: segment byte i = (nib[1+2i] & 7) << 4 | nib[2+2i]; bit 3 of nib[1+2i] is
	 * the sign (i=0) or a decimal point. Leading blanks read as 0. */
	for (int i = 0; i < DMM_DIGITS; i++) {
		uint8_t seg = (uint8_t)(((nib[1 + 2 * i] & 0x7) << 4) | (nib[2 + 2 * i] & 0xF));
		int d = seg_to_digit(seg);

		if (seg == SEG_L) {
			overload = true;
			r.digits[i] = DMM_DIGIT_BLANK;
		} else if (seg == SEG_BLANK) {   /* stock whitelists blank in any position */
			r.digits[i] = DMM_DIGIT_BLANK;
		} else if (d >= 0) {
			r.digits[i] = (uint8_t)d;
			seen_digit = true;
			count = count * 10 + d;
			continue;
		} else {
			invalid = !overload;
			r.digits[i] = DMM_DIGIT_BLANK;
		}
		count *= 10;
	}

	/* Decimal point: exactly one of these, else none. Defaults to 0 every frame
	 * (the OEM USB packer left a stale value, awto-2000#208). */
	r.frac_digits = NB(3, 3) ? 3 : NB(5, 3) ? 2 : NB(7, 3) ? 1 : 0;
	r.count = NB(1, 3) ? -count : count;
	r.exp10 = (int8_t)(r.prefix_exp10 - r.frac_digits);

	/* Frame sanity (FS9721_LP3 / sigrok fs9721.c): RS232 bit set, at most one prefix and
	 * one unit, not AC and DC together. */
	int n_pre = NB(9, 1) + NB(9, 2) + NB(9, 3) + NB(10, 1) + NB(10, 3);
	int n_unit = NB(10, 2) + NB(11, 2) + NB(11, 3) + NB(12, 1) + NB(12, 2) + NB(12, 3);

	if (!NB(0, 0) || n_pre > 1 || n_unit > 1 || (NB(0, 3) && NB(0, 2))) {
		invalid = true;
		overload = false;
	}

	if (overload) {
		r.status = DMM_OVERLOAD;
		r.count = 0;
	} else if (invalid || !seen_digit) {
		r.status = DMM_INVALID;
	}
	*out = r;
	return r.status == DMM_OK ? 0 : r.status == DMM_OVERLOAD ? -EOVERFLOW : -EBADMSG;
}

const char *dmm_unit_name(enum dmm_unit unit)
{
	static const char * const names[] = {
		[DMM_UNIT_NONE] = "", [DMM_UNIT_VOLT] = "V", [DMM_UNIT_AMPERE] = "A",
		[DMM_UNIT_OHM] = "Ohm", [DMM_UNIT_FARAD] = "F", [DMM_UNIT_HERTZ] = "Hz",
		[DMM_UNIT_PERCENT] = "%",
	};

	return (size_t)unit < sizeof(names) / sizeof(names[0]) ? names[unit] : "?";
}

static const char *prefix_name(int8_t exp10)
{
	switch (exp10) {
	case -9: return "n";
	case -6: return "u";
	case -3: return "m";
	case 3:  return "k";
	case 6:  return "M";
	default: return "";
	}
}

int dmm_reading_format(const struct dmm_reading *r, char *buf, size_t len)
{
	const char *unit = dmm_unit_name(r->unit);
	const char *pre = prefix_name(r->prefix_exp10);

	if (r->status == DMM_OVERLOAD) {
		return snprintf(buf, len, "OL %s%s", pre, unit);
	}
	if (r->status != DMM_OK) {
		return snprintf(buf, len, "----");
	}
	uint32_t mag = (uint32_t)abs(r->count);
	uint32_t div = r->frac_digits == 3 ? 1000 : r->frac_digits == 2 ? 100 : r->frac_digits == 1 ? 10 : 1;

	if (div == 1) {
		return snprintf(buf, len, "%s%u %s%s", r->count < 0 ? "-" : "", mag, pre, unit);
	}
	return snprintf(buf, len, "%s%u.%0*u %s%s", r->count < 0 ? "-" : "", mag / div,
			r->frac_digits, mag % div, pre, unit);
}

