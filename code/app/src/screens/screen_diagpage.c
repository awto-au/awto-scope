/* Diag text page: FPGA registers, derived values and cal rows for aw2_gateware (awto-2000#247). Plain aw_s12 labels, 4 rows each; only changed blocks redraw. */
#include "screens/screen_diagpage.h"
#include "screens/keys.h"
#ifdef CONFIG_AW2_FONT_565
#include "screens/screen_fonts.h"
#endif
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/diag_log.h"
#include "a2k_board/fpga.h"
#include "a2k_board/supervisor.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "fonts/aw_font_syms.h"
#include <lvgl.h>

#define REFRESH_MS 250   /* registers change at human speed */
#define LINE_H     12    /* aw_s12 row pitch: its line_height packed by negative line_space */
#define COLS       40   /* max chars per diag row; aw_s12 rows are narrower */
#define LCD_H      240   /* 2D82 panel: 320x240 */
#define LINES      (LCD_H / LINE_H)
#define BLK_LINES  4
#define N_BLK      ((LINES + BLK_LINES - 1) / BLK_LINES)

struct emit {
	int  line;      /* rows drawn */
	int  seen;      /* rows the page produced, drawn or not */
	int  skip;      /* rows before the sub-page start */
	int  blk_fill;
	char blk[BLK_LINES * (COLS + 1)];
};

typedef void (*page_fn)(struct emit *e);

static lv_obj_t *s_scr, *s_blk[N_BLK];
static int s_page;
static int s_sub;        /* sub-page of a page longer than the screen (#247) */
static bool s_more;      /* the page has rows below this sub-page */
static int64_t s_next;

static void set_text(lv_obj_t *l, const char *t)   /* LVGL redraws even an unchanged string */
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

static void row(struct emit *e, const char *fmt, ...)
{
	char tmp[COLS + 1];
	va_list ap;

	if (e->seen++ < e->skip || e->line >= N_BLK * BLK_LINES) {   /* other sub-page */
		return;
	}
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (s_more && e->line == N_BLK * BLK_LINES - 1) {   /* last row: more below (previous refresh) */
		snprintf(&tmp[strlen(tmp) < COLS - 6 ? strlen(tmp) : COLS - 6], 7, "  [v]");
	}
	e->blk_fill += snprintf(&e->blk[e->blk_fill], sizeof(e->blk) - e->blk_fill, "%s%s",
				e->line % BLK_LINES ? "\n" : "", tmp);
	if (e->line % BLK_LINES == BLK_LINES - 1) {
		set_text(s_blk[e->line / BLK_LINES], e->blk);
		e->blk_fill = 0;
		e->blk[0] = '\0';
	}
	e->line++;
}

/* Milli-units -> "1.234 MS/s"; unit is the base ("S/s", "Hz") */
static void fmt_si(char *o, size_t n, uint64_t milli, const char *unit)
{
	const char *pre = milli >= 1000000000ULL ? "M" : milli >= 1000000ULL ? "k" : "";
	uint64_t div = milli >= 1000000000ULL ? 1000000000ULL : milli >= 1000000ULL ? 1000000ULL : 1000ULL;
	unsigned int whole = (unsigned int)(milli / div) % 100000u;
	unsigned int frac = (unsigned int)(milli / (div / 1000)) % 1000u;

	snprintf(o, n, "%u.%03u %s%s", whole, frac, pre, unit);
}

static void fmt_vdiv(char *o, size_t n, unsigned int mv)
{
	if (mv >= 1000) {
		snprintf(o, n, "%uV", mv / 1000);
	} else {
		snprintf(o, n, "%umV", mv);
	}
}

/* ---- aw2_gateware ---- */

static void rd_hex(char *o, size_t n, uint16_t addr, size_t len, bool live)
{
	uint8_t d[4] = { 0 };

	if (!live || len > sizeof(d) || fpga_read(addr, d, len) != 0) {
		snprintf(o, n, "--");
		return;
	}
	int k = 0;

	for (size_t i = 0; i < len; i++) {
		k += snprintf(&o[k], n - k, "%02x", d[i]);
	}
}

static uint8_t rd8(uint16_t addr, bool live)
{
	uint8_t d = 0;

	if (live) {
		(void)fpga_read(addr, &d, 1);
	}
	return d;
}

static void pg_aw2_fpga(struct emit *e)
{
	bool live = fpga_status()->ok;
	char a[12];
	uint8_t st = rd8(FPGA_REG_STATUS, live);
	uint8_t dec = rd8(FPGA_REG_DECIM, live) & 0xf;

	row(e, "AW2 GATEWARE 1/2  %s", live ? "live" : "not present");
	if (!live) {
		row(e, "aw2_gateware not answering (stock V07 loaded?)");
		return;
	}
	rd_hex(a, sizeof(a), FPGA_REG_UNMAPPED, 1, live);
	row(e, "alive probe 1FFF  %s (want %02x)", a, FPGA_UNMAPPED_VALUE);
	row(e, "READ");
	row(e, " 1C00 status  0x%02x", st);
	row(e, "  armed=%u triggered=%u frozen=%u", st & 1, !!(st & 2), !!(st & 4));
	rd_hex(a, sizeof(a), FPGA_REG_WPTRIG, 1, live);
	row(e, " 1C04 wp_trig  %s", a);
	row(e, "WRITTEN (MCU copy)");
	uint8_t te = rd8(FPGA_REG_TEDGE, live);

	row(e, " 1C10 edge  %u (%s)", te, te == 0 ? "rise" : te == 1 ? "fall" : te == 2 ? "any" : "?");
	row(e, " 1C11 level %u  1C12 hyst %u", rd8(FPGA_REG_TEDGE + 1, live),
	    rd8(FPGA_REG_TEDGE + 2, live));
	row(e, " 1C14 decim %u", dec);
	row(e, " 1C18 post-trigger samples %u", rd8(FPGA_REG_POSTDLY, live));
	row(e, "DERIVED");
	char r[24];

	fmt_si(r, sizeof(r), 250000000000ULL >> dec, "S/s");
	row(e, " rate 250M >> decim = %s", r);
	row(e, "FRONT END");
	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe af;
		char vd[12];

		rd_hex(a, sizeof(a), FPGA_REG_AFE1 + ch, 1, live);
		if (fpga_afe_get(ch, &af) == 0) {
			fmt_vdiv(vd, sizeof(vd), af.mv_per_div);
			row(e, " CH%u 1D0%u %s %s/div %s%s%s", ch + 1, ch, a, vd, af.dc ? AW_SYM_DC : AW_SYM_AC,
			    af.bw_limit ? " bw" : "", af.gnd ? " GND" : "");
		} else {
			row(e, " CH%u 1D0%u %s relays unknown", ch + 1, ch, a);
		}
	}
}

static void pg_aw2_cal(struct emit *e)
{
	char a[24], b[24], c[24];

	row(e, "AW2 GATEWARE 2/2  CAL");
	row(e, "UFM reader: %s", "none yet (rows show n/a)");
	diag_cal_fmt(DCAL_VALID, 0, 0, 0, a, sizeof(a));
	row(e, " valid flags %s", a);
	diag_cal_fmt(DCAL_SERIAL, 0, 0, 0, a, sizeof(a));
	row(e, " serial      %s", a);
	diag_cal_fmt(DCAL_DDS, 0, 0, 0, a, sizeof(a));
	row(e, " DDS cal     %s", a);
	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe af;
		unsigned int step = 0;
		int known = fpga_afe_get(ch, &af);

		for (unsigned int m = fpga_afe_vdiv_ceil(1); known == 0 && m && m < af.mv_per_div;
		     m = fpga_afe_vdiv_ceil(m + 1)) {
			step++;
		}
		diag_cal_fmt(DCAL_GND, 0, ch, 0, a, sizeof(a));
		diag_cal_fmt(DCAL_INTERLEAVE, 0, ch, 0, b, sizeof(b));
		row(e, "CH%u step %d  GND %s  ilv %s", ch + 1, known ? (int)step : -1, a, b);
		diag_cal_fmt(DCAL_OFS_ZERO, 0, ch, step, a, sizeof(a));
		diag_cal_fmt(DCAL_OFS_POS, 0, ch, step, b, sizeof(b));
		diag_cal_fmt(DCAL_OFS_NEG, 0, ch, step, c, sizeof(c));
		row(e, " ofs 0 %s +100 %s -100 %s", a, b, c);
		diag_cal_fmt(DCAL_OFS_SLOPE, 0, ch, step, a, sizeof(a));
		diag_cal_fmt(DCAL_ADC_GAIN, 0, ch, step, b, sizeof(b));
		row(e, " slope %s  adc gain %s", a, b);
	}
}

static const page_fn s_pages[] = { pg_aw2_fpga, pg_aw2_cal };
#define N_PAGES   ARRAY_SIZE(s_pages)
#define CAL_PAGE  1

static void page_draw(void)
{
	struct emit e = { .skip = s_sub * N_BLK * BLK_LINES };

	s_pages[s_page](&e);
	s_more = e.seen > e.skip + N_BLK * BLK_LINES;
	if (e.line == 0 && s_sub > 0) {   /* page shrank under us */
		s_sub = 0;
	}
	/* blank the rest: the page ends mid-block, later blocks may hold a longer page's rows */
	while (e.line < N_BLK * BLK_LINES) {
		row(&e, "");
	}
}

static void diagpage_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_black(), LV_PART_MAIN);
	lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	for (int i = 0; i < N_BLK; i++) {
		lv_obj_t *l = lv_label_create(s_scr);

		lv_obj_set_style_text_font(l, &aw_s12, LV_PART_MAIN);
		lv_obj_set_style_text_line_space(l, LINE_H - lv_font_get_line_height(&aw_s12), LV_PART_MAIN);
		lv_obj_set_style_text_color(l, lv_color_white(), LV_PART_MAIN);
		lv_obj_set_pos(l, 0, i * BLK_LINES * LINE_H);
		lv_obj_set_size(l, LV_HOR_RES, (BLK_LINES - 1) * LINE_H + lv_font_get_line_height(&aw_s12));
		lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
		lv_label_set_text_static(l, "");
		s_blk[i] = l;
	}
	s_next = 0;
	lv_screen_load(s_scr);
}

static void diagpage_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

static void diagpage_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_F1:    s_page = 0; s_sub = 0; break;
	case KEY_F2:    s_page = CAL_PAGE; s_sub = 0; break;
#ifdef CONFIG_AW2_FONT_565
	case KEY_F3:    a2k_screen_set_root(&screen_fonts_ops, NULL); return;   /* Fonts page */
#endif
	case KEY_LEFT:
	case KEY_UP:    s_sub ? s_sub-- : (s_page = (s_page + N_PAGES - 1) % N_PAGES); break;
	case KEY_RIGHT:
	case KEY_DOWN:  s_more ? s_sub++ : (s_sub = 0, s_page = (s_page + 1) % N_PAGES); break;
	case KEY_MENU:
	case KEY_ENTER: (void)supervisor_post(MSG_KEYPAD, DIAG_KEY_SHOW); return;
	default:        return;
	}
	s_next = 0;
}

static void diagpage_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr || k_uptime_get() < s_next) {
		return;
	}
	s_next = k_uptime_get() + REFRESH_MS;
	page_draw();
}

const a2k_screen_ops_t screen_diagpage_ops = {
	.on_enter  = diagpage_enter,
	.on_exit   = diagpage_exit,
	.on_key    = diagpage_key,
	.on_render = diagpage_render,
};
