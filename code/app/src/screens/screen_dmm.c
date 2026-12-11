#include "screens/screen_dmm.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/dmm.h"
#include <errno.h>
#include <stdio.h>
#include <lvgl.h>

#define KEY_ENTER 12   /* screen_boot.c key map */

#define COL_BG     lv_color_make(0x10, 0x10, 0x10)
#define COL_VALUE  lv_color_make(0xFF, 0xE0, 0x00)
#define COL_DIM    lv_color_make(0x80, 0x80, 0x80)
#define COL_FLAG   lv_color_make(0x40, 0xC0, 0xFF)

static lv_obj_t *s_scr;
static lv_obj_t *s_value;
static lv_obj_t *s_flags;
static lv_obj_t *s_info;
static uint32_t s_seen;

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t col,
		       lv_align_t align, int32_t x, int32_t y, const char *text)
{
	lv_obj_t *l = lv_label_create(parent);

	lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, col, LV_PART_MAIN);
	lv_obj_align(l, align, x, y);
	lv_label_set_text(l, text);
	return l;
}

void screen_dmm_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, COL_BG, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);

	label(s_scr, &lv_font_montserrat_14, COL_DIM, LV_ALIGN_TOP_LEFT, 6, 4, "DMM  CS7721");
	s_value = label(s_scr, &lv_font_montserrat_28, COL_VALUE, LV_ALIGN_CENTER, 0, -10, "----");
	s_flags = label(s_scr, &lv_font_montserrat_14, COL_FLAG, LV_ALIGN_CENTER, 0, 36, "");
	s_info = label(s_scr, &lv_font_montserrat_14, COL_DIM, LV_ALIGN_BOTTOM_LEFT, 6, -4,
		       "waiting for meter frames");
	s_seen = 0;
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

void screen_dmm_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	if (key == KEY_ENTER) {
		a2k_screen_pop();
	}
}

void screen_dmm_render(void *ctx)
{
	static const char * const names[] = { "AC", "DC", "AUTO", "DIODE", "BEEP", "HOLD", "REL", "BAT" };
	struct dmm_reading r;
	struct dmm_stats st;
	uint32_t seq = 0;
	char text[32];
	char flags[48] = "";
	size_t n = 0;

	ARG_UNUSED(ctx);
	if (!s_scr || dmm_reading_get(&r, &seq) == -EAGAIN || seq == s_seen) {
		return;
	}
	s_seen = seq;
	dmm_reading_format(&r, text, sizeof(text));
	lv_label_set_text(s_value, text);
	for (int i = 0; i < ARRAY_SIZE(names); i++) {
		if (r.flags & BIT(i)) {
			n += snprintf(&flags[n], sizeof(flags) - n, "%s%s", n ? "  " : "", names[i]);
		}
	}
	lv_label_set_text(s_flags, flags);
	dmm_stats_get(&st);
	lv_label_set_text_fmt(s_info, "frame %u   resyncs %u", seq, st.frames_bad_seq);
}

const a2k_screen_ops_t screen_dmm_ops = {
	.on_enter  = screen_dmm_enter,
	.on_exit   = screen_dmm_exit,
	.on_key    = screen_dmm_key,
	.on_render = screen_dmm_render,
};
