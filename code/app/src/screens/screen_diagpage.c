/* Diag text page: FPGA registers, derived values and cal rows for the stock V07 design and
 * aw2_gateware (awto-2000#247). Plain aw_s12 labels, 4 rows each; only changed blocks redraw. */
#include "screens/screen_diagpage.h"
#include "screens/keys.h"
#ifdef CONFIG_AW2_FONT_565
#include "screens/screen_fonts.h"
#endif
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/diag_log.h"
#include "a2k_board/fpga.h"
#include "a2k_board/stock_fpga.h"
#include "a2k_board/supervisor.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include "fonts/aw_font_syms.h"
#include <lvgl.h>

#define REFRESH_MS 250   /* 4 Hz: registers change at human speed */
#define LINE_H     12    /* aw_s12 row pitch: its line_height packed by negative line_space */
#define COLS       DIAG_LOG_COLS
#define LCD_H      240   /* 2D82 panel: 320x240 */
#define LINES      (LCD_H / LINE_H)
#define BLK_LINES  4
#define N_BLK      ((LINES + BLK_LINES - 1) / BLK_LINES)

/* Stock REG 00/01 front-end byte -> V/div: OEM table lives in fpga.c (fpga_afe_cfg) */
#define AFE_STEP_MASK 0xE9u   /* RANGE[7:5] + both relay coil bits */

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
static uint8_t s_ident[8];
static int s_ident_rc;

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

/* Step index (0..9) of a stock front-end byte, -1 = GND/unknown; *mv = V/div */
static int afe_step(uint8_t cfg, unsigned int *mv)
{
	int step = 0;

	if ((cfg & 0xE0) == FPGA_AFE_RANGE_GND && !(cfg & FPGA_AFE_COILS)) {
		return -1;
	}
	for (unsigned int m = fpga_afe_vdiv_ceil(1); m; m = fpga_afe_vdiv_ceil(m + 1), step++) {
		uint8_t c;
		struct fpga_afe a = { .mv_per_div = m };

		if (fpga_afe_cfg(&a, &c) == 0 && (c & AFE_STEP_MASK) == (cfg & AFE_STEP_MASK)) {
			*mv = m;
			return step;
		}
	}
	return -1;
}

static void hex_or_dash(char *o, size_t n, bool ok, const char *fmt, uint32_t v)
{
	if (ok) {
		snprintf(o, n, fmt, v);
	} else {
		snprintf(o, n, "--");
	}
}

/* ---- stock V07 ---- */

static void pg_stock_fpga(struct emit *e)
{
	struct stock_live lv = { 0 };
	static const char *const type[] = { "edge", "pulse", "video", "dual" };
	uint32_t v = 0;
	bool ok;
	int rc = stock_fpga_live(&lv);

	row(e, "STOCK V07 1/3  FPGA + ACQ   %s", rc == -EBUSY ? "bus busy" : rc ? "SPI err" : "live");
	if (s_ident_rc == 0) {
		row(e, "ident  V%02u  raw %02x%02x%02x%02x%02x%02x%02x%02x", s_ident[6], s_ident[0],
		    s_ident[1], s_ident[2], s_ident[3], s_ident[4], s_ident[5], s_ident[6], s_ident[7]);
	} else {
		row(e, "ident  --  (rc %d)", s_ident_rc);
	}
	row(e, "READ (FPGA)");
	row(e, " R00 status    0x%02x%s", lv.status, lv.status == 0xFF ? "  no answer" : "");
	row(e, "  done(b1)=%u b0=%u ph[4:2]=%u awg(b6)=%u", !!(lv.status & BIT(1)), lv.status & 1,
	    (lv.status >> 2) & 7, !!(lv.status & BIT(6)));
	row(e, " R01 trig addr  0x%04x", lv.reg01);
	row(e, " R03 end addr   0x%04x", lv.reg03);
	row(e, "WRITTEN (last shell write; -- = none)");
	ok = stock_fpga_shadow(0x02, &v);
	row(e, " W02 trig/awg   %s", ok ? "" : "--");
	if (ok) {
		row(e, "  0x%02x dc=%u hf=%u %s awg=%u fgate=%u", v, v & 1, !!(v & 4), type[(v >> 3) & 3],
		    !!(v & BIT(6)), !!(v & BIT(5)));
	} else {
		row(e, "");
	}
	ok = stock_fpga_shadow(0x03, &v);
	row(e, " W03 trig band  %s", ok ? "" : "--");
	if (ok) {
		row(e, "  lo %u ctr %u hi %u", v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff);
	} else {
		row(e, "");
	}
	char a[12], b[12];

	hex_or_dash(a, sizeof(a), stock_fpga_shadow(0x06, &v), "%u", v & 0xffff);
	hex_or_dash(b, sizeof(b), stock_fpga_shadow(0x08, &v), "%u", v & 0xffff);
	row(e, " W06 post CH1 %s  W08 post CH2 %s", a, b);
	ok = stock_fpga_shadow(0x17, &v);
	hex_or_dash(a, sizeof(a), ok, "0x%02x", v);
	row(e, " W17 edge       %s  b0=%u b1=%u", a, v & 1, !!(v & 2));
	ok = stock_fpga_shadow(0x0e, &v);
	hex_or_dash(a, sizeof(a), ok, "0x%02x", v);
	row(e, " W0e ch/fast    %s", a);
	if (ok) {
		row(e, "  CH1=%u CH2=%u fastrate=%u single=%u fast=%s", !!(v & 4), !!(v & 8), !!(v & 2),
		    v & 1, (v & 0x30) == 0x10 ? "CH1" : (v & 0x30) == 0x20 ? "CH2" : "-");
	} else {
		row(e, "");
	}
	int arm = stock_fpga_arm();
	bool dok = stock_fpga_shadow(0x0f, &v);

	row(e, "DERIVED");
	if (arm >= 0) {
		row(e, " arm (CTRL 07) 0x%02x  pre-div /%u", arm, arm + 1);
	} else {
		row(e, " arm (CTRL 07) --");
	}
	hex_or_dash(a, sizeof(a), dok, "%u", v);
	row(e, " W0f divisor    %s", a);
	if (arm >= 0 && dok) {
		char r[24];

		fmt_si(r, sizeof(r), 500000000000ULL / ((uint64_t)(arm + 1) * ((uint64_t)v + 1)), "S/s");
		row(e, " rate 500M/(arm+1)/(div+1)");
		row(e, "  = %s", r);
	}
}

static void stock_channel(struct emit *e, unsigned int ch, unsigned int mode)
{
	uint32_t v = 0;
	char z[14], p[14], n[14], sl[14], g[14];
	bool wok = stock_fpga_shadow(ch, &v);
	int coil = stock_fpga_afe_coil(ch);
	uint32_t raw = v & 0xff;
	unsigned int mv = 0;
	int step = afe_step(coil ? coil : (int)raw, &mv);
	char vd[12] = "?";
	uint32_t ofs;
	bool ook = stock_fpga_shadow(ch ? 0x0c : 0x0a, &ofs);

	if (step >= 0) {
		fmt_vdiv(vd, sizeof(vd), mv);
	}
	row(e, "CH%u  W%02x front-end %s", ch + 1, ch, wok ? "" : "--");
	if (wok) {
		row(e, "  0x%02x (coil 0x%02x) %s/div", raw, coil, (raw & 0xE0) == 0xE0 ? "GND" : vd);
		row(e, "  %s bw=%s %s step %d", raw & FPGA_AFE_DC ? AW_SYM_DC : AW_SYM_AC,
		    raw & FPGA_AFE_BW_LIMIT ? "on" : "off", raw & FPGA_AFE_CH_OFF ? "off" : "on", step);
	} else {
		row(e, "");
		row(e, "");
	}
	row(e, "  W%02x offset DAC %s", ch ? 0x0c : 0x0a, ook ? "" : "--");
	if (ook) {
		row(e, "   0x%04x (%d from 0x8000)", ofs & 0xffff, (int)(ofs & 0xffff) - 0x8000);
	} else {
		row(e, "");
	}
	unsigned int cs = step < 0 ? 0 : step;

	diag_cal_fmt(DCAL_OFS_ZERO, mode, ch, cs, z, sizeof(z));
	diag_cal_fmt(DCAL_OFS_POS, mode, ch, cs, p, sizeof(p));
	diag_cal_fmt(DCAL_OFS_NEG, mode, ch, cs, n, sizeof(n));
	diag_cal_fmt(DCAL_OFS_SLOPE, mode, ch, cs, sl, sizeof(sl));
	diag_cal_fmt(DCAL_ADC_GAIN, mode, ch, cs, g, sizeof(g));
	row(e, "  cal 0 %s +100 %s -100 %s", z, p, n);
	row(e, "  slope %s  adc gain %s", sl, g);
}

static void pg_stock_ch(struct emit *e)
{
	uint32_t v = 0;
	bool ok = stock_fpga_shadow(0x0e, &v);
	unsigned int mode = ok && (v & 4) && (v & 8) ? 1 : 0;   /* dual = both channels on */

	row(e, "STOCK V07 2/3  CHANNELS  cal %s", mode ? "dual" : "single");
	stock_channel(e, 0, mode);
	stock_channel(e, 1, mode);
}

static void pg_stock_awg(struct emit *e)
{
	uint32_t v = 0;
	char a[24], b[24];

	row(e, "STOCK V07 3/3  AWG + CAL");
	hex_or_dash(a, sizeof(a), stock_fpga_shadow(0x02, &v), "%u", !!(v & BIT(6)));
	row(e, " W02 awg enable   %s", a);
	bool fok = stock_fpga_shadow(0x18, &v);

	hex_or_dash(a, sizeof(a), fok, "0x%08x", v);
	row(e, " W18 freq word    %s", a);
	if (fok) {
		fmt_si(b, sizeof(b), ((uint64_t)v * 244140625ULL) >> 22, "Hz");   /* word*250e6/2^32 */
	} else {
		snprintf(b, sizeof(b), "--");
	}
	row(e, "  freq            %s", b);
	hex_or_dash(a, sizeof(a), stock_fpga_shadow(0x1c, &v), "0x%04x", v & 0xffff);
	row(e, " W1c amplitude    %s", a);
	hex_or_dash(a, sizeof(a), stock_fpga_shadow(0x1e, &v), "0x%04x", v & 0xffff);
	row(e, " W1e offset/duty  %s", a);
	row(e, "CAL (UFM)");
	static const struct {
		const char *name;
		enum diag_cal_item item;
	} c[] = {
		{ " valid flags   ", DCAL_VALID }, { " serial        ", DCAL_SERIAL },
		{ " DDS cal       ", DCAL_DDS },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
		diag_cal_fmt(c[i].item, 0, 0, 0, a, sizeof(a));
		row(e, "%s %s", c[i].name, a);
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		diag_cal_fmt(DCAL_GND, 0, ch, 0, a, sizeof(a));
		diag_cal_fmt(DCAL_INTERLEAVE, 0, ch, 0, b, sizeof(b));
		row(e, " CH%u GND %s  ilv %s", ch + 1, a, b);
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
	rd_hex(a, sizeof(a), FPGA_REG_MEASOFF, 1, live);
	row(e, " 1F04 interleave meas off  %s", a);
	row(e, "WRITTEN (read back)");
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

static const page_fn s_pages[] = { pg_stock_fpga, pg_stock_ch, pg_stock_awg, pg_aw2_fpga, pg_aw2_cal };
#define N_PAGES   ARRAY_SIZE(s_pages)
#define AW2_FIRST 3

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
	s_ident_rc = stock_fpga_ident(s_ident);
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
	case KEY_F2:    s_page = AW2_FIRST; s_sub = 0; break;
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
