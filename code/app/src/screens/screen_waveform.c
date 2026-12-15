#include "meter.h"
#include "screens/screen_waveform.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "scope_acq.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <lvgl.h>
#include <math.h>

LOG_MODULE_REGISTER(a2k_screen_waveform, LOG_LEVEL_INF);

/* ── Layout (320×240) ─────────────────────────────────────────────────────
 *  Y  0.. 19  top bar:  [CH1 badge][CH2 badge][  timebase  ][trig info]
 *  Y 20.. 21  separator line
 *  Y 22..209  graticule  12 div × 8 div  (188px tall, 300px wide, X=10..309)
 *  Y 210..211 separator line
 *  Y 212..239 measurement bar: meas A | meas B | status
 * ────────────────────────────────────────────────────────────────────────*/

#define SCR_W        320
#define SCR_H        240

#define BAR_H        20
#define SEP_H         2
#define MEAS_H       28

#define GRAT_X        10
#define GRAT_Y       (BAR_H + SEP_H)
#define GRAT_W       300
#define GRAT_H       (SCR_H - BAR_H - SEP_H - SEP_H - MEAS_H)   /* 188 */

/* Fluke palette (RGB565 via lv_color_make) */
#define COL_BG       lv_color_make(0x10,0x10,0x10)
#define COL_TOPBAR   lv_color_make(0x18,0x18,0x18)
#define COL_MEASBAR  lv_color_make(0x18,0x18,0x18)
#define COL_GRAT_BG  lv_color_make(0x08,0x08,0x08)
#define COL_GRID     lv_color_make(0x30,0x30,0x30)
#define COL_BORDER   lv_color_make(0xC0,0xC0,0xC0)
#define COL_CH1      lv_color_make(0xFF,0xE0,0x00)   /* yellow */
#define COL_CH2      lv_color_make(0x00,0xE0,0x40)   /* green  */
#define COL_TRIG     lv_color_make(0xFF,0x40,0xFF)   /* magenta */
#define COL_WHITE    lv_color_white()
#define COL_DIM      lv_color_make(0x60,0x60,0x60)
#define COL_SEP      lv_color_make(0x50,0x50,0x50)

#define LEVEL_STEP  4   /* half the trigger hysteresis band */

static lv_obj_t *s_scr;
static lv_obj_t *s_trace;
static lv_obj_t *s_trig;
static lv_obj_t *s_tinfo;
static lv_obj_t *s_tb;
static lv_obj_t *s_vdiv;
static lv_obj_t *s_meas;
static lv_obj_t *s_run;
/* heap-allocated while the screen is open; lv_line takes lv_point_precise_t, no narrower type */
static lv_point_precise_t *s_pts;
/* CH2 trace: made on the first frame that carries CH2 (stock V07 backend), so builds without it pay nothing */
static lv_obj_t *s_grat, *s_trace2;
static lv_point_precise_t *s_pts2;
static struct scope_frame *s_frame;
static uint32_t s_seen;

/* ADC code -> graticule y: A2K_ZERO_CODE at the centre, A2K_CODES_PER_DIV per division,
 * clipped to the graticule */
static lv_value_precise_t code_to_y(uint8_t code)
{
    int y = GRAT_H / 2 - ((int)code - A2K_ZERO_CODE) * GRAT_H / (A2K_VDIV * A2K_CODES_PER_DIV);

    return (lv_value_precise_t)CLAMP(y, 0, GRAT_H - 1);
}

/* CH1 V/div: last applied, else what the capture thread will apply */
static uint16_t ch1_mv(void)
{
    struct fpga_afe a;

    return fpga_afe_get(0, &a) ? FPGA_AFE_DEFAULT.mv_per_div : a.mv_per_div;
}

/* ── helper: thin horizontal rule ───────────────────────────────────────*/
static void make_sep(lv_obj_t *parent, int y)
{
    lv_obj_t *sep = lv_obj_create(parent);
    lv_obj_set_pos(sep, 0, y);
    lv_obj_set_size(sep, SCR_W, SEP_H);
    lv_obj_set_style_bg_color(sep, COL_SEP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sep, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sep, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(sep, 0, LV_PART_MAIN);
}

/* ── helper: flat label ─────────────────────────────────────────────────*/
static lv_obj_t *make_label(lv_obj_t *parent, const char *txt,
                             lv_color_t col, lv_align_t align,
                             int ox, int oy)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, col, LV_PART_MAIN);
    lv_obj_align(l, align, ox, oy);
    return l;
}

/* ── trigger / run state readouts ───────────────────────────────────────*/
static void update_trig_ui(void)
{
    static const char * const edge_sym[] = {
        [FPGA_EDGE_RISING] = LV_SYMBOL_UP, [FPGA_EDGE_FALLING] = LV_SYMBOL_DOWN,
        [FPGA_EDGE_ANY] = LV_SYMBOL_UP LV_SYMBOL_DOWN,
    };
    uint8_t level, edge;

    char v[12];

    scope_acq_get_trigger(&level, &edge);
    int cal = a2k_cal_fwd(scope_acq_gain(), level);   /* sample codes are gain-corrected */

    a2k_fmt_si(v, sizeof(v), (cal - A2K_ZERO_CODE) * a2k_volts_per_code(ch1_mv()), "V");
    lv_label_set_text_fmt(s_tinfo, "T %s %s", edge_sym[edge], v);
    /* font height, not object height: the label may not be laid out yet on first call */
    int32_t h = lv_font_get_line_height(lv_obj_get_style_text_font(s_trig, LV_PART_MAIN));

    lv_obj_set_y(s_trig, (int32_t)code_to_y((uint8_t)CLAMP(cal, 0, 255)) - h / 2);
}

static void update_scale_ui(void)
{
    char t[12], v[12];

    a2k_fmt_si(t, sizeof(t), a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f, "s");
    a2k_fmt_si(v, sizeof(v), ch1_mv() / 1000.0f, "V");
    lv_label_set_text_fmt(s_tb, "%s/div", t);
    if (s_frame && s_frame->mv_per_div2) {
        char v2[12];

        a2k_fmt_si(v2, sizeof(v2), s_frame->mv_per_div2 / 1000.0f, "V");
        lv_label_set_text_fmt(s_vdiv, "1:%s 2:%s", v, v2);
    } else {
        lv_label_set_text_fmt(s_vdiv, "CH1 %s", v);
    }
}

static void update_run_ui(void)
{
    bool run = scope_acq_running();

    lv_label_set_text(s_run, run ? LV_SYMBOL_PLAY " RUN\nNormal" : LV_SYMBOL_PAUSE " STOP\nNormal");
    lv_obj_set_style_text_color(s_run, run ? lv_color_make(0x00, 0xFF, 0x00)
                                           : lv_color_make(0xFF, 0x40, 0x40), LV_PART_MAIN);
}

/* ── helper: draw grid as individual dot/line objects ───────────────────*/
static void make_graticule(lv_obj_t *parent)
{
    /* Background */
    lv_obj_t *bg = lv_obj_create(parent);
    lv_obj_set_pos(bg, GRAT_X, GRAT_Y);
    lv_obj_set_size(bg, GRAT_W, GRAT_H);
    lv_obj_set_style_bg_color(bg, COL_GRAT_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(bg, COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_width(bg, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(bg, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bg, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(bg, false);   /* full-size trace must not add scrollbars */
    s_grat = bg;

    /* Fluke style: centre cross only (division ticks not drawn yet) */
    int cx = GRAT_W / 2;
    int cy = GRAT_H / 2;

    /* centre cross — horizontal line at cy, vertical line at cx */
    static lv_point_precise_t hline[2], vline[2];
    hline[0].x = 0;       hline[0].y = (lv_value_precise_t)cy;
    hline[1].x = GRAT_W;  hline[1].y = (lv_value_precise_t)cy;
    lv_obj_t *hl = lv_line_create(bg);
    lv_line_set_points(hl, hline, 2);
    lv_obj_set_style_line_color(hl, COL_GRID, LV_PART_MAIN);
    lv_obj_set_style_line_width(hl, 1, LV_PART_MAIN);
    lv_obj_set_style_line_opa(hl, LV_OPA_COVER, LV_PART_MAIN);

    vline[0].x = (lv_value_precise_t)cx;  vline[0].y = 0;
    vline[1].x = (lv_value_precise_t)cx;  vline[1].y = GRAT_H;
    lv_obj_t *vl = lv_line_create(bg);
    lv_line_set_points(vl, vline, 2);
    lv_obj_set_style_line_color(vl, COL_GRID, LV_PART_MAIN);
    lv_obj_set_style_line_width(vl, 1, LV_PART_MAIN);
    lv_obj_set_style_line_opa(vl, LV_OPA_COVER, LV_PART_MAIN);

    /* CH1 trace: one point per capture sample, trigger at the centre column.
     * Flat at mid-scale until the first frame arrives. */
    for (int i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
        s_pts[i].x = (lv_value_precise_t)(i * (GRAT_W - 1) / (FPGA_CAPTURE_DEPTH - 1));
        s_pts[i].y = code_to_y(128);
    }
    s_trace = lv_line_create(bg);
    lv_line_set_points(s_trace, s_pts, FPGA_CAPTURE_DEPTH);
    lv_obj_set_style_line_color(s_trace, COL_CH1, LV_PART_MAIN);
    lv_obj_set_style_line_width(s_trace, 1, LV_PART_MAIN);
    lv_obj_set_style_line_opa(s_trace, LV_OPA_COVER, LV_PART_MAIN);

    /* trigger level marker — magenta T on the left border, moved to the level in render */
    s_trig = lv_label_create(bg);
    lv_label_set_text(s_trig, "T");
    lv_obj_set_style_text_color(s_trig, COL_TRIG, LV_PART_MAIN);
    lv_obj_set_style_text_font(s_trig, &aw_s12, LV_PART_MAIN);
    lv_obj_set_pos(s_trig, 2, 0);   /* top-left based: render sets y to the level */
}

void screen_waveform_enter(void *ctx)
{
    ARG_UNUSED(ctx);

    s_pts = lv_malloc(FPGA_CAPTURE_DEPTH * sizeof(*s_pts));
    s_frame = lv_malloc_zeroed(sizeof(*s_frame));
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, COL_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);

    /* ── top bar ───────────────────────────────────────────────────────*/
    lv_obj_t *topbar = lv_obj_create(s_scr);
    lv_obj_set_pos(topbar, 0, 0);
    lv_obj_set_size(topbar, SCR_W, BAR_H);
    lv_obj_set_style_bg_color(topbar, COL_TOPBAR, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(topbar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(topbar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(topbar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(topbar, 0, LV_PART_MAIN);

    /* CH1 V/div, time/div, trigger. Volts use the nominal scale until calibration. */
    s_vdiv = make_label(topbar, "", COL_CH1, LV_ALIGN_LEFT_MID, 4, 0);
    s_tb = make_label(topbar, "", COL_WHITE, LV_ALIGN_CENTER, 0, 0);
    s_tinfo = make_label(topbar, "", COL_TRIG, LV_ALIGN_RIGHT_MID, -4, 0);

    /* ── separators ────────────────────────────────────────────────────*/
    make_sep(s_scr, BAR_H);
    make_sep(s_scr, BAR_H + SEP_H + GRAT_H);

    /* ── graticule ─────────────────────────────────────────────────────*/
    make_graticule(s_scr);

    /* ── measurement bar ───────────────────────────────────────────────*/
    int meas_y = BAR_H + SEP_H + GRAT_H + SEP_H;
    lv_obj_t *measbar = lv_obj_create(s_scr);
    lv_obj_set_pos(measbar, 0, meas_y);
    lv_obj_set_size(measbar, SCR_W, MEAS_H);
    lv_obj_set_style_bg_color(measbar, COL_MEASBAR, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(measbar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(measbar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(measbar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(measbar, 2, LV_PART_MAIN);
    lv_obj_set_scrollable(measbar, false);   /* two text lines overflow it; no scrollbar */

    /* CH1 measurements left */
    s_meas = lv_label_create(measbar);
    lv_label_set_text(s_meas, "pp ---\nwaiting for trigger");
    lv_obj_set_style_text_color(s_meas, COL_CH1, LV_PART_MAIN);
    lv_obj_set_style_text_font(s_meas, &aw_s12, LV_PART_MAIN);
    lv_obj_align(s_meas, LV_ALIGN_LEFT_MID, 4, 0);

    /* divider */
    lv_obj_t *div = lv_obj_create(measbar);
    lv_obj_set_pos(div, SCR_W/2 - 1, 2);
    lv_obj_set_size(div, 1, MEAS_H - 4);
    lv_obj_set_style_bg_color(div, COL_SEP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(div, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(div, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(div, 0, LV_PART_MAIN);

    /* status right — run state; trigger mode is Normal (wait for a trigger) */
    s_run = lv_label_create(measbar);
    lv_obj_set_style_text_font(s_run, &aw_s12, LV_PART_MAIN);
    lv_obj_align(s_run, LV_ALIGN_RIGHT_MID, -4, 0);

    lv_screen_load(s_scr);
    s_seen = 0;
    scope_acq_start();
    update_trig_ui();
    update_scale_ui();
    update_run_ui();
    LOG_INF("screen_waveform: entered");
}

void screen_waveform_exit(void *ctx)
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
    }
}

void screen_waveform_key(void *ctx, uint8_t key)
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
    default:
        return;   /* other keys: no scope function yet */
    }
    update_trig_ui();
}

static struct meter_stream s_meter;

/* Line 1: DC mean, AC RMS, total RMS over the last frames; line 2: pp and frequency. */
static void show_meas(void)
{
    a2k_measure_t m;
    float vpc = a2k_volts_per_code(s_frame->mv_per_div);
    char pp[12], dc[12] = "---", ac[12] = "---", rms[12] = "---", f[12] = "---";

    a2k_measure(s_frame->s, FPGA_CAPTURE_DEPTH, &m);
    a2k_fmt_si(pp, sizeof(pp), m.pp * vpc, "V");
    if (meter_stream_feed(&s_meter, s_frame, 0, METER_FRAMES_DEFAULT) && s_meter.last.valid) {
        a2k_fmt_si(dc, sizeof(dc), (float)s_meter.last.dc_uv * 1e-6f, "V");
        a2k_fmt_si(ac, sizeof(ac), (float)s_meter.last.acrms_uv * 1e-6f, "V");
        a2k_fmt_si(rms, sizeof(rms), (float)s_meter.last.rms_uv * 1e-6f, "V");
    }
    if (m.period_valid) {
        a2k_fmt_si(f, sizeof(f), 1.0f / (m.period_samples * s_frame->ts), "Hz");
    }
    lv_label_set_text_fmt(s_meas, "dc %s ac %s rms %s\npp %s  f %s", dc, ac, rms, pp, f);
}

/* CH2 on the CH1 time axis: s_pts x for samples i0.. i0 + n - 1 */
static void show_ch2(int i0, int n)
{
    if (!s_frame->mv_per_div2) {
        if (s_trace2) {
            lv_obj_add_flag(s_trace2, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (!s_pts2) {
        s_pts2 = lv_malloc(FPGA_CAPTURE_DEPTH * sizeof(*s_pts2));
        s_trace2 = s_pts2 ? lv_line_create(s_grat) : NULL;
        if (!s_trace2) {
            lv_free(s_pts2);
            s_pts2 = NULL;
            return;
        }
        lv_obj_set_style_line_color(s_trace2, COL_CH2, LV_PART_MAIN);
        lv_obj_set_style_line_width(s_trace2, 1, LV_PART_MAIN);
        lv_obj_set_style_line_opa(s_trace2, LV_OPA_COVER, LV_PART_MAIN);
    }
    for (int i = 0; i < n; i++) {
        s_pts2[i].x = s_pts[i].x;
        s_pts2[i].y = code_to_y(s_frame->s2[i0 + i]);
    }
    lv_obj_remove_flag(s_trace2, LV_OBJ_FLAG_HIDDEN);
    lv_line_set_points(s_trace2, s_pts2, n);
}

/* Draw the A2K_HDIV * time/div around the trigger: the record holds that or more. */
void screen_waveform_render(void *ctx)
{
    ARG_UNUSED(ctx);
    if (!s_scr || !scope_acq_latest(s_frame, &s_seen)) {
        return;
    }
    float w = (float)A2K_HDIV * a2k_tb_ns[s_frame->tb] * 1e-9f / s_frame->ts;
    float first = SCOPE_ACQ_TRIG_INDEX - w / 2.0f;
    int i0 = MAX(0, (int)ceilf(first));
    int i1 = MIN(FPGA_CAPTURE_DEPTH - 1, (int)floorf(first + w));
    int n = 0;

    for (int i = i0; i <= i1; i++, n++) {
        s_pts[n].x = (lv_value_precise_t)((i - first) * (GRAT_W - 1) / w);
        s_pts[n].y = code_to_y(s_frame->s[i]);
    }
    lv_line_set_points(s_trace, s_pts, n);   /* re-set to invalidate */
    show_ch2(i0, n);
    show_meas();
    update_trig_ui();    /* volts follow the frame's V/div */
    update_scale_ui();
}

const a2k_screen_ops_t screen_waveform_ops = {
    .on_enter  = screen_waveform_enter,
    .on_exit   = screen_waveform_exit,
    .on_key    = screen_waveform_key,
    .on_render = screen_waveform_render,
};
