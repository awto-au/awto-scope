#include "meter.h"
#include "screens/screen_waveform.h"
#include "screens/keys.h"
#include "a2k/ui/screen_mgr.h"
#include "scope_acq.h"
#include "scope_autoset.h"
#include "scope_cfg.h"
#include "scope_view.h"
#include "screens/scope_menus.h"
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

LOG_MODULE_REGISTER(a2k_screen_waveform, LOG_LEVEL_INF);

/* ── Layout (320×240) ─────────────────────────────────────────────────────
 *  Y  0.. 19  top bar:  [CH1 badge][CH2 badge][  timebase  ][trig info]
 *  Y 20.. 21  separator line
 *  Y 22..209  graticule  12 div × 8 div  (188px tall, 300px wide, X=10..309)
 *  Y 197..198 separator line
 *  Y 199..239 measurement bar: METER CH1 dc/ac/rms; slots 1-2; slots 3-4 (each tagged by channel colour)
 * ────────────────────────────────────────────────────────────────────────*/

#define SCR_W        320
#define SCR_H        240

#define BAR_H        20
#define SEP_H         2
#define MEAS_H       41   /* 3 rows of 13 px */

#define GRAT_X        10
#define GRAT_Y       (BAR_H + SEP_H)
#define GRAT_W       300
#define GRAT_H       (SCR_H - BAR_H - SEP_H - SEP_H - MEAS_H)   /* 175 */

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
#define COL_METER    lv_color_make(0x00,0xD8,0xFF)   /* cyan: meter row, distinct from CH1/CH2 */

#define LEVEL_STEP  4   /* half the trigger hysteresis band */
#define CODES_FULL  (A2K_VDIV * A2K_CODES_PER_DIV)   /* codes across the graticule height */

static lv_obj_t *s_scr;
static lv_obj_t *s_trace;
static lv_obj_t *s_trig;
static lv_obj_t *s_tinfo;
static lv_obj_t *s_tb;
static lv_obj_t *s_ch[SCOPE_CHANNELS], *s_chtag[SCOPE_CHANNELS];
static lv_obj_t *s_zero[SCOPE_CHANNELS];
static lv_obj_t *s_status;
static lv_obj_t *s_slot[SCOPE_MEAS_SLOTS], *s_slottag[SCOPE_MEAS_SLOTS];
static lv_obj_t *s_meter_val;
static struct meter_stream s_meter;
static lv_obj_t *s_curline[2];
/* heap-allocated while the screen is open; lv_line takes lv_point_precise_t, no narrower type */
static lv_point_precise_t *s_pts;
/* CH2 trace: made on the first frame that carries CH2 (stock V07 backend), so builds without it pay nothing */
static lv_obj_t *s_grat, *s_trace2;
static lv_point_precise_t *s_pts2;
static lv_point_precise_t s_curpts[2][2];
static struct scope_frame *s_frame;
static uint32_t s_seen;
static uint32_t s_cfg_seen = UINT32_MAX;
static bool s_recalled;   /* a stored waveform is on screen: ignore live frames until RUN */
static bool s_dirty;

/* ADC code -> graticule y: A2K_ZERO_CODE at the centre, A2K_CODES_PER_DIV per division, shifted by the
 * channel's vertical position, clipped to the graticule */
static lv_value_precise_t code_to_y(int code, int vpos)
{
    int y = GRAT_H / 2 - (code - A2K_ZERO_CODE + vpos) * GRAT_H / CODES_FULL;

    return (lv_value_precise_t)CLAMP(y, 0, GRAT_H - 1);
}

/* Volts per code of channel ch in cfg c, probe included: what a frame's codes mean on the screen. */
static float vpc(const struct scope_cfg *c, unsigned int ch)
{
    return a2k_volts_per_code(scope_vdiv_mv(c->ch[ch].vdiv)) * (float)scope_probe_x(c->ch[ch].probe);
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

static lv_obj_t *make_label(lv_obj_t *parent, lv_color_t col, int x)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_label_set_text(l, "");
    lv_obj_set_style_text_color(l, col, LV_PART_MAIN);
    lv_obj_set_style_text_font(l, &aw_s12, LV_PART_MAIN);
    lv_obj_set_pos(l, x, 3);
    return l;
}

static lv_color_t ch_col(unsigned int ch)
{
    return ch ? COL_CH2 : COL_CH1;
}

/* Filled colour tag ("CH1", "METER CH1"): says whose reading follows; returns the x after it. */
static lv_obj_t *make_tag(lv_obj_t *parent, const char *txt, lv_color_t col, int x, int y)
{
    lv_obj_t *t = lv_label_create(parent);

    lv_label_set_text(t, txt);
    lv_obj_set_style_text_font(t, &aw_s12, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, COL_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_color(t, col, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(t, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(t, 2, LV_PART_MAIN);
    lv_obj_set_pos(t, x, y);
    return t;
}

static void set_tag(lv_obj_t *t, const char *txt, lv_color_t col)
{
    lv_label_set_text(t, txt);
    lv_obj_set_style_bg_color(t, col, LV_PART_MAIN);
}

/* font height, not object height: the label may not be laid out yet on first call */
static void put_marker(lv_obj_t *m, int y)
{
    int32_t h = lv_font_get_line_height(lv_obj_get_style_text_font(m, LV_PART_MAIN));

    lv_obj_set_y(m, y - h / 2);
}

/* ── top bar: channels, timebase, status, trigger ───────────────────────*/
static void update_trig_ui(const struct scope_cfg *c)
{
    static const char * const edge_sym[] = {
        [FPGA_EDGE_RISING] = LV_SYMBOL_UP, [FPGA_EDGE_FALLING] = LV_SYMBOL_DOWN,
        [FPGA_EDGE_ANY] = LV_SYMBOL_UP LV_SYMBOL_DOWN,
    };
    uint8_t level, edge;
    char v[12];

    scope_acq_get_trigger(&level, &edge);
    unsigned int src = c->trig_src;
    uint16_t gain = src ? s_frame->gain2 : s_frame->gain;   /* sample codes are gain-corrected */

    if (!gain) {
        gain = src ? A2K_CAL_UNITY : scope_acq_gain();
    }
    int cal = a2k_cal_fwd(gain, level);

    a2k_fmt_si(v, sizeof(v), (cal - A2K_ZERO_CODE) * vpc(c, src), "V");
    lv_label_set_text_fmt(s_tinfo, "T%u %s %s", src + 1, edge_sym[MIN(edge, FPGA_EDGE_ANY)], v);
    lv_obj_set_style_text_color(s_tinfo, COL_TRIG, LV_PART_MAIN);
    put_marker(s_trig, code_to_y(CLAMP(cal, 0, 255), c->ch[src].vpos));
}

static void update_scale_ui(const struct scope_cfg *c)
{
    char t[12], v[12], buf[24];

    if (c->disp == SCOPE_DISP_XY) {
        lv_label_set_text(s_tb, "X-Y");
    } else {
        a2k_fmt_si(t, sizeof(t), (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f, "s");
        lv_label_set_text_fmt(s_tb, "%s%s", t, scope_acq_get_timebase() >= A2K_TB_ROLL_FIRST ? " R" : "");
    }
    for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
        const struct scope_ch_cfg *h = &c->ch[ch];

        if (!h->on) {
            snprintf(buf, sizeof(buf), "off");
        } else {
            a2k_fmt_si(v, sizeof(v), scope_vdiv_mv(h->vdiv) / 1000.0f * scope_probe_x(h->probe), "V");
            snprintf(buf, sizeof(buf), "%s %s%s%s", v, scope_coupling_name(h->coupling),
                     h->bw_limit ? " B" : "", h->invert ? " I" : "");
        }
        lv_label_set_text(s_ch[ch], buf);
        lv_obj_set_style_text_color(s_ch[ch], h->on ? ch_col(ch) : COL_DIM, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_chtag[ch], h->on ? ch_col(ch) : COL_DIM, LV_PART_MAIN);
        if (h->on) {
            lv_obj_remove_flag(s_zero[ch], LV_OBJ_FLAG_HIDDEN);
            put_marker(s_zero[ch], code_to_y(A2K_ZERO_CODE, h->vpos));
        } else {
            lv_obj_add_flag(s_zero[ch], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void update_status_ui(void)
{
    enum scope_status st = scope_acq_status();

    lv_label_set_text(s_status, s_recalled ? "REC" : scope_status_name(st));
    lv_obj_set_style_text_color(s_status, st == SCOPE_ST_STOP ? lv_color_make(0xFF, 0x40, 0x40) :
                                          st == SCOPE_ST_WAIT ? lv_color_make(0xFF, 0xA0, 0x00) :
                                                                lv_color_make(0x00, 0xFF, 0x00), LV_PART_MAIN);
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
        s_pts[i].y = code_to_y(128, 0);
    }
    s_trace = lv_line_create(bg);
    lv_line_set_points(s_trace, s_pts, FPGA_CAPTURE_DEPTH);
    lv_obj_set_style_line_color(s_trace, COL_CH1, LV_PART_MAIN);
    lv_obj_set_style_line_width(s_trace, 1, LV_PART_MAIN);
    lv_obj_set_style_line_opa(s_trace, LV_OPA_COVER, LV_PART_MAIN);

    for (int i = 0; i < 2; i++) {   /* cursors: hidden until a mode is chosen */
        s_curline[i] = lv_line_create(bg);
        lv_line_set_points(s_curline[i], s_curpts[i], 2);
        lv_obj_set_style_line_color(s_curline[i], i ? lv_color_make(0x80, 0xC0, 0xFF) : COL_WHITE, LV_PART_MAIN);
        lv_obj_set_style_line_width(s_curline[i], 1, LV_PART_MAIN);
        lv_obj_set_style_line_dash_width(s_curline[i], 4, LV_PART_MAIN);
        lv_obj_set_style_line_dash_gap(s_curline[i], 3, LV_PART_MAIN);
        lv_obj_add_flag(s_curline[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {   /* channel zero markers */
        s_zero[ch] = lv_label_create(bg);
        lv_label_set_text_fmt(s_zero[ch], "%u", ch + 1);
        lv_obj_set_style_text_color(s_zero[ch], ch_col(ch), LV_PART_MAIN);
        lv_obj_set_style_text_font(s_zero[ch], &aw_s12, LV_PART_MAIN);
        lv_obj_set_pos(s_zero[ch], 2, 0);
    }
    /* trigger level marker — magenta T on the left border, moved to the level in render */
    s_trig = lv_label_create(bg);
    lv_label_set_text(s_trig, "T");
    lv_obj_set_style_text_color(s_trig, COL_TRIG, LV_PART_MAIN);
    lv_obj_set_style_text_font(s_trig, &aw_s12, LV_PART_MAIN);
    lv_obj_set_pos(s_trig, GRAT_W - 10, 0);   /* top-left based: render sets y to the level */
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
    lv_obj_set_scrollable(topbar, false);

    s_chtag[0] = make_tag(topbar, "CH1", COL_CH1, 2, 3);
    s_ch[0] = make_label(topbar, COL_CH1, 30);
    s_chtag[1] = make_tag(topbar, "CH2", COL_CH2, 84, 3);
    s_ch[1] = make_label(topbar, COL_CH2, 112);
    s_tb = make_label(topbar, COL_WHITE, 168);
    s_status = make_label(topbar, COL_WHITE, 206);
    s_tinfo = make_label(topbar, COL_TRIG, 244);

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
    lv_obj_set_style_pad_all(measbar, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(measbar, false);

    /* row 0: CH1 meter (DC mean / AC RMS / true RMS over frames); rows 1-2: four slots, each tagged */
    make_tag(measbar, "METER CH1", COL_METER, 4, 0);
    s_meter_val = make_label(measbar, COL_METER, 74);
    lv_obj_set_y(s_meter_val, 0);
    lv_label_set_text(s_meter_val, "---");
    for (int i = 0; i < SCOPE_MEAS_SLOTS; i++) {
        s_slottag[i] = make_tag(measbar, "CH1", COL_CH1, 4 + (i & 1) * 160, 13 + (i >> 1) * 13);
        s_slot[i] = make_label(measbar, COL_CH1, 32 + (i & 1) * 160);
        lv_obj_set_y(s_slot[i], 13 + (i >> 1) * 13);
    }
    lv_label_set_text(s_slot[0], "waiting for trigger");
    memset(&s_meter, 0, sizeof(s_meter));
    scope_menus_create(s_scr, meas_y, MEAS_H);
    scope_menus_set_frame(s_frame);

    lv_screen_load(s_scr);
    s_seen = 0;
    s_cfg_seen = UINT32_MAX;
    s_recalled = false;
    s_dirty = true;
    scope_acq_start();
    LOG_INF("screen_waveform: entered");
}

void screen_waveform_exit(void *ctx)
{
    ARG_UNUSED(ctx);
    scope_acq_stop();
    scope_menus_destroy();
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

    s_dirty = true;
    if (scope_menus_key(key)) {
        return;
    }
    scope_acq_get_trigger(&level, &edge);
    switch (key) {
    case KEY_UP:
        scope_acq_set_trigger(MIN(level + LEVEL_STEP, SCOPE_ACQ_LEVEL_MAX), edge);
        break;
    case KEY_DOWN:
        scope_acq_set_trigger(MAX(level - LEVEL_STEP, SCOPE_ACQ_LEVEL_MIN), edge);
        break;
    case KEY_RIGHT:
    case KEY_LEFT: {
        uint8_t tb = scope_acq_get_timebase();

        if (key == KEY_RIGHT && tb + 1 < a2k_tb_count) {
            scope_acq_set_timebase(tb + 1);
        } else if (key == KEY_LEFT && tb > 0) {
            scope_acq_set_timebase(tb - 1);
        }
        break;
    }
    case KEY_RUN:
        if (scope_acq_running()) {
            scope_acq_stop();
        } else {
            s_recalled = false;
            scope_acq_start();
        }
        break;
    default:
        break;
    }
}

/* ── measurements and cursors ───────────────────────────────────────────*/
/* CH1 meter row: DC mean, AC RMS, total RMS over the last METER_FRAMES_DEFAULT live frames */
static void show_meter(void)
{
    char dc[12], ac[12], rms[12];

    if (!meter_stream_feed(&s_meter, s_frame, 0, METER_FRAMES_DEFAULT) || !s_meter.last.valid) {
        return;
    }
    a2k_fmt_si(dc, sizeof(dc), (float)s_meter.last.dc_uv * 1e-6f, "V");
    a2k_fmt_si(ac, sizeof(ac), (float)s_meter.last.acrms_uv * 1e-6f, "V");
    a2k_fmt_si(rms, sizeof(rms), (float)s_meter.last.rms_uv * 1e-6f, "V");
    lv_label_set_text_fmt(s_meter_val, "DC %s  AC %s  RMS %s", dc, ac, rms);
}

static void show_slots(const struct scope_cfg *c, int i0, int n)
{
    struct a2k_meas_all m[SCOPE_CHANNELS];
    bool have[SCOPE_CHANNELS] = { false, false };
    const struct scope_view *v = scope_view();

    for (int i = 0; i < SCOPE_MEAS_SLOTS; i++) {
        unsigned int ch = v->meas[i].src;
        char val[16] = "---", txt[40];
        const char *unit;

        if (ch && !s_frame->mv_per_div2) {
            ch = 0;
        }
        if (!have[ch] && c->ch[ch].on && n >= 2) {
            a2k_meas_all((ch ? s_frame->s2 : s_frame->s) + i0, (uint16_t)n, &m[ch]);
            have[ch] = true;
        }
        if (have[ch] && m[ch].ok[v->meas[i].item]) {
            float x = a2k_meas_scaled(v->meas[i].item, m[ch].v[v->meas[i].item],
                                      a2k_volts_per_code(ch ? s_frame->mv_per_div2 : s_frame->mv_per_div) *
                                      (float)scope_probe_x(c->ch[ch].probe), s_frame->ts, &unit);

            a2k_fmt_si(val, sizeof(val), x, unit);
        }
        snprintf(txt, sizeof(txt), "%s %s", a2k_meas_name(v->meas[i].item), val);
        lv_label_set_text(s_slot[i], txt);
        lv_obj_set_style_text_color(s_slot[i], ch_col(ch), LV_PART_MAIN);
        set_tag(s_slottag[i], ch ? "CH2" : "CH1", ch_col(ch));
    }
}

/* Cursor lines and their readout (slots 0..3 become A, B, delta, 1/delta or the span). */
static void show_cursors(const struct scope_cfg *c)
{
    const struct scope_view *v = scope_view();
    bool tcur = v->cur_mode == SCOPE_CUR_TIME;
    unsigned int ch = v->cur_src;
    float val[2];
    char s[2][12], d[12], r[12], txt[40];

    for (int k = 0; k < 2; k++) {
        int p = v->cur_pos[tcur][k];

        if (tcur) {
            int x = p * (GRAT_W - 1) / 255;

            s_curpts[k][0] = (lv_point_precise_t){ x, 0 };
            s_curpts[k][1] = (lv_point_precise_t){ x, GRAT_H };
            val[k] = ((float)p / 255.0f * A2K_HDIV - A2K_HDIV / 2.0f + (float)c->hpos / SCOPE_HPOS_UNIT) *
                     (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f;
        } else {
            int y = p * (GRAT_H - 1) / 255;

            s_curpts[k][0] = (lv_point_precise_t){ 0, y };
            s_curpts[k][1] = (lv_point_precise_t){ GRAT_W, y };
            val[k] = ((0.5f - (float)p / 255.0f) * A2K_VDIV - (float)c->ch[ch].vpos / A2K_CODES_PER_DIV) *
                     scope_vdiv_mv(c->ch[ch].vdiv) / 1000.0f * (float)scope_probe_x(c->ch[ch].probe);
        }
        lv_line_set_points(s_curline[k], s_curpts[k], 2);
        lv_obj_remove_flag(s_curline[k], LV_OBJ_FLAG_HIDDEN);
        a2k_fmt_si(s[k], sizeof(s[k]), val[k], tcur ? "s" : "V");
    }
    float dv = val[1] - val[0];

    a2k_fmt_si(d, sizeof(d), dv < 0 ? -dv : dv, tcur ? "s" : "V");
    if (tcur && dv != 0.0f) {
        a2k_fmt_si(r, sizeof(r), 1.0f / (dv < 0 ? -dv : dv), "Hz");
    } else {
        snprintf(r, sizeof(r), "---");
    }
    for (int i = 0; i < SCOPE_MEAS_SLOTS; i++) {
        snprintf(txt, sizeof(txt), i == 0 ? "A %s" : i == 1 ? "B %s" : i == 2 ? "%s %s" : "1/%s %s",
                 i == 0 ? s[0] : i == 1 ? s[1] : i == 2 ? (tcur ? "dT" : "dV") : (tcur ? "dT" : "span"),
                 i == 2 ? d : i == 3 ? (tcur ? r : "") : "");
        lv_label_set_text(s_slot[i], txt);
        lv_obj_set_style_text_color(s_slot[i], i < 2 ? COL_WHITE : ch_col(ch), LV_PART_MAIN);
        set_tag(s_slottag[i], ch ? "CH2" : "CH1", ch_col(ch));
    }
}

/* CH2 on the CH1 time axis: s_pts x for samples i0.. i0 + n - 1 */
static void show_ch2(const struct scope_cfg *c, int i0, int n)
{
    if (!s_frame->mv_per_div2 || !c->ch[1].on) {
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
        s_pts2[i].y = code_to_y(s_frame->s2[i0 + i], c->ch[1].vpos);
    }
    lv_obj_remove_flag(s_trace2, LV_OBJ_FLAG_HIDDEN);
    lv_line_set_points(s_trace2, s_pts2, n);
}

/* X-Y: CH1 across, CH2 up, both on the vertical scale (square). */
static void show_xy(const struct scope_cfg *c)
{
    for (int i = 0; i < FPGA_CAPTURE_DEPTH; i++) {
        int x = GRAT_W / 2 + (s_frame->s[i] - A2K_ZERO_CODE + c->ch[0].vpos) * GRAT_H / CODES_FULL;

        s_pts[i].x = (lv_value_precise_t)CLAMP(x, 0, GRAT_W - 1);
        s_pts[i].y = s_frame->mv_per_div2 ? code_to_y(s_frame->s2[i], c->ch[1].vpos) : code_to_y(A2K_ZERO_CODE, 0);
    }
    lv_line_set_points(s_trace, s_pts, FPGA_CAPTURE_DEPTH);
    lv_obj_remove_flag(s_trace, LV_OBJ_FLAG_HIDDEN);
    if (s_trace2) {
        lv_obj_add_flag(s_trace2, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Draw the A2K_HDIV * time/div around the screen centre: the record holds that or more. */
static void draw(const struct scope_cfg *c)
{
    int n = 0, i0 = 0;

    update_scale_ui(c);
    update_trig_ui(c);
    update_status_ui();
    if (!s_frame->seq) {
        return;
    }
    if (c->disp == SCOPE_DISP_XY) {
        show_xy(c);
    } else {
        float w = (float)A2K_HDIV * (float)a2k_tb_ns[s_frame->tb] * 1e-9f / s_frame->ts;
        float first = SCOPE_ACQ_TRIG_INDEX - w / 2.0f;
        int i1 = MIN(FPGA_CAPTURE_DEPTH - 1, (int)floorf(first + w));

        i0 = MAX(0, (int)ceilf(first));
        for (int i = i0; i <= i1; i++, n++) {
            s_pts[n].x = (lv_value_precise_t)((i - first) * (GRAT_W - 1) / w);
            s_pts[n].y = code_to_y(s_frame->s[i], c->ch[0].vpos);
        }
        lv_line_set_points(s_trace, s_pts, n);   /* re-set to invalidate */
        if (c->ch[0].on) {
            lv_obj_remove_flag(s_trace, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_trace, LV_OBJ_FLAG_HIDDEN);
        }
        show_ch2(c, i0, n);
    }
    if (scope_view()->cur_mode != SCOPE_CUR_OFF) {
        show_cursors(c);
    } else {
        for (int k = 0; k < 2; k++) {
            lv_obj_add_flag(s_curline[k], LV_OBJ_FLAG_HIDDEN);
        }
        show_slots(c, i0, c->disp == SCOPE_DISP_XY ? FPGA_CAPTURE_DEPTH : n);
    }
}

void screen_waveform_render(void *ctx)
{
    ARG_UNUSED(ctx);
    if (!s_scr) {
        return;
    }
    bool fresh = false;

    if (scope_menus_take_recall(s_frame)) {
        s_recalled = true;
        fresh = true;
    } else if (!s_recalled && scope_acq_latest(s_frame, &s_seen)) {
        fresh = true;
        scope_autoset_frame(s_frame);
        show_meter();
    }
    scope_menus_tick();
    uint32_t g = scope_cfg_gen();

    if (fresh || s_dirty || g != s_cfg_seen || scope_autoset_active()) {
        struct scope_cfg c;

        scope_cfg_get(&c);
        draw(&c);
        s_cfg_seen = g;
        s_dirty = false;
    }
}

const a2k_screen_ops_t screen_waveform_ops = {
    .on_enter  = screen_waveform_enter,
    .on_exit   = screen_waveform_exit,
    .on_key    = screen_waveform_key,
    .on_render = screen_waveform_render,
};
