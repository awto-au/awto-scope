/* Vehicle diagnosis menu: group list -> preset list. ENTER on a preset applies it and opens the
 * scope screen with a one-line hint. Keys: UP/DOWN move, ENTER/RIGHT/F4 open, LEFT/F1 back. */
#include "screens/screen_auto.h"
#include "screens/screen_menu.h"
#include "screens/screen_waveform.h"
#include "screens/keys.h"
#include <zephyr/kernel.h>
#include <lvgl.h>
#include <stdio.h>

#define SCR_W    320
#define SCR_H    240
#define TITLE_H  24
#define ROW_H    20
#define ROWS     8
#define HINT_Y   (TITLE_H + ROWS * ROW_H + 4)
#define KEYS_Y   (SCR_H - 20)
#define HINT_SHOW_MS 8000   /* long enough to read one line; dismissed sooner if the screen changes */
#define HINT_POLL_MS 500    /* granularity of that check */

#define COL_SEL lv_color_make(0xFF, 0xE0, 0x00)

static lv_obj_t *s_scr, *s_title, *s_hint, *s_k4, *s_row[ROWS];
static uint8_t s_level;   /* 0 groups, 1 presets; kept across visits */
static uint8_t s_gsel, s_sel;

static lv_obj_t *s_ovl;
static lv_timer_t *s_ovl_timer;
static uint32_t s_ovl_t0;

static unsigned int item_count(void)
{
	return s_level ? auto_groups[s_gsel].count : auto_group_count;
}

static void refresh(void)
{
	unsigned int n = item_count();
	unsigned int top = s_sel >= ROWS ? s_sel - ROWS + 1 : 0;   /* selected row stays visible */

	lv_label_set_text(s_title, s_level ? auto_groups[s_gsel].name : "Vehicle diagnosis");
	for (unsigned int i = 0; i < ROWS; i++) {
		unsigned int it = top + i;
		bool sel = it == s_sel;

		lv_obj_set_style_bg_opa(s_row[i], sel ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
		lv_obj_set_style_text_color(s_row[i], sel ? lv_color_black() : lv_color_white(), LV_PART_MAIN);
		if (it >= n) {
			lv_label_set_text(s_row[i], "");
		} else if (s_level) {
			lv_label_set_text(s_row[i], auto_presets[auto_groups[s_gsel].first + it].name);
		} else {
			lv_label_set_text_fmt(s_row[i], "%s  >", auto_groups[it].name);
		}
	}
	lv_label_set_text(s_k4, s_level ? "F4 Apply" : "F4 Open");
	lv_label_set_text(s_hint, s_level ? auto_presets[auto_groups[s_gsel].first + s_sel].hint
					  : "ENTER: open group");
}

static lv_obj_t *mk_label(lv_obj_t *p, const lv_font_t *f, lv_color_t c, int x, int y, int w)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_pos(l, x, y);
	if (w) {
		lv_obj_set_width(l, w);
		lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
	}
	return l;
}

static void screen_auto_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_scrollbar_mode(s_scr, LV_SCROLLBAR_MODE_OFF);

	s_title = mk_label(s_scr, &aw_b16, lv_color_make(0x40, 0xC0, 0xFF), 6, 3, SCR_W - 12);
	for (int i = 0; i < ROWS; i++) {
		lv_obj_t *l = mk_label(s_scr, &aw_b16, lv_color_white(), 0, TITLE_H + i * ROW_H, SCR_W);

		lv_obj_set_style_pad_left(l, 6, LV_PART_MAIN);
		lv_obj_set_style_bg_color(l, COL_SEL, LV_PART_MAIN);
		s_row[i] = l;
	}
	s_hint = mk_label(s_scr, &aw_s12, lv_color_make(0xC0, 0xC0, 0xC0), 6, HINT_Y, SCR_W - 12);
	lv_obj_t *k1 = mk_label(s_scr, &aw_s12, lv_color_make(0x80, 0x80, 0x80), 6, KEYS_Y + 2, 120);
	lv_obj_t *k4 = s_k4 = mk_label(s_scr, &aw_s12, lv_color_make(0x80, 0x80, 0x80), SCR_W - 126, KEYS_Y + 2, 120);

	lv_label_set_text(k1, "F1 Back");
	lv_obj_set_style_text_align(k4, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
	refresh();
	lv_screen_load(s_scr);
}

static void screen_auto_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void ovl_drop(void)
{
	if (s_ovl_timer) {
		lv_timer_delete(s_ovl_timer);
		s_ovl_timer = NULL;
	}
	if (s_ovl) {
		lv_obj_delete(s_ovl);
		s_ovl = NULL;
	}
}

static void ovl_tick(lv_timer_t *t)
{
	ARG_UNUSED(t);
	if (a2k_screen_top() != &screen_waveform_ops || lv_tick_elaps(s_ovl_t0) >= HINT_SHOW_MS) {
		ovl_drop();
	}
}

/* Hint strip on the top layer, over the scope screen's bottom bar; gone after HINT_SHOW_MS. */
static void ovl_show(const char *text)
{
	ovl_drop();
	s_ovl = lv_label_create(lv_layer_top());
	lv_obj_set_style_text_font(s_ovl, &aw_s12, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_ovl, lv_color_black(), LV_PART_MAIN);
	lv_obj_set_style_bg_color(s_ovl, COL_SEL, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_ovl, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_pad_left(s_ovl, 4, LV_PART_MAIN);
	lv_obj_set_size(s_ovl, SCR_W, 16);
	lv_obj_set_pos(s_ovl, 0, SCR_H - 16);
	lv_label_set_long_mode(s_ovl, LV_LABEL_LONG_CLIP);
	lv_label_set_text(s_ovl, text);
	s_ovl_t0 = lv_tick_get();
	s_ovl_timer = lv_timer_create(ovl_tick, HINT_POLL_MS, NULL);
}

static void apply_selected(void)
{
	uint16_t id = auto_groups[s_gsel].first + s_sel;
	struct auto_result r;
	char buf[64];

	screen_auto_apply(id, &r);
	screen_auto_hint_text(id, &r, buf, sizeof(buf));
	a2k_screen_set_root(&screen_waveform_ops, NULL);
	ovl_show(buf);
}

static void open_sel(void)
{
	if (s_level) {
		apply_selected();
		return;
	}
	s_gsel = s_sel;
	s_sel = 0;
	s_level = 1;
	refresh();
}

static void back(void)
{
	if (s_level) {
		s_sel = s_gsel;
		s_level = 0;
		refresh();
	} else {
		a2k_screen_set_root(&screen_menu_ops, NULL);
	}
}

static void screen_auto_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	unsigned int n = item_count();

	switch (key) {
	case KEY_UP:
		s_sel = s_sel ? s_sel - 1 : n - 1;
		break;
	case KEY_DOWN:
		s_sel = s_sel + 1 < n ? s_sel + 1 : 0;
		break;
	case KEY_ENTER:
	case KEY_RIGHT:
	case KEY_F4:
		open_sel();
		return;
	case KEY_LEFT:
	case KEY_F1:
		back();
		return;
	default:
		return;
	}
	refresh();
}

static void screen_auto_render(void *ctx) { ARG_UNUSED(ctx); }

const a2k_screen_ops_t screen_auto_ops = {
	.on_enter  = screen_auto_enter,
	.on_exit   = screen_auto_exit,
	.on_key    = screen_auto_key,
	.on_render = screen_auto_render,
};
