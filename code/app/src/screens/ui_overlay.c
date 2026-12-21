/* Battery gauge + power-off dialog on the LVGL top layer (awto-2000#280).
 * Gauge is one object with a draw callback, to spare the small LVGL heap. */
#include "screens/ui_overlay.h"
#include "a2k_board/power.h"
#include <stdio.h>
#include <zephyr/kernel.h>
#include <lvgl.h>

#define BODY_W   24
#define BODY_H   12
#define BAR_W     3
#define BAR_GAP   1
#define OBJ_W    UI_OVERLAY_W
#define OBJ_H    16
#define BLINK_MS 500   /* charging sweep and empty-battery blink */

static lv_obj_t *s_gauge, *s_dlg, *s_dlg_lbl;
static uint32_t s_sig = UINT32_MAX;   /* what is drawn now: level, usb, charging, blink phase */
static uint8_t s_dlg_s;
static enum power_why s_dlg_why;

static void fill(lv_layer_t *l, int x, int y, int w, int h, lv_color_t c)
{
	lv_draw_rect_dsc_t d;
	lv_area_t a = { x, y, x + w - 1, y + h - 1 };

	lv_draw_rect_dsc_init(&d);
	d.bg_color = c;
	d.bg_opa = LV_OPA_COVER;
	lv_draw_rect(l, &d, &a);
}

static void gauge_draw(lv_event_t *e)
{
	lv_layer_t *l = lv_event_get_layer(e);
	lv_area_t o;
	const struct power_state *p = power_state();
	bool phase = (k_uptime_get() / BLINK_MS) & 1;
	bool full = p->usb && !p->charging;
	int bars = full ? POWER_LEVELS : p->level;
	lv_color_t col = bars >= 3 ? lv_color_make(0x40, 0xE0, 0x60)
			 : bars == 2 ? lv_color_make(0xFF, 0xD0, 0x00) : lv_color_make(0xFF, 0x30, 0x30);

	lv_obj_get_coords(s_gauge, &o);
	fill(l, o.x1, o.y1, OBJ_W, OBJ_H, lv_color_black());
	int bx = o.x1 + 1, by = o.y1 + 2;

	fill(l, bx, by, BODY_W, BODY_H, lv_color_white());                  /* outline */
	fill(l, bx + BODY_W, by + 3, 2, BODY_H - 6, lv_color_white());      /* tip */
	fill(l, bx + 1, by + 1, BODY_W - 2, BODY_H - 2, lv_color_black());
	if (p->absent) {   /* red slash: no battery fitted */
		for (int i = 0; i < BODY_H - 4; i++) {
			fill(l, bx + 4 + i * 2, by + BODY_H - 3 - i, 3, 2, lv_color_make(0xFF, 0x30, 0x30));
		}
		return;
	}
	if (!p->valid) {
		return;
	}
	for (int i = 0; i < POWER_LEVELS; i++) {
		bool on = i < bars || (p->charging && i == bars && phase);

		if (bars == 0 && !p->usb && i == 0) {
			on = phase;   /* empty: first bar blinks */
		}
		if (on) {
			fill(l, bx + 2 + i * (BAR_W + BAR_GAP), by + 2, BAR_W, BODY_H - 4, col);
		}
	}
}

static void dialog_sync(const struct power_state *p)
{
	if (p->why == POWER_WHY_NONE) {
		if (s_dlg) {
			lv_obj_delete(s_dlg);
			s_dlg = s_dlg_lbl = NULL;
		}
		s_dlg_s = 0;
		return;
	}
	if (!s_dlg) {
		s_dlg = lv_obj_create(lv_layer_top());
		lv_obj_remove_style_all(s_dlg);
		lv_obj_set_size(s_dlg, 220, 56);
		lv_obj_align(s_dlg, LV_ALIGN_CENTER, 0, 0);
		lv_obj_set_style_bg_color(s_dlg, lv_color_black(), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(s_dlg, LV_OPA_COVER, LV_PART_MAIN);
		lv_obj_set_style_border_color(s_dlg, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_style_border_width(s_dlg, 2, LV_PART_MAIN);
		s_dlg_lbl = lv_label_create(s_dlg);
		lv_obj_set_style_text_color(s_dlg_lbl, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_style_text_align(s_dlg_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
		lv_obj_align(s_dlg_lbl, LV_ALIGN_CENTER, 0, 0);
		s_dlg_s = 0;
	}
	if (p->off_in_s != s_dlg_s || p->why != s_dlg_why) {
		char b[48];
		const char *why = p->why == POWER_WHY_LOW ? "Battery low\n" : p->why == POWER_WHY_IDLE ? "Idle\n" : "";

		s_dlg_s = p->off_in_s;
		s_dlg_why = p->why;
		snprintf(b, sizeof(b), "%sPower off in %u s", why, s_dlg_s);
		lv_label_set_text(s_dlg_lbl, b);
		lv_obj_align(s_dlg_lbl, LV_ALIGN_CENTER, 0, 0);
	}
}

static void overlay_tick(void)
{
	const struct power_state *p = power_state();
	uint32_t sig = p->level | (p->usb << 3) | (p->charging << 4) | (p->valid << 5) | ((uint32_t)p->absent << 7) |
		       ((uint32_t)((k_uptime_get() / BLINK_MS) & 1) << 6);

	if (sig != s_sig && s_gauge) {
		s_sig = sig;
		lv_obj_invalidate(s_gauge);
	}
	dialog_sync(p);
}

void ui_overlay_init(void)
{
	s_gauge = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(s_gauge);
	lv_obj_set_size(s_gauge, OBJ_W, OBJ_H);
	lv_obj_set_pos(s_gauge, LV_HOR_RES - OBJ_W, 2);
	lv_obj_add_event_cb(s_gauge, gauge_draw, LV_EVENT_DRAW_MAIN, NULL);
	power_set_hook(overlay_tick);
}

void ui_overlay_gauge_show(bool show)
{
	if (s_gauge) {
		lv_obj_set_hidden(s_gauge, !show);
	}
}
