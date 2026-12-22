/* Combined screen (awto-2000#255, layout B2): DMM value band on top, CH1 / CH2 / AWG traces on
 * one shared graticule, a measurement row below. DMM current mode paints the band red (#256).
 * Keys: UP/DOWN trigger level, LEFT/RIGHT time/div, TRIG edge, RUN run/stop, F1 next DMM
 * function, F4 summary screen. Sources: CH1/CH2 = scope_acq; AWG = the current shape table at the
 * set frequency, amplitude and offset on its own V/div (shown), when the AWG driver is built. */
#include "screens/screen_combined.h"
#include "screens/keys.h"
#include "screens/screen_home.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/dmm.h"
#include "screens/dmm_text.h"
#include "a2k_board/fpga.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/persist.h"
#include "scope_acq.h"
#include "scope_cfg.h"
#include "cal_run.h"
#include "a2k/dsp/meas_all.h"
#if defined(CONFIG_AW2_AWG)
#include "a2k_board/awg.h"
#endif
#include <errno.h>
#include <zephyr/kernel.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <lvgl.h>

#define SCR_W 320
#define SCR_H 240

/* Geometry from vendors/hantek/2d82/scripts/combined_mockups.py (variant_b2) */
#define BAR_H    20
#define BAND_Y   22
#define BAND_H   46
#define GX       10
#define GY       71
#define GW       300
#define GH       136
#define MEAS_Y   212
#define COL_W    106
#define DIGIT_CX 150
#define DIGIT_Y  (BAND_Y + 3)
#define UNIT_X   232

/* Fluke palette, as screen_waveform.c */
#define C_BG     lv_color_make(0x10, 0x10, 0x10)
#define C_BAR    lv_color_make(0x18, 0x18, 0x18)
#define C_GRATBG lv_color_make(0x08, 0x08, 0x08)
#define C_GRID   lv_color_make(0x30, 0x30, 0x30)
#define C_BORDER lv_color_make(0xC0, 0xC0, 0xC0)
#define C_SEP    lv_color_make(0x50, 0x50, 0x50)
#define C_CH1    lv_color_make(0xFF, 0xE0, 0x00)
#define C_CH2    lv_color_make(0x00, 0xE0, 0x40)
#define C_AWG    lv_color_make(0x00, 0xD8, 0xFF)
#define C_TRIG   lv_color_make(0xFF, 0x40, 0xFF)
#define C_DIM    lv_color_make(0x60, 0x60, 0x60)
#define C_RED    lv_color_make(0xE0, 0x00, 0x00)
#define C_RED_TX lv_color_make(0xFF, 0xC8, 0xC8)

LV_FONT_DECLARE(font_dmm_band);
extern const lv_image_dsc_t grid_cell;
extern const char font_dmm_band_chars[];
extern const uint8_t font_dmm_band_strips;
#define STRIP_CP(ci, k) (0xE000 + 16 * (ci) + (k))
#define VAL_CH 7

/* AWG trace: one point per AWG_STEP px; lane centred AWG_OFF_DIV below centre, 1 div = AWG_LANE_MV steps (1-2-5) */
#define AWG_STEP    3
#define AWG_PTS     (GW / AWG_STEP)
#define AWG_OFF_DIV (-2.6f)
#define LEVEL_STEP  4

static lv_obj_t *s_scr, *s_band, *s_grat, *s_ch[VAL_CH];
static lv_obj_t *s_tag1, *s_tag2, *s_tag3, *s_unit;
static lv_obj_t *s_vdiv1, *s_vdiv2, *s_tb, *s_tinfo, *s_run;
static lv_obj_t *s_trace1, *s_trace2, *s_trace_awg, *s_trig, *s_mk1, *s_mk2, *s_mkA;
static lv_obj_t *s_meas[3];
static lv_point_precise_t *s_pts, *s_pts2, *s_apts;   /* heap while the screen is open */
static struct scope_frame *s_frame;
static uint32_t s_seen, s_dmm_seen;
#if defined(CONFIG_AW2_AWG)
static uint32_t s_awg_gen;
static int64_t s_awg_draw_ms;
#define AWG_REDRAW_MS 250   /* 4 redraws/s: a setting change is seen within one LVGL refresh or two */
#endif
static int s_cur = -1;   /* band drawn as current mode: -1 = not yet */

static bool s_amp_unit;   /* newest reading is in amperes */

static bool current_mode(void)
{
	/* TODO(#256): use the dmm.c current-mode accessor once dmm-current-guard lands */
	if (s_amp_unit) {
		return true;
	}
	switch (dmm_func_get()) {
	case DMM_FN_DCA: case DMM_FN_ACA: case DMM_FN_DCMA: case DMM_FN_ACMA:
		return true;
	default:
		return false;
	}
}

static bool awg_shown(void)
{
#if defined(CONFIG_AW2_AWG)
	return unit_id_awg_present() != 0 && awg_freq_get() != 0;
#else
	return false;
#endif
}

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

static lv_obj_t *label(lv_obj_t *p, const lv_font_t *f, lv_color_t c, int x, int y)
{
	lv_obj_t *l = lv_label_create(p);

	lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_obj_set_pos(l, x, y);
	lv_label_set_text(l, "");
	return l;
}

static void set_text(lv_obj_t *l, const char *t)   /* LVGL redraws even an unchanged string */
{
	if (strcmp(lv_label_get_text(l), t) != 0) {
		lv_label_set_text(l, t);
	}
}

/* ADC code -> y inside the graticule, shared scale: 8 div over GH */
static lv_value_precise_t code_to_y_pos(int code, int vpos)
{
	int y = GH / 2 - (code - A2K_ZERO_CODE + vpos) * GH / (A2K_VDIV * A2K_CODES_PER_DIV);

	return (lv_value_precise_t)CLAMP(y, 0, GH - 1);
}

static lv_value_precise_t code_to_y(uint8_t code)
{
	return code_to_y_pos(code, 0);
}

static uint16_t ch1_mv(void)
{
	struct fpga_afe a;

	return fpga_afe_get(0, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div;
}

static lv_obj_t *line(lv_obj_t *p, lv_point_precise_t *pts, int n, lv_color_t c)
{
	lv_obj_t *l = lv_line_create(p);

	lv_line_set_points(l, pts, n);
	lv_obj_set_style_line_color(l, c, LV_PART_MAIN);
	lv_obj_set_style_line_width(l, 1, LV_PART_MAIN);
	lv_obj_set_style_line_opa(l, LV_OPA_COVER, LV_PART_MAIN);
	return l;
}

/* ground flag left of the graticule: coloured tab with the channel name */
static lv_obj_t *marker(const char *name, lv_color_t c)
{
	lv_obj_t *m = rect(s_scr, 0, 0, 10, 12, c);
	lv_obj_t *l = label(m, &aw_s12, lv_color_black(), 2, 0);

	lv_label_set_text_static(l, name);
	lv_obj_set_hidden(m, true);
	return m;
}

static void place_marker(lv_obj_t *m, int y)
{
	lv_obj_set_y(m, GY + 1 + y - 6);
	lv_obj_set_hidden(m, false);
}

static void set_band(bool cur)
{
	lv_color_t sub = cur ? C_RED_TX : C_DIM;

	lv_obj_set_style_bg_color(s_band, cur ? C_RED : C_BG, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag1, sub, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag2, sub, LV_PART_MAIN);
	lv_obj_set_style_text_color(s_tag3, sub, LV_PART_MAIN);
	s_cur = cur;
}

static void update_trig_ui(void)
{
	static const char *const edge_sym[] = {
		[FPGA_EDGE_RISING] = LV_SYMBOL_UP, [FPGA_EDGE_FALLING] = LV_SYMBOL_DOWN,
		[FPGA_EDGE_ANY] = LV_SYMBOL_UP LV_SYMBOL_DOWN,
	};
	uint8_t level, edge;
	char v[12], t[24];

	scope_acq_get_trigger(&level, &edge);
	a2k_fmt_si(v, sizeof(v), ((int)level - A2K_ZERO_CODE - scope_acq_vpos_dac(0)) * a2k_volts_per_code(ch1_mv()), "V");
	snprintf(t, sizeof(t), "T%s%s", edge_sym[edge], v);
	set_text(s_tinfo, t);
	lv_obj_set_y(s_trig, (int32_t)code_to_y(level) - 6);
}

/* "1V", "500mV", "2.5V": V/div steps are 1-2-5 */
static void fmt_vdiv(char *b, size_t n, uint16_t mv)
{
	if (mv < 1000) {
		snprintf(b, n, "%umV", mv);
	} else if (mv % 1000) {
		snprintf(b, n, "%u.%uV", mv / 1000, (mv % 1000) / 100);
	} else {
		snprintf(b, n, "%uV", mv / 1000);
	}
}

static void update_scale_ui(void)
{
	char t[16], v[12], b[24];
	struct fpga_afe a;

	a2k_fmt_si(t, sizeof(t), (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f, "s");
	snprintf(b, sizeof(b), "%s/div", t);
	set_text(s_tb, b);
	fmt_vdiv(v, sizeof(v), ch1_mv());
	snprintf(b, sizeof(b), "CH1 %s%s", v, persist_cal_scope_ok(0) ? "" : "u");   /* u = uncal */
	set_text(s_vdiv1, b);
	if (fpga_afe_get(1, &a) == 0) {
		fmt_vdiv(v, sizeof(v), a.mv_per_div);
		snprintf(b, sizeof(b), "CH2 %s%s", v, persist_cal_scope_ok(1) ? "" : "u");
	} else {
		snprintf(b, sizeof(b), "CH2 --");
	}
	set_text(s_vdiv2, b);
}

static void update_run_ui(void)
{
	bool run = scope_acq_running();

	set_text(s_run, run ? LV_SYMBOL_PLAY " RUN" : LV_SYMBOL_PAUSE " STOP");
	lv_obj_set_style_text_color(s_run, run ? C_CH2 : lv_color_make(0xFF, 0x40, 0x40), LV_PART_MAIN);
}

#if defined(CONFIG_AW2_AWG)
/* Lane V/div: smallest 1-2-5 step (mV) that holds offset +- peak inside one division. */
static float awg_lane_mv(const struct awg_cfg *c)
{
	static const uint16_t step[] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000 };
	const int full = c->peak_mv + abs(c->off_mv);
	unsigned int i = 0;

	while (i < ARRAY_SIZE(step) - 1 && step[i] < full) {
		i++;
	}
	return (float)step[i];
}
#endif

static void awg_trace(void)
{
#if defined(CONFIG_AW2_AWG)
	const struct awg_cfg *c = awg_cfg();
	float pxdiv = (float)GW / A2K_HDIV;
	float pxdivy = (float)GH / A2K_VDIV;
	float t_div = (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f;
	float cyc_px = pxdiv * (1.0f / awg_freq_get()) / t_div;   /* px per AWG period */
	float cy = GH / 2 - AWG_OFF_DIV * pxdivy;
	const float lane = awg_lane_mv(c);

	for (int i = 0; i < AWG_PTS; i++) {
		float ph = (float)(i * AWG_STEP) / cyc_px;
		unsigned idx = (unsigned)((ph - floorf(ph)) * (float)A2K_AWG_PTS) % A2K_AWG_PTS;
		float mv = (float)c->off_mv + (float)c->peak_mv * (float)awg_sample(idx) / (float)A2K_AWG_FULL;
		float y = cy - pxdivy * mv / lane;

		s_apts[i].x = (lv_value_precise_t)(i * AWG_STEP);
		s_apts[i].y = (lv_value_precise_t)CLAMP((int)y, 0, GH - 1);
	}
	lv_line_set_points(s_trace_awg, s_apts, AWG_PTS);
#endif
}

static void update_awg_ui(void)
{
	bool on = awg_shown();

	if (on) {
#if defined(CONFIG_AW2_AWG)
		char f[12], b[24], d[12];

		a2k_fmt_si(f, sizeof(f), (float)awg_freq_get(), "Hz");
		a2k_fmt_si(d, sizeof(d), awg_lane_mv(awg_cfg()) / 1000.0f, "V");
		snprintf(b, sizeof(b), "AWG %s\n%s/d", f, d);
		set_text(s_meas[2], b);
#endif
		awg_trace();
		place_marker(s_mkA, (int)(GH / 2 - AWG_OFF_DIV * GH / A2K_VDIV));
	}
	if (s_trace_awg) {
		if (on) {
			lv_obj_set_hidden(s_trace_awg, false);
		} else {
			lv_obj_set_hidden(s_trace_awg, true);
			lv_obj_set_hidden(s_mkA, true);
		}
	}
}

void screen_combined_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_pts = lv_malloc(FPGA_CAPTURE_DEPTH * sizeof(*s_pts));
	s_frame = lv_malloc_zeroed(sizeof(*s_frame));
#if defined(CONFIG_AW2_AWG)
	s_apts = lv_malloc(AWG_PTS * sizeof(*s_apts));
#endif
	s_scr = lv_obj_create(NULL);
	lv_obj_remove_style_all(s_scr);
	lv_obj_set_style_bg_color(s_scr, C_BG, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);

	/* status bar */
	rect(s_scr, 0, 0, SCR_W, BAR_H, C_BAR);
	rect(s_scr, 0, BAR_H, SCR_W, 2, C_SEP);
	s_vdiv1 = label(s_scr, &aw_s12, C_CH1, 4, 1);
	s_vdiv2 = label(s_scr, &aw_s12, C_CH2, 68, 1);
	s_tb = label(s_scr, &aw_s12, lv_color_white(), 112, 1);
	s_tinfo = label(s_scr, &aw_s12, C_TRIG, 190, 1);
	s_run = label(s_scr, &aw_s12, C_CH2, 244, 1);

	/* DMM band */
	s_band = rect(s_scr, 0, BAND_Y, SCR_W, BAND_H, C_BG);
	s_tag1 = label(s_scr, &aw_s12, C_DIM, 6, BAND_Y + 2);
	s_tag2 = label(s_scr, &aw_s12, C_DIM, 6, BAND_Y + 15);
	s_tag3 = label(s_scr, &aw_s12, C_DIM, 6, BAND_Y + 31);
	lv_label_set_text_static(s_tag1, "DMM");
	for (int i = 0; i < VAL_CH; i++) {
		s_ch[i] = label(s_scr, &font_dmm_band, lv_color_white(), 0, DIGIT_Y);
	}
	s_unit = label(s_scr, &aw_u28, lv_color_white(), UNIT_X, BAND_Y - 5);
	rect(s_scr, 0, BAND_Y + BAND_H, SCR_W, 1, C_SEP);

	/* shared graticule */
	s_grat = lv_obj_create(s_scr);
	lv_obj_remove_style_all(s_grat);
	lv_obj_set_pos(s_grat, GX, GY);
	lv_obj_set_size(s_grat, GW + 2, GH + 2);
	lv_obj_set_style_bg_color(s_grat, C_GRATBG, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_grat, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_color(s_grat, C_BORDER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_grat, 1, LV_PART_MAIN);
	lv_obj_set_scrollable(s_grat, false);
	lv_obj_set_style_bg_image_src(s_grat, &grid_cell, LV_PART_MAIN);
	lv_obj_set_style_bg_image_tiled(s_grat, true, LV_PART_MAIN);
	lv_obj_set_style_bg_image_recolor(s_grat, C_GRID, LV_PART_MAIN);
	lv_obj_set_style_bg_image_recolor_opa(s_grat, LV_OPA_COVER, LV_PART_MAIN);
	for (int i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
		s_pts[i].x = (lv_value_precise_t)(i * (GW - 1) / (FPGA_CAPTURE_DEPTH - 1));
		s_pts[i].y = code_to_y(A2K_ZERO_CODE);
	}
	s_trace1 = line(s_grat, s_pts, FPGA_CAPTURE_DEPTH, C_CH1);
	s_trace2 = NULL;   /* made on the first frame that carries CH2 */
	s_trace_awg = NULL;
#if defined(CONFIG_AW2_AWG)
	for (int i = 0; i < AWG_PTS; i++) {
		s_apts[i].x = (lv_value_precise_t)(i * AWG_STEP);
		s_apts[i].y = GH / 2;
	}
	s_trace_awg = line(s_grat, s_apts, AWG_PTS, C_AWG);
	lv_obj_set_hidden(s_trace_awg, true);
#endif
	s_trig = label(s_grat, &aw_s12, C_TRIG, 2, 0);
	lv_label_set_text_static(s_trig, "T");
	s_mk1 = marker("1", C_CH1);
	s_mk2 = marker("2", C_CH2);
	s_mkA = marker("A", C_AWG);
	place_marker(s_mk1, GH / 2);

	/* measurement row */
	rect(s_scr, 0, MEAS_Y - 2, SCR_W, 2, C_SEP);
	rect(s_scr, 0, MEAS_Y, SCR_W, SCR_H - MEAS_Y, C_BAR);
	for (int i = 0; i < 3; i++) {
		s_meas[i] = label(s_scr, &aw_s12, i == 0 ? C_CH1 : i == 1 ? C_CH2 : C_AWG,
				  4 + i * COL_W, MEAS_Y - 2);
		lv_obj_set_width(s_meas[i], COL_W);
		lv_label_set_long_mode(s_meas[i], LV_LABEL_LONG_CLIP);
	}
	lv_label_set_text(s_meas[0], "CH1 pp ---\nwaiting");
	lv_label_set_text(s_meas[1], "CH2 --");
	lv_label_set_text(s_meas[2], "AWG --");

	s_seen = 0;
	s_dmm_seen = 0;
	s_cur = -1;
	set_band(current_mode());
	set_text(s_tag2, dmm_func_name(dmm_func_get()));
	lv_screen_load(s_scr);
	scope_acq_start();
	update_trig_ui();
	update_scale_ui();
	update_run_ui();
	update_awg_ui();
}

void screen_combined_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	scope_acq_stop();
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
		lv_free(s_pts);
		lv_free(s_pts2);
		lv_free(s_frame);
		s_pts2 = NULL;
		s_trace2 = NULL;
		s_pts = NULL;
		s_frame = NULL;
		if (s_apts) {
			lv_free(s_apts);
			s_apts = NULL;
		}
	}
}

void screen_combined_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	uint8_t level, edge;

	scope_acq_get_trigger(&level, &edge);
	switch (key) {
	case KEY_UP:
		scope_acq_set_trigger(MIN(level + LEVEL_STEP, SCOPE_ACQ_LEVEL_MAX), edge);
		break;
	case KEY_DOWN:
		scope_acq_set_trigger(MAX(level - LEVEL_STEP, SCOPE_ACQ_LEVEL_MIN), edge);
		break;
	case KEY_TRIG:
		scope_acq_set_trigger(level, (edge + 1) % (FPGA_EDGE_ANY + 1));
		break;
	case KEY_RIGHT:
	case KEY_LEFT: {
		uint8_t tb = scope_acq_get_timebase();

		if (key == KEY_RIGHT && tb + 1 < a2k_tb_count) {
			scope_acq_set_timebase(tb + 1);
		} else if (key == KEY_LEFT && tb > 0) {
			scope_acq_set_timebase(tb - 1);
		}
		update_scale_ui();
		update_awg_ui();
		return;
	}
	case KEY_RUN:
		if (scope_acq_running()) {
			scope_acq_stop();
		} else {
			scope_acq_start();
		}
		update_run_ui();
		return;
	case KEY_F1:
		dmm_func_set((enum dmm_func)((dmm_func_get() + 1) % DMM_FN_COUNT));
		return;
	case KEY_F4:
		a2k_screen_set_root(&screen_home_ops, NULL);
		return;
	default:
		return;
	}
	update_trig_ui();
}

/* lay the string out centred, one strip-label per character; touch only what changed */
static void put_value(const char *t)
{
	size_t n = MIN(strlen(t), VAL_CH);
	int ci[VAL_CH];
	int32_t w = 0, x;

	for (size_t i = 0; i < n; i++) {
		const char *p = strchr(font_dmm_band_chars, t[i]);

		ci[i] = p ? (int)(p - font_dmm_band_chars) : 0;
		w += lv_font_get_glyph_width(&font_dmm_band, STRIP_CP(ci[i], 0), 0);
	}
	x = DIGIT_CX - w / 2;
	for (size_t i = 0; i < VAL_CH; i++) {
		char b[4 * 2 + 1] = "";   /* 2 strips x (3 bytes + newline) */
		char *o = b;

		for (int k = 0; i < n && k < font_dmm_band_strips; k++) {   /* one strip per line */
			uint32_t cp = STRIP_CP(ci[i], k);

			*o++ = (char)0xEE;
			*o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
			*o++ = (char)(0x80 | (cp & 0x3F));
			*o++ = '\n';
		}
		o[o > b ? -1 : 0] = '\0';
		if (i < n) {
			if (lv_obj_get_style_x(s_ch[i], LV_PART_MAIN) != x) {
				lv_obj_set_x(s_ch[i], x);
			}
			x += lv_font_get_glyph_width(&font_dmm_band, STRIP_CP(ci[i], 0), 0);
		}
		set_text(s_ch[i], b);
	}
}

static void render_dmm(void)
{
	struct dmm_reading r;
	uint32_t seq = 0;
	bool cur = current_mode();

	if (cur != s_cur) {
		set_band(cur);
		set_text(s_tag2, dmm_func_name(dmm_func_get()));
		set_text(s_tag3, "");
		put_value("");
		set_text(s_unit, "");
		s_dmm_seen = 0;
	}
	int rc = dmm_reading_fresh(&r, &seq);

	if (rc == -ETIMEDOUT) {   /* meter stopped sending */
		if (s_dmm_seen != UINT32_MAX) {
			s_dmm_seen = UINT32_MAX;
			put_value("----");
			set_text(s_unit, "");
		}
		return;
	}
	if (rc == -EAGAIN || rc == -ESTALE || seq == s_dmm_seen) {
		return;
	}
	s_dmm_seen = seq;
	if (rc == -EBADMSG) {
		return;
	}
	s_amp_unit = r.unit == DMM_UNIT_AMPERE;
	char t[48], u[16];
	int64_t c = r.count, mag = c < 0 ? -c : c;
	bool ol = r.status == DMM_OVERLOAD || mag > 9999;

	if (ol) {
		put_value("0L");
	} else if (r.frac_digits) {
		int64_t div = 1;
		int fd = MIN((int)r.frac_digits, 4);   /* 4-count meter: at most 4 digits */

		for (int i = 0; i < fd; i++) {
			div *= 10;
		}
		snprintf(t, sizeof(t), "%s%d.%0*d", c < 0 ? "-" : "", (int)(mag / div), fd,
			 (int)(mag % div));
		put_value(t);
	} else {
		snprintf(t, sizeof(t), "%d", (int)c);
		put_value(t);
	}
	dmm_unit_text(&r, u, sizeof(u));
	set_text(s_unit, u);
	snprintf(t, sizeof(t), "%s%s", (r.flags & BIT(0)) ? AW_SYM_AC " " : (r.flags & BIT(1)) ? AW_SYM_DC " " : "",
		 dmm_unit_sym(r.unit));
	set_text(s_tag2, t);
	snprintf(t, sizeof(t), "%s%s%s", (r.flags & BIT(2)) ? "AUTO " : "", (r.flags & BIT(3)) ? AW_SYM_DIODE : "",
		 (r.flags & BIT(4)) ? AW_SYM_CONT : "");
	set_text(s_tag3, t);
}

/* CH2 on the CH1 time axis (V07 backend carries it; aw2 gateware frames have none) */
static void show_ch2(const struct scope_cfg *c, int i0, int n)
{
	if (!s_frame->mv_per_div2 || !c->ch[1].on) {
		if (s_trace2) {
			lv_obj_set_hidden(s_trace2, true);
		}
		lv_obj_set_hidden(s_mk2, true);
		return;
	}
	if (!s_pts2) {
		s_pts2 = lv_malloc(FPGA_CAPTURE_DEPTH * sizeof(*s_pts2));
		if (!s_pts2) {
			return;
		}
		s_trace2 = line(s_grat, s_pts2, 2, C_CH2);
	}
	for (int i = 0; i < n; i++) {
		s_pts2[i].x = s_pts[i].x;
		s_pts2[i].y = code_to_y_pos(s_frame->s2[i0 + i], scope_acq_vpos_view(c->ch[1].vpos));
	}
	lv_line_set_points(s_trace2, s_pts2, n);
	lv_obj_set_hidden(s_trace2, false);
	place_marker(s_mk2, code_to_y_pos(A2K_ZERO_CODE, c->ch[1].vpos));
}

/* "CHn pp <V>\nf <Hz>" for one channel of the frame; n samples from i0 are on screen */
static void show_meas_ch(unsigned int ch, const struct scope_cfg *c, int i0, int n)
{
	struct a2k_meas_all m;
	char pp[12] = "---", f[12] = "---", b[56];
	const char *unit;
	uint16_t mv = ch ? s_frame->mv_per_div2 : s_frame->mv_per_div;

	if (!mv || !scope_frame_has(s_frame, ch)) {
		set_text(s_meas[ch], ch ? "CH2 --" : "CH1 --");
		return;
	}
	float vpc = a2k_volts_per_code(mv) * (float)scope_probe_x(c->ch[ch].probe);

	scope_frame_meas(s_frame, ch, i0, n, &m);
	a2k_fmt_si(pp, sizeof(pp), a2k_meas_scaled(A2K_M_PKPK, m.v[A2K_M_PKPK], vpc, s_frame->ts, &unit), "V");
	if (m.ok[A2K_M_FREQ]) {
		a2k_fmt_si(f, sizeof(f), a2k_meas_scaled(A2K_M_FREQ, m.v[A2K_M_FREQ], vpc, s_frame->ts, &unit), "Hz");
	}
	snprintf(b, sizeof(b), m.ok[A2K_M_FREQ] ? "CH%u pp %s\nf %s" : "CH%u pp %s\nflat", ch + 1, pp, f);
	set_text(s_meas[ch], b);
}

void screen_combined_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr) {
		return;
	}
	render_dmm();
#if defined(CONFIG_AW2_AWG)
	/* Redraw on a change, at most every AWG_REDRAW_MS: the cal steps the AWG every few ms and the redraw delays its captures */
	if (awg_gen() != s_awg_gen && !cal_run_active() && k_uptime_get() - s_awg_draw_ms >= AWG_REDRAW_MS) {
		s_awg_gen = awg_gen();
		s_awg_draw_ms = k_uptime_get();
		update_awg_ui();
	}
#endif
	if (!scope_acq_latest(s_frame, &s_seen)) {
		return;
	}
	struct scope_cfg c;

	scope_cfg_get(&c);
	float w = (float)A2K_HDIV * (float)a2k_tb_ns[s_frame->tb] * 1e-9f / s_frame->ts;
	float first = SCOPE_ACQ_TRIG_INDEX - w / 2.0f;
	int i0 = MAX(MAX(0, (int)ceilf(first)), s_frame->valid_from);
	int i1 = MIN(FPGA_CAPTURE_DEPTH - 1, (int)floorf(first + w));
	int n = 0;

	for (int i = i0; i <= i1; i++, n++) {
		s_pts[n].x = (lv_value_precise_t)((i - first) * (GW - 1) / w);
		s_pts[n].y = code_to_y_pos(s_frame->s[i], scope_acq_vpos_view(c.ch[0].vpos));
	}
	lv_line_set_points(s_trace1, s_pts, n);   /* re-set to invalidate */
	lv_obj_set_hidden(s_trace1, !c.ch[0].on || !scope_frame_has(s_frame, 0));
	place_marker(s_mk1, code_to_y_pos(A2K_ZERO_CODE, c.ch[0].vpos));
	lv_obj_set_hidden(s_mk1, !c.ch[0].on);
	show_ch2(&c, i0, n);
	show_meas_ch(0, &c, i0, n);
	show_meas_ch(1, &c, i0, n);
	update_trig_ui();
	update_scale_ui();
}

const a2k_screen_ops_t screen_combined_ops = {
	.on_enter  = screen_combined_enter,
	.on_exit   = screen_combined_exit,
	.on_key    = screen_combined_key,
	.on_render = screen_combined_render,
};
