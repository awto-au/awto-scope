/* Diag Fonts page (awto-2000#159): page 0 lists every linked font, pages 1.. render one sample
 * each. F1 = time 20 forced refreshes of the sample (includes the LCD flush, same for all). */
#include "screens/screen_fonts.h"
#include "screens/screen_diagpage.h"
#include "screens/keys.h"
#include "fonts/aw_fonts.h"
#include "fonts/aw_font_syms.h"
#include "a2k/ui/screen_mgr.h"
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <lvgl.h>

#define TIME_RUNS 20   /* enough to average out the one-off cache/alloc cost, short enough to be unnoticed */
#define N_BUILTIN 2

static lv_obj_t *s_scr, *s_body, *s_sample, *s_note;
static int s_page;
static uint32_t s_us;

static const lv_font_t *const s_builtin[N_BUILTIN] = { &lv_font_unscii_8, &lv_font_montserrat_14 };
static const char *const s_builtin_name[N_BUILTIN] = { "lv_unscii_8", "lv_montserrat_14" };

/* LVGL-built fonts: bitmap + glyph table estimate (kerning/cmap excluded) */
static uint32_t builtin_bytes(const lv_font_t *f, unsigned int *bpp)
{
	const lv_font_fmt_txt_dsc_t *d = f->dsc;
	uint32_t n = 0;

	for (unsigned int i = 0; i < d->cmap_num; i++) {
		n += d->cmaps[i].list_length ? d->cmaps[i].list_length : d->cmaps[i].range_length;
	}
	const lv_font_fmt_txt_glyph_dsc_t *g = &d->glyph_dsc[n];

	*bpp = d->bpp;
	return g->bitmap_index + (g->box_w * g->box_h * d->bpp + 7) / 8 + (n + 1) * sizeof(*g);
}

static void table_text(char *o, size_t n)
{
	size_t k = snprintf(o, n, "FONTS  name            px bpp  flash B\n");

	for (unsigned int i = 0; i < aw_fonts_n && k < n; i++) {
		const aw_font_info_t *f = &aw_fonts[i];

		k += snprintf(o + k, n - k, "%u %-15s %3u %3u %7u\n", i + 1, f->name, f->px, f->bpp, f->flash);
	}
	for (int i = 0; i < N_BUILTIN && k < n; i++) {
		unsigned int bpp;
		uint32_t b = builtin_bytes(s_builtin[i], &bpp);

		k += snprintf(o + k, n - k, "- %-15s %3d %3u %6u~\n", s_builtin_name[i],
			      (int)lv_font_get_line_height(s_builtin[i]), bpp, b);
	}
	snprintf(o + k, n - k, "\nLEFT/RIGHT page, ENTER back\n~ bitmap+glyph table only");
}

static void show(void)
{
	char buf[640];

	lv_obj_add_flag(s_sample, LV_OBJ_FLAG_HIDDEN);
	if (s_page == 0) {
		table_text(buf, sizeof(buf));
		lv_label_set_text(s_body, buf);
		lv_label_set_text(s_note, "");
		return;
	}
	const aw_font_info_t *f = &aw_fonts[s_page - 1];

	snprintf(buf, sizeof(buf), "%d/%u %s  %u px  %s  %u B", s_page, aw_fonts_n, f->name, f->px,
		 f->bpp == 16 ? "RGB565" : f->bpp == 8 ? "A8" : f->bpp == 4 ? "A4" : f->bpp == 2 ? "A2" : "A1",
		 f->flash);
	lv_label_set_text(s_body, buf);
	if (f->sample[0]) {
		lv_obj_remove_flag(s_sample, LV_OBJ_FLAG_HIDDEN);
		lv_obj_set_style_text_font(s_sample, f->font, LV_PART_MAIN);
		lv_label_set_text(s_sample, f->sample);
		lv_obj_set_pos(s_sample, 4, 40);
		snprintf(buf, sizeof(buf), "F1 = time refresh\n%s",
			 s_us ? "" : "(not timed)");
		if (s_us) {
			snprintf(buf, sizeof(buf), "F1 = time refresh\nlast: %u us per refresh", s_us);
		}
		lv_label_set_text(s_note, buf);
	} else {
		lv_label_set_text(s_note, "strip font: drawn by screen_dmm.c");
	}
}

static void time_sample(void)
{
	uint32_t t0 = k_cycle_get_32();

	for (int i = 0; i < TIME_RUNS; i++) {
		lv_obj_invalidate(s_sample);
		lv_refr_now(NULL);
	}
	s_us = k_cyc_to_us_floor32(k_cycle_get_32() - t0) / TIME_RUNS;
}

static lv_obj_t *mk(lv_obj_t *p, const lv_font_t *f, int y)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_pos(l, 4, y);
	return l;
}

static void fonts_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);
	lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	s_body = mk(s_scr, &lv_font_unscii_8, 4);
	s_sample = mk(s_scr, &lv_font_unscii_8, 40);
	s_note = mk(s_scr, &lv_font_unscii_8, 200);
	s_page = 0;
	s_us = 0;
	show();
	lv_screen_load(s_scr);
}

static void fonts_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void fonts_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_LEFT:
	case KEY_UP:    s_page = (s_page + aw_fonts_n) % (aw_fonts_n + 1); s_us = 0; break;
	case KEY_RIGHT:
	case KEY_DOWN:  s_page = (s_page + 1) % (aw_fonts_n + 1); s_us = 0; break;
	case KEY_F1:    if (s_page) { time_sample(); } break;
	case KEY_MENU:
	case KEY_ENTER: a2k_screen_set_root(&screen_diagpage_ops, NULL); return;
	default:        return;
	}
	show();
}

const a2k_screen_ops_t screen_fonts_ops = {
	.on_enter = fonts_enter,
	.on_exit  = fonts_exit,
	.on_key   = fonts_key,
};
