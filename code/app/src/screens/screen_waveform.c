#include "screens/screen_waveform.h"
#include "a2k/ui/screen_mgr.h"
#include "scope_acq.h"
#include "a2k/dsp/measure.h"
#include <zephyr/logging/log.h>
#include <lvgl.h>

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

/* Keypad codes (screen_boot.c key map) */
#define KEY_TRIG    8
#define KEY_UP     10
#define KEY_DOWN   11
#define KEY_ENTER  12
#define KEY_RUN    20

#define LEVEL_STEP  4   /* half the trigger hysteresis band */

static lv_obj_t *s_scr;
static lv_obj_t *s_trace;
static lv_obj_t *s_trig;
static lv_obj_t *s_tinfo;
static lv_obj_t *s_meas;
static lv_obj_t *s_run;
static lv_point_precise_t s_pts[FPGA_CAPTURE_DEPTH];
static struct scope_frame s_frame;
static uint32_t s_seen;

/* ADC code 0..255 -> graticule y (255 at the top) */
static lv_value_precise_t code_to_y(uint8_t code)
{
    return (lv_value_precise_t)((GRAT_H - 1) - (int)code * (GRAT_H - 1) / 255);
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

    scope_acq_get_trigger(&level, &edge);
    lv_label_set_text_fmt(s_tinfo, "T %s %u", edge_sym[edge], level);
    /* font height, not object height: the label may not be laid out yet on first call */
    int32_t h = lv_font_get_line_height(lv_obj_get_style_text_font(s_trig, LV_PART_MAIN));

    lv_obj_set_y(s_trig, (int32_t)code_to_y(level) - h / 2);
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
    lv_obj_set_pos(s_trig, 2, 0);   /* top-left based: render sets y to the level */
}

void screen_waveform_enter(void *ctx)
{
    ARG_UNUSED(ctx);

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

    /* Only what is real today: one 8-bit channel, a 256-sample window, the trigger.
     * Volts/div and time/div need calibration and the sample clock first. */
    make_label(topbar, "CH1", COL_CH1, LV_ALIGN_LEFT_MID, 4, 0);
    make_label(topbar, "256 samples", COL_WHITE, LV_ALIGN_CENTER, 0, 0);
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

    /* CH1 measurements left: ADC codes / samples until calibration and timebase exist */
    s_meas = lv_label_create(measbar);
    lv_label_set_text(s_meas, "pp ---\nwaiting for trigger");
    lv_obj_set_style_text_color(s_meas, COL_CH1, LV_PART_MAIN);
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
    lv_obj_align(s_run, LV_ALIGN_RIGHT_MID, -4, 0);

    lv_screen_load(s_scr);
    s_seen = 0;
    scope_acq_start();
    update_trig_ui();
    update_run_ui();
    LOG_INF("screen_waveform: entered");
}

void screen_waveform_exit(void *ctx)
{
    ARG_UNUSED(ctx);
    scope_acq_stop();
    if (s_scr) { lv_obj_delete(s_scr); s_scr = NULL; }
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
    case KEY_RUN:
        if (scope_acq_running()) {
            scope_acq_stop();
        } else {
            scope_acq_start();
        }
        update_run_ui();
        return;
    case KEY_ENTER:
        a2k_screen_pop();
        return;
    default:
        return;   /* other keys: no scope function yet */
    }
    update_trig_ui();
}

/* x10, rounded: lv_snprintf has no %f by default */
static int tenths(float v)
{
    return (int)(v * 10.0f + (v < 0 ? -0.5f : 0.5f));
}

/* Codes and samples until volts calibration and the sample rate exist. */
static void show_meas(void)
{
    a2k_measure_t m;
    char per[24] = "per ---";

    a2k_measure(s_frame.s, FPGA_CAPTURE_DEPTH, &m);
    if (m.period_valid) {
        int p = tenths(m.period_samples);

        lv_snprintf(per, sizeof(per), "per %d.%d smp", p / 10, p % 10);
    }
    int rms = tenths(m.ac_rms);

    if (m.level_valid) {
        lv_label_set_text_fmt(s_meas, "pp %u  rms %d.%d\n%s  duty %d%%", m.pp, rms / 10, rms % 10,
                              per, (int)(m.duty_pct + 0.5f));
    } else {
        lv_label_set_text_fmt(s_meas, "pp %u  rms %d.%d\nflat: no timing", m.pp, rms / 10, rms % 10);
    }
}

void screen_waveform_render(void *ctx)
{
    ARG_UNUSED(ctx);
    if (!s_scr || !scope_acq_latest(&s_frame, &s_seen)) {
        return;
    }
    for (int i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
        s_pts[i].y = code_to_y(s_frame.s[i]);
    }
    lv_line_set_points(s_trace, s_pts, FPGA_CAPTURE_DEPTH);   /* re-set to invalidate */
    show_meas();
}

const a2k_screen_ops_t screen_waveform_ops = {
    .on_enter  = screen_waveform_enter,
    .on_exit   = screen_waveform_exit,
    .on_key    = screen_waveform_key,
    .on_render = screen_waveform_render,
};
