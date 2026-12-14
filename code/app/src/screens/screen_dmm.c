/* DMM screen: large text readout, bar graph, min/max, softkeys; dark and light themes.
 * Keys: F1/DOWN next function, UP previous, F2 REL, F3 HOLD, F4 clear min/max, ENTER theme.
 * The meter only auto-ranges; REL and HOLD are software (awto-2000#240). */
#include "screens/screen_dmm.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/dmm.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <lvgl.h>
#include <math.h>

#define SCR_W   320
#define SCR_H   240
#define BAR_H   20
#define SEP_H   2
#define KEYS_H  26
#define KEYS_Y  (SCR_H - KEYS_H)
#define BARG_Y  165
#define FULL    4000   /* CS7721 4000-count: bar full scale */

/* Readout fonts, Noto Sans Condensed Bold, " -.0-9L" only (code/scripts/font_to_lvgl.py,
 * --tight ".-" --pad 3 --digits-pad 1): "0.000" fills 320 px at 150; "-0.000" needs 128.
 * Label y puts the ink at 54..161 (pos) and centred on it (neg). */
LV_FONT_DECLARE(font_dmm_pos);
LV_FONT_DECLARE(font_dmm_neg);
LV_FONT_DECLARE(font_dmm_small);   /* Noto Sans Bold 16, subset: montserrat_14 too thin (Dan) */
#define POS_Y   (54 - 52)   /* generator: ink top 52 px below the label top */
#define NEG_Y   (62 - 45)

static const struct theme {
	lv_color_t bg, bar, sep, value, text, accent, on, track;
} s_theme[2] = {
	/* dark: all text bright on black (Dan, 2026-12-14) */
	{ LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x18, 0x18, 0x18), LV_COLOR_MAKE(0x50, 0x50, 0x50),
	  LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), LV_COLOR_MAKE(0x60, 0xE0, 0xFF),
	  LV_COLOR_MAKE(0x40, 0xFF, 0x60), LV_COLOR_MAKE(0x30, 0x30, 0x30) },
	/* light */
	{ LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), LV_COLOR_MAKE(0xD8, 0xD8, 0xD8), LV_COLOR_MAKE(0x90, 0x90, 0x90),
	  LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x00, 0x40, 0xC0),
	  LV_COLOR_MAKE(0x00, 0x80, 0x00), LV_COLOR_MAKE(0xC8, 0xC8, 0xC8) },
};
static uint8_t s_light;   /* kept across visits */
static bool s_rebuild;
#define T (&s_theme[s_light])

static lv_obj_t *s_scr, *s_value;
static lv_obj_t *s_func, *s_auto, *s_tags, *s_unit, *s_bar, *s_minmax, *s_info, *s_key[4], *s_keybg[4];
/* softkeys match the physical buttons: black on white in both themes (Dan, 2026-12-14) */
#define KEY_BG   lv_color_make(0xFF, 0xFF, 0xFF)
#define KEY_ON   lv_color_make(0x40, 0xD0, 0x60)
#define KEY_TEXT lv_color_make(0x00, 0x00, 0x00)
static uint32_t s_seen;
static bool s_hold, s_rel, s_rel_arm, s_mm_valid;
static double s_rel_v, s_min, s_max;   /* base units; soft-float at 4 frames/s is fine */
static enum dmm_unit s_unit_last;
static struct dmm_reading s_last;

static lv_obj_t *rect(lv_obj_t *p, int x, int y, int w, int h, lv_color_t c)
{
	lv_obj_t *o = lv_obj_create(p);

	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, c, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
	return o;
}

static lv_obj_t *label(lv_obj_t *p, lv_color_t c, lv_align_t a, int x, int y, const char *t)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_style_text_font(l, &font_dmm_small, LV_PART_MAIN);
	lv_obj_align(l, a, x, y);
	lv_label_set_text(l, t);
	return l;
}

static int64_t pow10i(int e)
{
	int64_t v = 1;

	while (e-- > 0) {
		v *= 10;
	}
	return v;
}

/* reading -> base units, and back to a count at the reading's own resolution */
static double to_val(const struct dmm_reading *r) { return r->count * pow(10, r->exp10); }
static int64_t to_count(double v, const struct dmm_reading *r) { return llround(v / pow(10, r->exp10)); }

static const char *prefix(int8_t e)
{
	return e == -9 ? "n" : e == -6 ? "u" : e == -3 ? "m" : e == 3 ? "k" : e == 6 ? "M" : "";
}

static void fmt_count(char *b, size_t n, int64_t c, const struct dmm_reading *r)
{
	int64_t div = pow10i(r->frac_digits), mag = c < 0 ? -c : c;

	if (r->frac_digits) {
		snprintf(b, n, "%s%d.%0*d", c < 0 ? "-" : "", (int)(mag / div), (int)r->frac_digits, (int)(mag % div));
	} else {
		snprintf(b, n, "%d", (int)c);
	}
}

static void sep(int y) { rect(s_scr, 0, y, SCR_W, SEP_H, T->sep); }

static void show_keys(void)
{
	lv_obj_set_style_bg_color(s_keybg[1], s_rel ? KEY_ON : KEY_BG, LV_PART_MAIN);
	lv_obj_set_style_bg_color(s_keybg[2], s_hold ? KEY_ON : KEY_BG, LV_PART_MAIN);
}

static void reset_stats(void)
{
	s_mm_valid = false;
	lv_label_set_text(s_minmax, "");
}

static void show_func(void)
{
	lv_label_set_text(s_func, dmm_func_name(dmm_func_get()));
	s_rel = s_rel_arm = false;
	reset_stats();
	show_keys();
}

void screen_dmm_enter(void *ctx)
{
	static const char *const keys[4] = { "FUNC", "REL", "HOLD", "CLR" };

	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, T->bg, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);

	rect(s_scr, 0, 0, SCR_W, BAR_H, T->bar);
	label(s_scr, T->text, LV_ALIGN_TOP_LEFT, 4, -1, "DMM");
	s_func = label(s_scr, T->text, LV_ALIGN_TOP_MID, 0, -1, "");
	s_auto = label(s_scr, T->accent, LV_ALIGN_TOP_RIGHT, -4, -1, "");
	sep(BAR_H);

	s_tags = label(s_scr, T->accent, LV_ALIGN_TOP_LEFT, 6, BAR_H + 4, "");
	s_value = label(s_scr, T->value, LV_ALIGN_TOP_MID, 0, POS_Y, "----");
	lv_obj_set_style_text_font(s_value, &font_dmm_pos, LV_PART_MAIN);
	s_unit = label(s_scr, T->text, LV_ALIGN_TOP_RIGHT, -6, BAR_H + 2, "");
	lv_obj_set_style_text_font(s_unit, &lv_font_montserrat_28, LV_PART_MAIN);

	s_bar = lv_bar_create(s_scr);
	lv_obj_set_pos(s_bar, 10, BARG_Y);
	lv_obj_set_size(s_bar, SCR_W - 20, 10);
	lv_bar_set_range(s_bar, 0, FULL);
	lv_obj_set_style_radius(s_bar, 0, LV_PART_MAIN);
	lv_obj_set_style_radius(s_bar, 0, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(s_bar, T->track, LV_PART_MAIN);
	lv_obj_set_style_bg_color(s_bar, T->value, LV_PART_INDICATOR);
	s_minmax = label(s_scr, T->text, LV_ALIGN_TOP_LEFT, 10, BARG_Y + 12, "");
	s_info = label(s_scr, T->text, LV_ALIGN_TOP_RIGHT, -10, BARG_Y + 12, "waiting for meter");

	sep(KEYS_Y - SEP_H);
	rect(s_scr, 0, KEYS_Y, SCR_W, KEYS_H, T->bg);
	for (int i = 0; i < 4; i++) {
		s_keybg[i] = rect(s_scr, i * SCR_W / 4 + 2, KEYS_Y + 2, SCR_W / 4 - 4, KEYS_H - 3, KEY_BG);
		lv_obj_set_style_radius(s_keybg[i], 3, LV_PART_MAIN);
		s_key[i] = label(s_scr, KEY_TEXT, LV_ALIGN_TOP_LEFT, i * SCR_W / 4, KEYS_Y + 2, keys[i]);
		lv_obj_set_width(s_key[i], SCR_W / 4);
		lv_obj_set_style_text_align(s_key[i], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
	}
	s_seen = 0;
	s_hold = false;
	show_func();
	lv_screen_load(s_scr);
}

void screen_dmm_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void step_func(int dir)
{
	enum dmm_func f = (enum dmm_func)((dmm_func_get() + DMM_FN_COUNT + dir) % DMM_FN_COUNT);

	if (dmm_func_set(f) == 0) {
		show_func();
		lv_label_set_text(s_info, "switching");
	}
}

void screen_dmm_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_F1:
	case KEY_DOWN:
		step_func(1);
		break;
	case KEY_UP:
		step_func(-1);
		break;
	case KEY_F2:   /* REL: zero on the next good reading */
		s_rel_arm = !s_rel;
		s_rel = false;
		reset_stats();
		show_keys();
		break;
	case KEY_F3:
		s_hold = !s_hold;
		show_keys();
		break;
	case KEY_F4:
		reset_stats();
		break;
	case KEY_ENTER:   /* theme: rebuilt on the LVGL thread in render */
		s_light ^= 1;
		s_rebuild = true;
		break;
	default:
		break;
	}
}

static void show_value(int64_t c, const struct dmm_reading *r, bool ol)
{
	char t[24];
	int64_t mag = c < 0 ? -c : c;

	ol = ol || mag > 9999;
	bool neg = !ol && c < 0;   /* "-0.000" only fits in the smaller font */

	lv_obj_set_style_text_font(s_value, neg ? &font_dmm_neg : &font_dmm_pos, LV_PART_MAIN);
	lv_obj_set_y(s_value, neg ? NEG_Y : POS_Y);
	if (ol) {
		lv_label_set_text(s_value, "0L");   /* as the meter LCD shows it; no "O" glyph keeps the A8 buffer small */
	} else {
		fmt_count(t, sizeof(t), c, r);
		lv_label_set_text(s_value, t);
	}
	lv_bar_set_value(s_bar, ol ? FULL : (int32_t)MIN(mag, FULL), LV_ANIM_OFF);
}

static void update_minmax(double nv, const struct dmm_reading *r)
{
	char lo[24], hi[24];

	if (!s_mm_valid) {
		s_min = s_max = nv;
		s_mm_valid = true;
	}
	s_min = MIN(s_min, nv);
	s_max = MAX(s_max, nv);
	fmt_count(lo, sizeof(lo), to_count(s_min, r), r);
	fmt_count(hi, sizeof(hi), to_count(s_max, r), r);
	lv_label_set_text_fmt(s_minmax, "MIN %s  MAX %s %s%s", lo, hi, prefix(r->prefix_exp10),
			      r->unit == DMM_UNIT_OHM ? "Ohm" : dmm_unit_name(r->unit));
}

void screen_dmm_render(void *ctx)
{
	static const char *const tag_names[] = { "AC", "DC", NULL, "DIODE", "BEEP", NULL, NULL, "BAT" };
	struct dmm_reading r;
	uint32_t seq = 0;
	char tags[48] = "";
	size_t n = 0;

	ARG_UNUSED(ctx);
	if (!s_scr) {
		return;
	}
	if (s_rebuild) {
		s_rebuild = false;
		bool hold = s_hold;

		screen_dmm_exit(NULL);
		screen_dmm_enter(NULL);
		s_hold = hold;
		show_keys();
	}
	int rc = dmm_reading_get(&r, &seq);

	if (rc == -EAGAIN || seq == s_seen || s_hold) {
		return;
	}
	s_seen = seq;
	if (rc == -EBADMSG) {
		lv_label_set_text(s_info, "bad frame");
		return;
	}
	bool ol = r.status == DMM_OVERLOAD;

	if (r.unit != s_unit_last) {   /* unit changed under us (function switch): drop REL/stats */
		s_unit_last = r.unit;
		s_rel = false;
		reset_stats();
		show_keys();
	}
	if (s_rel_arm && !ol) {
		s_rel_v = to_val(&r);
		s_rel = true;
		s_rel_arm = false;
		show_keys();
	}
	double nv = to_val(&r) - (s_rel ? s_rel_v : 0);

	show_value(ol ? 0 : to_count(nv, &r), &r, ol);
	if (!ol) {
		update_minmax(nv, &r);
	}
	lv_label_set_text_fmt(s_unit, "%s%s", prefix(r.prefix_exp10),
			      r.unit == DMM_UNIT_OHM ? "Ohm" : dmm_unit_name(r.unit));
	for (int i = 0; i < ARRAY_SIZE(tag_names); i++) {
		if (tag_names[i] && (r.flags & BIT(i))) {
			n += snprintf(&tags[n], sizeof(tags) - n, "%s%s", n ? "  " : "", tag_names[i]);
		}
	}
	if (s_rel) {
		n += snprintf(&tags[n], sizeof(tags) - n, "%sREL", n ? "  " : "");
	}
	lv_label_set_text(s_tags, tags);
	lv_label_set_text(s_auto, (r.flags & DMM_FLAG_AUTO) ? "AUTO" : "");
	lv_label_set_text(s_info, "");
	s_last = r;
}

const a2k_screen_ops_t screen_dmm_ops = {
	.on_enter  = screen_dmm_enter,
	.on_exit   = screen_dmm_exit,
	.on_key    = screen_dmm_key,
	.on_render = screen_dmm_render,
};
