/* Combined screen (awto-2000#255, layout B2): DMM value band on top, CH1 / CH2 / AWG traces on
 * one shared graticule, a measurement row below. DMM current mode paints the band red (#256).
 * Keys: UP/DOWN trigger level, LEFT/RIGHT time/div, TRIG edge, RUN run/stop, F1 next DMM
 * function, F4 summary screen. Sources: CH1/CH2 = scope_acq; AWG = the current shape table at the
 * set frequency, amplitude and offset on its own V/div (shown), when the AWG driver is built. */
#include "screens/screen_combined.h"
#include "screens/keys.h"
#include "screens/screen_common.h"
#include "screens/combined_band.h"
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
#define GX       10
#define GY       71
#define GW       300
#define GH       136
#define MEAS_Y   212
#define COL_W    106

extern const lv_image_dsc_t grid_cell;

/* AWG trace: one point per AWG_STEP px; lane centred AWG_OFF_DIV below centre, 1 div = AWG_LANE_MV steps (1-2-5) */
#define AWG_STEP    3
#define AWG_PTS     (GW / AWG_STEP)
#define AWG_OFF_DIV (-2.6f)

static lv_obj_t *s_scr, *s_grat;
static lv_obj_t *s_vdiv1, *s_vdiv2, *s_tb, *s_tinfo, *s_run;
static lv_obj_t *s_trace1, *s_trace2, *s_trace_awg, *s_trig, *s_mk1, *s_mk2, *s_mkA;
static lv_obj_t *s_meas[3];
static lv_point_precise_t *s_pts, *s_pts2, *s_apts;   /* heap while the screen is open */
static struct scope_frame *s_frame;
static uint32_t s_seen;
#if defined(CONFIG_AW2_AWG)
static uint32_t s_awg_gen;
static int64_t s_awg_draw_ms;
#define AWG_REDRAW_MS 250   /* 4 redraws/s: a setting change is seen within one LVGL refresh or two */
#endif

static bool awg_shown(void)
{
#if defined(CONFIG_AW2_AWG)
	return unit_id_awg_present() != 0 && awg_freq_get() != 0;
#else
	return false;
#endif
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
	lv_obj_t *m = scr_rect(s_scr, 0, 0, 10, 12, c);
	lv_obj_t *l = scr_label(m, &aw_s12, lv_color_black(), 2, 0, "");

	lv_label_set_text_static(l, name);
	lv_obj_set_hidden(m, true);
	return m;
}

static void place_marker(lv_obj_t *m, int y)
{
	lv_obj_set_y(m, GY + 1 + y - 6);
	lv_obj_set_hidden(m, false);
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
	scr_set_text(s_tinfo, t);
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
	scr_set_text(s_tb, b);
	fmt_vdiv(v, sizeof(v), ch1_mv());
	snprintf(b, sizeof(b), "CH1 %s%s", v, persist_cal_scope_ok(0) ? "" : "u");   /* u = uncal */
	scr_set_text(s_vdiv1, b);
	if (fpga_afe_get(1, &a) == 0) {
		fmt_vdiv(v, sizeof(v), a.mv_per_div);
		snprintf(b, sizeof(b), "CH2 %s%s", v, persist_cal_scope_ok(1) ? "" : "u");
	} else {
		snprintf(b, sizeof(b), "CH2 --");
	}
	scr_set_text(s_vdiv2, b);
}

static void update_run_ui(void)
{
	bool run = scope_acq_running();

	scr_set_text(s_run, run ? LV_SYMBOL_PLAY " RUN" : LV_SYMBOL_PAUSE " STOP");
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

#if defined(CONFIG_AW2_AWG)
	const bool arb = A2K_AWG_IS_ARB(awg_cfg()->type);   /* arb data is not kept: nothing to draw */
#else
	const bool arb = false;
#endif
	if (on) {
#if defined(CONFIG_AW2_AWG)
		char f[12], b[24], d[12];

		a2k_fmt_si(f, sizeof(f), (float)awg_freq_get(), "Hz");
		a2k_fmt_si(d, sizeof(d), awg_lane_mv(awg_cfg()) / 1000.0f, "V");
		snprintf(b, sizeof(b), "AWG %s\n%s/d", f, d);
		scr_set_text(s_meas[2], b);
#endif
		awg_trace();
		place_marker(s_mkA, (int)(GH / 2 - AWG_OFF_DIV * GH / A2K_VDIV));
	}
	if (s_trace_awg) {
		if (on && !arb) {
			lv_obj_set_hidden(s_trace_awg, false);
		} else {
			lv_obj_set_hidden(s_trace_awg, true);
			lv_obj_set_hidden(s_mkA, true);
		}
	}
}

static void build_graticule(void)
{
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
	s_trig = scr_label(s_grat, &aw_s12, C_TRIG, 2, 0, "T");
	s_mk1 = marker("1", C_CH1);
	s_mk2 = marker("2", C_CH2);
	s_mkA = marker("A", C_AWG);
	place_marker(s_mk1, GH / 2);
}

static void build_meas_row(void)
{
	scr_rect(s_scr, 0, MEAS_Y - 2, SCR_W, 2, C_SEP);
	scr_rect(s_scr, 0, MEAS_Y, SCR_W, SCR_H - MEAS_Y, C_BAR);
	for (int i = 0; i < 3; i++) {
		s_meas[i] = scr_label(s_scr, &aw_s12, i == 0 ? C_CH1 : i == 1 ? C_CH2 : C_AWG,
				      4 + i * COL_W, MEAS_Y - 2, "");
		lv_obj_set_width(s_meas[i], COL_W);
		lv_label_set_long_mode(s_meas[i], LV_LABEL_LONG_CLIP);
	}
	lv_label_set_text(s_meas[0], "CH1 pp ---\nwaiting");
	lv_label_set_text(s_meas[1], "CH2 --");
	lv_label_set_text(s_meas[2], "AWG --");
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
	scr_rect(s_scr, 0, 0, SCR_W, BAR_H, C_BAR);
	scr_rect(s_scr, 0, BAR_H, SCR_W, 2, C_SEP);
	s_vdiv1 = scr_label(s_scr, &aw_s12, C_CH1, 4, 1, "");
	s_vdiv2 = scr_label(s_scr, &aw_s12, C_CH2, 68, 1, "");
	s_tb = scr_label(s_scr, &aw_s12, lv_color_white(), 112, 1, "");
	s_tinfo = scr_label(s_scr, &aw_s12, C_TRIG, 190, 1, "");
	s_run = scr_label(s_scr, &aw_s12, C_CH2, 244, 1, "");
	combined_band_create(s_scr);
	build_graticule();
	build_meas_row();
	s_seen = 0;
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

	switch (scr_scope_key(key)) {
	case SCR_KEY_TB:
		update_scale_ui();
		update_awg_ui();
		return;
	case SCR_KEY_TRIG:
		break;
	default:
		switch (key) {
		case KEY_TRIG:
			scope_acq_get_trigger(&level, &edge);
			scope_acq_set_trigger(level, (edge + 1) % (FPGA_EDGE_ANY + 1));
			break;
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
	}
	update_trig_ui();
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
		scr_set_text(s_meas[ch], ch ? "CH2 --" : "CH1 --");
		return;
	}
	float vpc = a2k_volts_per_code(mv) * (float)scope_probe_x(c->ch[ch].probe);

	scope_frame_meas(s_frame, ch, i0, n, &m);
	a2k_fmt_si(pp, sizeof(pp), a2k_meas_scaled(A2K_M_PKPK, m.v[A2K_M_PKPK], vpc, s_frame->ts, &unit), "V");
	if (m.ok[A2K_M_FREQ]) {
		a2k_fmt_si(f, sizeof(f), a2k_meas_scaled(A2K_M_FREQ, m.v[A2K_M_FREQ], vpc, s_frame->ts, &unit), "Hz");
	}
	snprintf(b, sizeof(b), m.ok[A2K_M_FREQ] ? "CH%u pp %s\nf %s" : "CH%u pp %s\nflat", ch + 1, pp, f);
	scr_set_text(s_meas[ch], b);
}

void screen_combined_render(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_scr) {
		return;
	}
	combined_band_render();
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
	float first, w;
	int i0, i1, n = 0;

	scr_frame_window(s_frame, &first, &w, &i0, &i1);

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
