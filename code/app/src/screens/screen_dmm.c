/* DMM screen: large text readout, bar graph, min/max, softkeys; dark and light themes.
 * Keys: F1/DOWN next function, UP previous, F2 REL, F3 or Run/Pause HOLD (HOLD LED), F4 clear min/max, ENTER theme.
 * The meter only auto-ranges; REL and HOLD are software (awto-2000#240). */
#include "screens/screen_dmm.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/dmm.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/leds.h"
#include "screens/ui_overlay.h"
#include <zephyr/kernel.h>
#include "screens/dmm_text.h"
#include "fonts/aw_font_syms.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lvgl.h>
#include <math.h>

#define SCR_W   320
#define SCR_H   240
#define BAR_H   22
#define SEP_H   2
#define KEYS_H  26
#define KEYS_Y  (SCR_H - KEYS_H)
#define BARG_Y  138
#define FULL    4000   /* CS7721 4000-count: bar full scale */

/* Readout fonts, Noto Sans Condensed Bold " -.0-9L", in 16-row strips (code/scripts/font_to_lvgl.py
 * --tight ".-" --pad 3 --digits-pad 1 --strips 16): "0.000" fills 320 px at 150; "-0.000" needs 128.
 * A character is a label of strip lines; strips keep LVGL's per-band glyph decode short. */
LV_FONT_DECLARE(font_dmm_pos);
LV_FONT_DECLARE(font_dmm_neg);
extern const char font_dmm_pos_chars[], font_dmm_neg_chars[];
extern const uint8_t font_dmm_pos_strips, font_dmm_neg_strips, font_dmm_pos_ink_h, font_dmm_neg_ink_h;
#define POS_Y   24   /* ink right under the top bar */
#define NEG_Y   (POS_Y + (font_dmm_pos_ink_h - font_dmm_neg_ink_h) / 2)
#define STRIP_CP(ci, k) (0xE000 + 16 * (ci) + (k))

static const struct theme {
	lv_color_t bg, bar, sep, value, text, on, track;
} s_theme[3] = {
	/* dark: all text bright on black (Dan, 2026-12-14) */
	{ LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x18, 0x18, 0x18), LV_COLOR_MAKE(0x50, 0x50, 0x50),
	  LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), LV_COLOR_MAKE(0xFF, 0xFF, 0xFF),
	  LV_COLOR_MAKE(0x40, 0xFF, 0x60), LV_COLOR_MAKE(0x08, 0x08, 0x08) },
	/* light */
	{ LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), LV_COLOR_MAKE(0xD8, 0xD8, 0xD8), LV_COLOR_MAKE(0x90, 0x90, 0x90),
	  LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x00, 0x00, 0x00),
	  LV_COLOR_MAKE(0x00, 0x80, 0x00), LV_COLOR_MAKE(0xC8, 0xC8, 0xC8) },
	/* current mode (awto-2000#256): bright red, black text (5.2:1 on red; white is 4.0:1) */
	{ LV_COLOR_MAKE(0xFF, 0x00, 0x00), LV_COLOR_MAKE(0xC0, 0x00, 0x00), LV_COLOR_MAKE(0x00, 0x00, 0x00),
	  LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0x00, 0x00, 0x00),
	  LV_COLOR_MAKE(0x00, 0x00, 0x00), LV_COLOR_MAKE(0xA0, 0x00, 0x00) },
};
static uint8_t s_light;   /* kept across visits */
static bool s_rebuild;
static bool s_cur;   /* theme shown is the current-mode one */
#define T (&s_theme[s_cur ? 2 : s_light])

/* One label per character: a tall glyph is re-decoded in every render band it crosses, and a
 * narrow invalidated area gets tall bands, so only changed characters redraw in few bands. */
#define VAL_CH  7
static lv_obj_t *s_scr, *s_ch[VAL_CH];
static const lv_font_t *s_vfont;
static lv_obj_t *s_tags, *s_unit, *s_bar, *s_minmax, *s_maxl, *s_info, *s_key[4], *s_keybg[4];
/* softkeys match the physical buttons: black on white in both themes (Dan, 2026-12-14) */
#define KEY_BG   lv_color_make(0xFF, 0xFF, 0xFF)
#define KEY_ON   lv_color_make(0x40, 0xD0, 0x60)
#define KEY_TEXT lv_color_make(0x00, 0x00, 0x00)
static uint32_t s_seen, s_refuse_seen, s_refuse_until;
static bool s_stale;   /* "----" is on the display */
static bool s_skip_cur;   /* after a refusal the next step jumps over A/mA */
static char s_refuse_msg[40];
static bool s_hold, s_hold_drawn, s_rel, s_rel_arm, s_mm_valid;
static float s_rel_v, s_min, s_max;   /* base units */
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

static void set_text(lv_obj_t *l, const char *t)   /* LVGL redraws even an unchanged string */
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

static lv_obj_t *label(lv_obj_t *p, lv_color_t c, lv_align_t a, int x, int y, const char *t)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_style_text_font(l, &aw_b16, LV_PART_MAIN);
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
static float to_val(const struct dmm_reading *r) { return r->count * a2k_pow10f(r->exp10); }
static int64_t to_count(float v, const struct dmm_reading *r) { return lroundf(v / a2k_pow10f(r->exp10)); }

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
	leds_run_set(!s_hold);   /* green = live, red (HOLD LED) = frozen */
	s_hold_drawn = s_hold;
}

bool screen_dmm_hold(void) { return s_hold; }
void screen_dmm_hold_set(bool hold) { s_hold = hold; }

static void reset_stats(void)
{
	s_mm_valid = false;
	lv_label_set_text(s_minmax, "");
	lv_label_set_text(s_maxl, "");
}

static void show_func(void)
{
	lv_label_set_text(s_info, dmm_func_name(dmm_func_get()));   /* until the first frame */
	s_rel = s_rel_arm = false;
	reset_stats();
	show_keys();
}

void screen_dmm_enter(void *ctx)
{
	static const char *const keys[4] = { "FUNC", "REL", "HOLD", "CLEAR" };

	ARG_UNUSED(ctx);
	s_cur = dmm_is_current_mode();
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, T->bg, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);

	rect(s_scr, 0, 0, SCR_W, BAR_H, T->bar);
	/* top bar: meter annunciators left, unit right; the function shows as unit + AC/DC */
	s_tags = label(s_scr, T->text, LV_ALIGN_TOP_LEFT, 4, 0, "");
	s_unit = label(s_scr, T->text, LV_ALIGN_TOP_RIGHT, -4 - UI_OVERLAY_W, 0, "");
	sep(BAR_H);

	for (int i = 0; i < VAL_CH; i++) {
		s_ch[i] = label(s_scr, T->value, LV_ALIGN_TOP_LEFT, 0, POS_Y, "");
		lv_obj_set_style_text_font(s_ch[i], &font_dmm_pos, LV_PART_MAIN);
	}
	s_vfont = &font_dmm_pos;

	s_bar = lv_bar_create(s_scr);
	lv_obj_set_pos(s_bar, 10, BARG_Y);
	lv_obj_set_size(s_bar, SCR_W - 20, 10);
	lv_bar_set_range(s_bar, 0, FULL);
	lv_obj_set_style_radius(s_bar, 0, LV_PART_MAIN);
	lv_obj_set_style_radius(s_bar, 0, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(s_bar, T->track, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(s_bar, T->value, LV_PART_INDICATOR);
	s_minmax = label(s_scr, T->text, LV_ALIGN_TOP_LEFT, 10, BARG_Y + 12, "");   /* MIN, left */
	s_maxl = label(s_scr, T->text, LV_ALIGN_TOP_RIGHT, -10, BARG_Y + 12, "");    /* MAX, right */
	s_info = label(s_scr, T->text, LV_ALIGN_TOP_MID, 0, BARG_Y + 36, "waiting for meter");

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
		leds_run_set(true);
	}
}

static void step_func(int dir)
{
	enum dmm_func f = (enum dmm_func)((dmm_func_get() + DMM_FN_COUNT + dir) % DMM_FN_COUNT);

	while (s_skip_cur && dmm_func_is_current(f)) {
		f = (enum dmm_func)((f + DMM_FN_COUNT + dir) % DMM_FN_COUNT);
	}
	s_skip_cur = false;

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
	case KEY_RUN:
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

/* lay the string out centred, one character per label; touch only what changed */
static void put_value(const char *t, bool neg)
{
	const lv_font_t *f = neg ? &font_dmm_neg : &font_dmm_pos;
	const char *set = neg ? font_dmm_neg_chars : font_dmm_pos_chars;
	int strips = neg ? font_dmm_neg_strips : font_dmm_pos_strips;
	size_t n = MIN(strlen(t), VAL_CH);
	int ci[VAL_CH];
	int32_t w = 0, x;

	for (size_t i = 0; i < n; i++) {
		const char *p = strchr(set, t[i]);

		ci[i] = p ? (int)(p - set) : 0;   /* unknown -> blank */
		w += lv_font_get_glyph_width(f, STRIP_CP(ci[i], 0), 0);
	}
	x = (SCR_W - w) / 2;
	for (size_t i = 0; i < VAL_CH; i++) {
		char b[8 * 4 + 1], *o = b;

		for (int k = 0; i < n && k < strips; k++) {   /* U+E000.. as UTF-8, one strip per line */
			uint32_t cp = STRIP_CP(ci[i], k);

			*o++ = (char)0xEE;
			*o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
			*o++ = (char)(0x80 | (cp & 0x3F));
			*o++ = '\n';
		}
		o[o > b ? -1 : 0] = '\0';
		if (f != s_vfont) {
			lv_obj_set_style_text_font(s_ch[i], f, LV_PART_MAIN);
			lv_obj_set_y(s_ch[i], neg ? NEG_Y : POS_Y);
		}
		set_text(s_ch[i], b);
		if (i < n) {
			if (lv_obj_get_style_x(s_ch[i], LV_PART_MAIN) != x) {
				lv_obj_set_x(s_ch[i], x);
			}
			x += lv_font_get_glyph_width(f, STRIP_CP(ci[i], 0), 0);
		}
	}
	s_vfont = f;
}

static void show_value(int64_t c, const struct dmm_reading *r, bool ol)
{
	char t[24];
	int64_t mag = c < 0 ? -c : c;

	ol = ol || mag > 9999;
	bool neg = !ol && c < 0;   /* "-0.000" only fits in the smaller font */

	if (ol) {
		put_value("0L", false);   /* as the meter LCD shows it; no "O" glyph keeps the A8 buffer small */
	} else {
		fmt_count(t, sizeof(t), c, r);
		put_value(t, neg);
	}
	lv_bar_set_value(s_bar, ol ? FULL : (int32_t)MIN(mag, FULL), LV_ANIM_OFF);
}

static void update_minmax(float nv, const struct dmm_reading *r)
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
	char b[32];

	snprintf(b, sizeof(b), "MIN %s", lo);
	set_text(s_minmax, b);
	snprintf(b, sizeof(b), "MAX %s", hi);
	set_text(s_maxl, b);
}

void screen_dmm_render(void *ctx)
{
	static const char *const tag_names[] = { AW_SYM_AC, AW_SYM_DC, "AUTO", AW_SYM_DIODE, AW_SYM_CONT, NULL, NULL, "BAT" };
	struct dmm_reading r;
	uint32_t seq = 0;
	char tags[48] = "";
	size_t n = 0;

	ARG_UNUSED(ctx);
	if (!s_scr) {
		return;
	}
	if (s_cur != dmm_is_current_mode()) {
		s_rebuild = true;
	}
	if (s_rebuild) {
		s_rebuild = false;
		bool hold = s_hold;

		screen_dmm_exit(NULL);
		screen_dmm_enter(NULL);
		s_hold = hold;
		show_keys();
	}
	int32_t mv;
	uint32_t refusals = dmm_guard_refusals(&mv);

	if (refusals != s_refuse_seen) {   /* shown for 3 s: long enough to read, short enough not to stick */
		s_refuse_seen = refusals;
		s_refuse_until = k_uptime_get_32() + 3000;
		s_skip_cur = true;
		if (mv < 0) {
			snprintf(s_refuse_msg, sizeof(s_refuse_msg), "A refused: input over range");
		} else {
			snprintf(s_refuse_msg, sizeof(s_refuse_msg), "A refused: %d.%02d V on input",
				 mv / 1000, mv % 1000 / 10);
		}
	}
	bool refusing = (int32_t)(s_refuse_until - k_uptime_get_32()) > 0;

	if (refusing) {
		set_text(s_info, s_refuse_msg);
	}
	if (s_hold != s_hold_drawn) {   /* set from SCPI */
		show_keys();
	}
	int rc = dmm_reading_fresh(&r, &seq);

	if (rc == -ETIMEDOUT && !s_hold) {   /* meter stopped sending: not a live reading */
		if (!s_stale) {
			s_stale = true;
			put_value("----", false);
			lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
			set_text(s_info, "no meter frames");
		}
		return;
	}
	if (rc == -ESTALE && !s_hold) {   /* function switch running */
		return;
	}
	if (rc == -EAGAIN || (seq == s_seen && !s_stale) || s_hold) {
		return;
	}
	s_stale = false;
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
	float nv = to_val(&r) - (s_rel ? s_rel_v : 0);

	show_value(ol ? 0 : to_count(nv, &r), &r, ol);
	if (!ol) {
		update_minmax(nv, &r);
	}
	char u[16];

	dmm_unit_text(&r, u, sizeof(u));
	set_text(s_unit, u);
	for (int i = 0; i < ARRAY_SIZE(tag_names); i++) {
		if (tag_names[i] && (r.flags & BIT(i))) {
			n += snprintf(&tags[n], sizeof(tags) - n, "%s%s", n ? "  " : "", tag_names[i]);
		}
	}
	if (s_rel) {
		n += snprintf(&tags[n], sizeof(tags) - n, "%sREL", n ? "  " : "");
	}
	set_text(s_tags, tags);
	set_text(s_info, refusing ? s_refuse_msg : "");
	s_last = r;
}

const a2k_screen_ops_t screen_dmm_ops = {
	.on_enter  = screen_dmm_enter,
	.on_exit   = screen_dmm_exit,
	.on_key    = screen_dmm_key,
	.on_render = screen_dmm_render,
};
