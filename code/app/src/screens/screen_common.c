#include "screens/screen_common.h"
#include "screens/keys.h"
#include "a2k/dsp/scale.h"
#include <math.h>
#include <string.h>
#include <zephyr/sys/util.h>

#define LEVEL_STEP 4   /* half the trigger hysteresis band */
#define MAX_STRIP_CH 8

lv_obj_t *scr_rect(lv_obj_t *p, int x, int y, int w, int h, lv_color_t c)
{
	lv_obj_t *o = lv_obj_create(p);

	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, c, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
	return o;
}

lv_obj_t *scr_label(lv_obj_t *p, const lv_font_t *f, lv_color_t c, int x, int y, const char *t)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_pos(l, x, y);
	lv_label_set_text(l, t);
	return l;
}

void scr_set_text(lv_obj_t *l, const char *t)
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

lv_obj_t *scr_tag(lv_obj_t *p, const char *txt, lv_color_t col, int x, int y)
{
    lv_obj_t *t = lv_label_create(p);

    lv_label_set_text(t, txt);
    lv_obj_set_style_text_font(t, &aw_s12, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
    lv_obj_set_style_bg_color(t, col, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(t, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(t, 2, LV_PART_MAIN);
    lv_obj_set_pos(t, x, y);
    return t;
}

void scr_set_text_color(lv_obj_t *o, lv_color_t c)
{
    if (!lv_color_eq(lv_obj_get_style_text_color(o, LV_PART_MAIN), c)) {
        lv_obj_set_style_text_color(o, c, LV_PART_MAIN);
    }
}

void scr_set_bg_color(lv_obj_t *o, lv_color_t c)
{
    if (!lv_color_eq(lv_obj_get_style_bg_color(o, LV_PART_MAIN), c)) {
        lv_obj_set_style_bg_color(o, c, LV_PART_MAIN);
    }
}

void scr_set_tag(lv_obj_t *t, const char *txt, lv_color_t col)
{
    scr_set_text(t, txt);
    scr_set_bg_color(t, col);
}

void scr_softkeys(lv_obj_t *scr, lv_obj_t *key[4], lv_obj_t *bg[4], const char *const *txt, int y, int h)
{
	const int w = lv_obj_get_width(scr) / 4;

	for (int i = 0; i < 4; i++) {
		lv_obj_t *b = scr_rect(scr, i * w + 2, y + 2, w - 4, h - 3, lv_color_make(0xFF, 0xFF, 0xFF));

		lv_obj_set_style_radius(b, 3, LV_PART_MAIN);
		if (bg) {
			bg[i] = b;
		}
		key[i] = scr_label(scr, &aw_b16, lv_color_black(), i * w, y + 2, txt ? txt[i] : "");
		lv_obj_set_width(key[i], w);
		lv_obj_set_style_text_align(key[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
	}
}

void scr_put_strips(lv_obj_t *const *lbl, int nlbl, const lv_font_t *f, const char *set, int strips,
		    const char *t, int x0, int span)
{
	size_t n = MIN(strlen(t), (size_t)nlbl);
	int ci[MAX_STRIP_CH];
	int32_t w = 0, x;

	for (size_t i = 0; i < n; i++) {
		const char *p = strchr(set, t[i]);

		ci[i] = p ? (int)(p - set) : 0;   /* unknown -> blank */
		w += lv_font_get_glyph_width(f, 0xE000 + 16 * ci[i], 0);
	}
	x = x0 + (span - w) / 2;
	for (size_t i = 0; i < (size_t)nlbl; i++) {
		char b[MAX_STRIP_CH * 4 + 1], *o = b;

		for (int k = 0; i < n && k < strips; k++) {   /* one strip per line, as UTF-8 */
			uint32_t cp = 0xE000 + 16 * ci[i] + k;

			*o++ = (char)0xEE;
			*o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
			*o++ = (char)(0x80 | (cp & 0x3F));
			*o++ = '\n';
		}
		o[o > b ? -1 : 0] = '\0';
		scr_set_text(lbl[i], b);
		if (i < n) {
			if (lv_obj_get_style_x(lbl[i], LV_PART_MAIN) != x) {
				lv_obj_set_x(lbl[i], x);
			}
			x += lv_font_get_glyph_width(f, 0xE000 + 16 * ci[i], 0);
		}
	}
}

lv_obj_t *scr_text_page(lv_obj_t **row, int nrows, const lv_font_t *f, int x, int y0, int dy, int foot_y,
			const char *foot)
{
	lv_obj_t *s = lv_obj_create(NULL);

	lv_obj_set_style_bg_color(s, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s, 0, LV_PART_MAIN);
	for (int i = 0; i < nrows; i++) {
		row[i] = lv_label_create(s);
		if (f) {
			lv_obj_set_style_text_font(row[i], f, LV_PART_MAIN);
		}
		lv_obj_set_style_text_color(row[i], i == 0 ? lv_color_white() : lv_color_make(0xC0, 0xC0, 0xC0),
					    LV_PART_MAIN);
		lv_obj_set_pos(row[i], x, y0 + i * dy);
		lv_label_set_text(row[i], "");
	}
	lv_obj_set_style_text_color(row[nrows - 1], lv_color_make(0x80, 0x80, 0x80), LV_PART_MAIN);
	lv_obj_set_pos(row[nrows - 1], x, foot_y);
	lv_label_set_text(row[nrows - 1], foot);
	lv_screen_load(s);
	return s;
}

int scr_scope_key(uint8_t key)
{
	uint8_t level, edge, tb;

	scope_acq_get_trigger(&level, &edge);
	switch (key) {
	case KEY_UP:
		scope_acq_set_trigger(MIN(level + LEVEL_STEP, SCOPE_ACQ_LEVEL_MAX), edge);
		return SCR_KEY_TRIG;
	case KEY_DOWN:
		scope_acq_set_trigger(MAX(level - LEVEL_STEP, SCOPE_ACQ_LEVEL_MIN), edge);
		return SCR_KEY_TRIG;
	case KEY_RIGHT:
	case KEY_LEFT:
		tb = scope_acq_get_timebase();
		if (key == KEY_RIGHT && tb + 1 < a2k_tb_count) {
			scope_acq_set_timebase(tb + 1);
		} else if (key == KEY_LEFT && tb > 0) {
			scope_acq_set_timebase(tb - 1);
		}
		return SCR_KEY_TB;
	default:
		return SCR_KEY_NONE;
	}
}

void scr_frame_window(const struct scope_frame *f, float *first, float *w, int *i0, int *i1)
{
	*w = (float)A2K_HDIV * (float)a2k_tb_ns[f->tb] * 1e-9f / f->ts;
	*first = SCOPE_ACQ_TRIG_INDEX - *w / 2.0f;
	*i1 = MIN(FPGA_CAPTURE_DEPTH - 1, (int)floorf(*first + *w));
	*i0 = MAX(MAX(0, (int)ceilf(*first)), f->valid_from);   /* roll: points before valid_from don't exist yet */
}
