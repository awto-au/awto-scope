#include "screens/combined_band.h"
#include "screens/screen_common.h"
#include "a2k_board/dmm.h"
#include "screens/dmm_text.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>

#define SCR_W    320
#define BAND_Y   22
#define BAND_H   46
#define DIGIT_CX 150
#define DIGIT_Y  (BAND_Y + 3)
#define UNIT_X   232
#define C_RED    lv_color_make(0xE0, 0x00, 0x00)
#define C_RED_TX lv_color_make(0xFF, 0xC8, 0xC8)

LV_FONT_DECLARE(font_dmm_band);
extern const char font_dmm_band_chars[];
extern const uint8_t font_dmm_band_strips;
#define VAL_CH 7

static lv_obj_t *s_band, *s_ch[VAL_CH], *s_tag1, *s_tag2, *s_tag3, *s_unit;
static uint32_t s_dmm_seen;
static int s_cur = -1;   /* band drawn as current mode: -1 = not yet */
static bool s_amp_unit;   /* newest reading is in amperes */

static bool current_mode(void)
{
	/* TODO(#256): use the dmm.c current-mode accessor once dmm-current-guard lands */
	if (s_amp_unit) {
		return true;
	}
	switch (dmm_func_get()) {
	case DMM_FN_DCA: case DMM_FN_ACA: case DMM_FN_DCMA: case DMM_FN_ACMA:
		return true;
	default:
		return false;
	}
}

static void set_band(bool cur)
{
	lv_color_t sub = cur ? C_RED_TX : C_DIM;

	lv_obj_set_style_bg_color(s_band, cur ? C_RED : C_BG, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag1, sub, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag2, sub, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag3, sub, LV_PART_MAIN);
	s_cur = cur;
}

void combined_band_create(lv_obj_t *scr)
{
	s_band = scr_rect(scr, 0, BAND_Y, SCR_W, BAND_H, C_BG);
	s_tag1 = scr_label(scr, &aw_s12, C_DIM, 6, BAND_Y + 2, "DMM");
	s_tag2 = scr_label(scr, &aw_s12, C_DIM, 6, BAND_Y + 15, "");
	s_tag3 = scr_label(scr, &aw_s12, C_DIM, 6, BAND_Y + 31, "");
	for (int i = 0; i < VAL_CH; i++) {
		s_ch[i] = scr_label(scr, &font_dmm_band, lv_color_white(), 0, DIGIT_Y, "");
	}
	s_unit = scr_label(scr, &aw_u28, lv_color_white(), UNIT_X, BAND_Y - 5, "");
	scr_rect(scr, 0, BAND_Y + BAND_H, SCR_W, 1, C_SEP);
	s_dmm_seen = 0;
	s_cur = -1;
	set_band(current_mode());
	scr_set_text(s_tag2, dmm_func_name(dmm_func_get()));
}

static void put_value(const char *t)
{
	scr_put_strips(s_ch, VAL_CH, &font_dmm_band, font_dmm_band_chars, font_dmm_band_strips, t, DIGIT_CX, 0);
}

static void value_text(const struct dmm_reading *r)
{
	char t[48];
	int64_t c = r->count, mag = c < 0 ? -c : c;

	if (r->status == DMM_OVERLOAD || mag > 9999) {
		put_value("0L");
	} else if (r->frac_digits) {
		int64_t div = 1;
		int fd = MIN((int)r->frac_digits, 4);   /* 4-count meter: at most 4 digits */

		for (int i = 0; i < fd; i++) {
			div *= 10;
		}
		snprintf(t, sizeof(t), "%s%d.%0*d", c < 0 ? "-" : "", (int)(mag / div), fd, (int)(mag % div));
		put_value(t);
	} else {
		snprintf(t, sizeof(t), "%d", (int)c);
		put_value(t);
	}
}

void combined_band_render(void)
{
	struct dmm_reading r;
	uint32_t seq = 0;
	bool cur = current_mode();

	if (cur != s_cur) {
		set_band(cur);
		scr_set_text(s_tag2, dmm_func_name(dmm_func_get()));
		scr_set_text(s_tag3, "");
		put_value("");
		scr_set_text(s_unit, "");
		s_dmm_seen = 0;
	}
	int rc = dmm_reading_fresh(&r, &seq);

	if (rc == -ETIMEDOUT) {   /* meter stopped sending */
		if (s_dmm_seen != UINT32_MAX) {
			s_dmm_seen = UINT32_MAX;
			put_value("----");
			scr_set_text(s_unit, "");
		}
		return;
	}
	if (rc == -EAGAIN || rc == -ESTALE || seq == s_dmm_seen) {
		return;
	}
	s_dmm_seen = seq;
	if (rc == -EBADMSG) {
		return;
	}
	s_amp_unit = r.unit == DMM_UNIT_AMPERE;
	char t[48], u[16];

	value_text(&r);
	dmm_unit_text(&r, u, sizeof(u));
	scr_set_text(s_unit, u);
	snprintf(t, sizeof(t), "%s%s", (r.flags & BIT(0)) ? AW_SYM_AC " " : (r.flags & BIT(1)) ? AW_SYM_DC " " : "",
		 dmm_unit_sym(r.unit));
	scr_set_text(s_tag2, t);
	snprintf(t, sizeof(t), "%s%s%s", (r.flags & BIT(2)) ? "AUTO " : "", (r.flags & BIT(3)) ? AW_SYM_DIODE : "",
		 (r.flags & BIT(4)) ? AW_SYM_CONT : "");
	scr_set_text(s_tag3, t);
}
