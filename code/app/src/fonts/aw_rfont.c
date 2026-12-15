#include "fonts/aw_rfont.h"

bool aw_rfont_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t cp, uint32_t next)
{
	const aw_rfont_t *rf = font->dsc;
	uint32_t lo = 0, hi = rf->n;

	ARG_UNUSED(next);
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;

		if (rf->glyphs[mid].cp < cp) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (lo >= rf->n || rf->glyphs[lo].cp != cp) {
		return false;
	}
	const aw_rglyph_t *g = &rf->glyphs[lo];

	dsc->is_placeholder = 0;
	dsc->adv_w = g->adv;
	dsc->box_w = g->img.header.w;
	dsc->box_h = g->img.header.h;
	dsc->ofs_x = g->ox;
	dsc->ofs_y = g->oy;
	dsc->format = g->img.data ? LV_FONT_GLYPH_FORMAT_IMAGE : LV_FONT_GLYPH_FORMAT_A8;   /* blank: nothing drawn */
	dsc->gid.src = &g->img;
	return true;
}

const void *aw_rfont_get_glyph_bitmap(lv_font_glyph_dsc_t *dsc, lv_draw_buf_t *buf)
{
	ARG_UNUSED(buf);
	return dsc->gid.src;
}
