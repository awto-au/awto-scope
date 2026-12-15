/* DMM reading text with the real symbols (U+00B5, U+03A9); dmm_unit_name() stays ASCII for logs. */
#ifndef DMM_TEXT_H
#define DMM_TEXT_H

#include "a2k/dsp/fs9721.h"
#include "fonts/aw_font_syms.h"
#include <stdio.h>

static inline const char *dmm_prefix(int8_t e)
{
	return e == -9 ? "n" : e == -6 ? AW_SYM_MICRO : e == -3 ? "m" : e == 3 ? "k" : e == 6 ? "M" : "";
}

static inline const char *dmm_unit_sym(enum dmm_unit u)
{
	return u == DMM_UNIT_OHM ? AW_SYM_OHM : dmm_unit_name(u);
}

/* "kΩ", "µA", "mV" */
static inline void dmm_unit_text(const struct dmm_reading *r, char *b, size_t n)
{
	snprintf(b, n, "%s%s", dmm_prefix(r->prefix_exp10), dmm_unit_sym(r->unit));
}

/* "-1.234 mV", "OL kΩ", "----" */
static inline void dmm_reading_text(const struct dmm_reading *r, char *b, size_t n)
{
	char u[8];   /* prefix + unit: at most 2 + 2 UTF-8 bytes */
	uint32_t mag = (uint32_t)(r->count < 0 ? -r->count : r->count);
	uint32_t div = r->frac_digits == 3 ? 1000 : r->frac_digits == 2 ? 100 : r->frac_digits == 1 ? 10 : 1;

	dmm_unit_text(r, u, sizeof(u));
	if (r->status == DMM_OVERLOAD) {
		snprintf(b, n, "OL %s", u);
	} else if (r->status != DMM_OK) {
		snprintf(b, n, "----");
	} else if (div == 1) {
		snprintf(b, n, "%s%u %s", r->count < 0 ? "-" : "", mag, u);
	} else {
		snprintf(b, n, "%s%u.%0*u %s", r->count < 0 ? "-" : "", mag / div, (int)(r->frac_digits % 4u), mag % div, u);
	}
}

#endif
