#include "meter.h"
#include "screens/screen_waveform.h"
#include "screens/keys.h"
#include "screens/screen_common.h"
#include "screens/screen_trace.h"
#include "screens/waveform_meas.h"
#include "a2k/ui/screen_mgr.h"
#include "scope_acq.h"
#include "scope_autoset.h"
#include "scope_cfg.h"
#include "scope_view.h"
#include "a2k_board/persist.h"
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
 *  Y 20.. 21  separator line; graticule 12 div × 8 div below it, 300 px wide at X=10
 *  then a separator line and the measurement bar (meter CH1, 4 slots tagged by channel colour)
 * ────────────────────────────────────────────────────────────────────────*/

#define SCR_W        320
#define SCR_H        240

#define BAR_H        20
#define SEP_H         2
#define MEAS_H       41   /* 3 rows of 13 px */

#define GRAT_X        10
#define GRAT_Y       (BAR_H + SEP_H)
#define GRAT_W       TRACE_W
#define GRAT_H       (SCR_H - BAR_H - SEP_H - SEP_H - MEAS_H)
_Static_assert(GRAT_H == TRACE_H, "trace height");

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

#define CODES_FULL  (A2K_VDIV * A2K_CODES_PER_DIV)   /* codes across the graticule height */

static lv_obj_t *s_scr;
static lv_obj_t *s_trig;
static lv_obj_t *s_tinfo;
static lv_obj_t *s_tb;
static lv_obj_t *s_ch[SCOPE_CHANNELS], *s_chtag[SCOPE_CHANNELS];
static lv_obj_t *s_zero[SCOPE_CHANNELS];
static lv_obj_t *s_status;
static lv_obj_t *s_digtag;   /* DIG: the trace is 2-level run-length data, not analog */
static struct trace s_tr[2];
static lv_obj_t *s_grat;
static struct scope_frame *s_frame;
static uint32_t s_seen;
static bool s_settling;   /* scope_acq_settling() at the last render */
static uint32_t s_cfg_seen = UINT32_MAX;
static bool s_recalled;   /* a stored waveform is on screen: ignore live frames until RUN */
static bool s_dirty;

/* ADC code -> graticule y: A2K_ZERO_CODE at the centre, A2K_CODES_PER_DIV per division, shifted by the
 * channel's vertical position, clipped to the graticule */
static int code_to_y(int code, int vpos)
{
    int y = GRAT_H / 2 - (code - A2K_ZERO_CODE + vpos) * GRAT_H / CODES_FULL;

    return CLAMP(y, 0, GRAT_H - 1);
}

/* Sample i on the screen's columns: record index first is the left edge, w samples span the width */
static int col_x(int i, float first, float w)
{
    return CLAMP((int)(((float)i - first) * (GRAT_W - 1) / w), 0, GRAT_W - 1);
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

static lv_color_t ch_col(unsigned int ch)
{
    return ch ? COL_CH2 : COL_CH1;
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
    char v[12], buf[24];

    if (c->digital) {   /* the digital edge uses the logic thresholds, not the analog trigger level */
        int lo, hi;
        char vl[12], vh[12];

        scope_dig_mv(c, &lo, &hi);
        a2k_fmt_si(vl, sizeof(vl), (float)lo / 1000.0f, "V");
        a2k_fmt_si(vh, sizeof(vh), (float)hi / 1000.0f, "V");
        snprintf(buf, sizeof(buf), "DIG L%s H%s", vl, vh);
        scr_set_text(s_digtag, buf);
        scr_set_text(s_tinfo, "");
        lv_obj_set_hidden(s_trig, true);
        return;
    }
    lv_obj_set_hidden(s_trig, false);
    scope_acq_get_trigger(&level, &edge);
    unsigned int src = scope_acq_trig_src();
    uint16_t gain = src ? s_frame->gain2 : s_frame->gain;   /* sample codes are gain-corrected */

    if (!gain) {
        gain = src ? A2K_CAL_UNITY : scope_acq_gain();
    }
    int cal = a2k_cal_fwd(gain, level);

    a2k_fmt_si(v, sizeof(v), (cal - A2K_ZERO_CODE - scope_acq_vpos_dac(src)) * vpc(c, src), "V");
    snprintf(buf, sizeof(buf), "T%u %s %s", src + 1, edge_sym[MIN(edge, FPGA_EDGE_ANY)], v);
    scr_set_text(s_tinfo, buf);
    put_marker(s_trig, code_to_y(CLAMP(cal, 0, 255), scope_acq_vpos_view(c->ch[src].vpos)));
}

static void update_scale_ui(const struct scope_cfg *c)
{
    char t[12], v[12], buf[24];

    if (c->disp == SCOPE_DISP_XY) {
        scr_set_text(s_tb, "X-Y");
    } else {
        a2k_fmt_si(t, sizeof(t), (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f, "s");
        snprintf(buf, sizeof(buf), "%s%s", t, scope_acq_get_timebase() >= A2K_TB_ROLL_FIRST ? " R" : "");
        scr_set_text(s_tb, buf);
    }
    lv_obj_set_hidden(s_digtag, !c->digital);
    for (unsigned int ch = 0; ch < SCOPE_CHANNELS; ch++) {
        const struct scope_ch_cfg *h = &c->ch[ch];

        if (!h->on) {
            snprintf(buf, sizeof(buf), "off");
        } else {
            a2k_fmt_si(v, sizeof(v), scope_vdiv_mv(h->vdiv) / 1000.0f * scope_probe_x(h->probe), "V");
            snprintf(buf, sizeof(buf), "%s %s%s%s%s", v, scope_coupling_name(h->coupling),
                     h->bw_limit ? " B" : "", h->invert ? " I" : "", persist_cal_scope_ok(ch) ? "" : " U");   /* U = uncal */
        }
        scr_set_text(s_ch[ch], buf);
        scr_set_text_color(s_ch[ch], h->on ? ch_col(ch) : COL_DIM);
        scr_set_bg_color(s_chtag[ch], h->on ? ch_col(ch) : COL_DIM);
        lv_obj_set_hidden(s_zero[ch], !h->on);
        if (h->on) {
            put_marker(s_zero[ch], code_to_y(A2K_ZERO_CODE, h->vpos));
        }
    }
}

static void update_status_ui(void)
{
    enum scope_status st = scope_acq_status();

    scr_set_text(s_status, s_recalled ? "REC" : s_settling ? "SETTLE" : scope_status_name(st));
    scr_set_text_color(s_status, st == SCOPE_ST_STOP || s_settling ? lv_color_make(0xFF, 0x40, 0x40) :
                             st == SCOPE_ST_WAIT ? lv_color_make(0xFF, 0xA0, 0x00) :
                                                   lv_color_make(0x00, 0xFF, 0x00));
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

    /* CH1 trace: flat at mid-scale until the first frame arrives */
    trace_create(&s_tr[0], bg, COL_CH1);
    trace_span_begin();
    trace_span_pt(0, code_to_y(128, 0));
    trace_span_pt(GRAT_W - 1, code_to_y(128, 0));
    trace_commit(&s_tr[0]);

    wfm_cursors_create(bg);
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

    s_chtag[0] = scr_tag(topbar, "CH1", COL_CH1, 2, 3);
    s_ch[0] = scr_label(topbar, &aw_s12, COL_CH1, 30, 3, "");
    s_chtag[1] = scr_tag(topbar, "CH2", COL_CH2, 84, 3);
    s_ch[1] = scr_label(topbar, &aw_s12, COL_CH2, 112, 3, "");
    s_tb = scr_label(topbar, &aw_s12, COL_WHITE, 168, 3, "");
    s_status = scr_label(topbar, &aw_s12, COL_WHITE, 206, 3, "");
    s_tinfo = scr_label(topbar, &aw_s12, COL_TRIG, 244, 3, "");

    /* ── separators ────────────────────────────────────────────────────*/
    make_sep(s_scr, BAR_H);
    make_sep(s_scr, BAR_H + SEP_H + GRAT_H);

    /* ── graticule ─────────────────────────────────────────────────────*/
    make_graticule(s_scr);
    s_digtag = scr_tag(s_scr, "DIG", lv_color_make(0xFF, 0xA0, 0x00), GRAT_X + 4, GRAT_Y + 4);
    lv_obj_set_hidden(s_digtag, true);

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

    wfm_create(measbar);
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
        lv_free(s_frame);
        s_tr[0].obj = NULL;
        s_tr[1].obj = NULL;
        s_frame = NULL;
    }
}

void screen_waveform_key(void *ctx, uint8_t key)
{
    ARG_UNUSED(ctx);
    s_dirty = true;
    if (scope_menus_key(key)) {
        return;
    }
    if (scr_scope_key(key)) {
        return;
    }
    switch (key) {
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

/* CH2 on the CH1 time axis: samples i0..i1 */
static void show_ch2(const struct scope_cfg *c, int i0, int i1, float first, float w)
{
    struct trace *t = &s_tr[1];

    if (!scope_frame_has(s_frame, 1) || !c->ch[1].on) {
        if (t->obj) {
            lv_obj_set_hidden(t->obj, true);
        }
        return;
    }
    if (!t->obj) {
        trace_create(t, s_grat, COL_CH2);
        t->stale = s_settling;
    }
    trace_span_begin();
    for (int i = i0; i <= i1; i++) {
        trace_span_pt(col_x(i, first, w), code_to_y(s_frame->s2[i], scope_acq_vpos_view(c->ch[1].vpos)));
    }
    lv_obj_set_hidden(t->obj, false);
    trace_commit(t);
}

static int s_xy_vpos[2];   /* CH1, CH2 position codes of the X-Y points */

static void xy_point(int i, int *px, int *py)
{
    *px = CLAMP(GRAT_W / 2 + (s_frame->s[i] - A2K_ZERO_CODE + s_xy_vpos[0]) * GRAT_H / CODES_FULL, 0, GRAT_W - 1);
    *py = s_frame->mv_per_div2 ? code_to_y(s_frame->s2[i], s_xy_vpos[1]) : code_to_y(A2K_ZERO_CODE, 0);
}

/* X-Y: CH1 across, CH2 up, both on the vertical scale (square). */
static void show_xy(const struct scope_cfg *c)
{
    if (!scope_frame_has(s_frame, 0) || !scope_frame_has(s_frame, 1)) {   /* needs both axes captured */
        lv_obj_set_hidden(s_tr[0].obj, true);
        return;
    }
    s_xy_vpos[0] = scope_acq_vpos_view(c->ch[0].vpos);
    s_xy_vpos[1] = scope_acq_vpos_view(c->ch[1].vpos);
    s_tr[0].xy_fn = xy_point;
    lv_obj_set_hidden(s_tr[0].obj, false);
    lv_obj_invalidate(s_tr[0].obj);
    if (s_tr[1].obj) {
        lv_obj_set_hidden(s_tr[1].obj, true);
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
        float w, first;
        int i1;

        scr_frame_window(s_frame, &first, &w, &i0, &i1);
        trace_span_begin();
        for (int i = i0; i <= i1; i++, n++) {
            trace_span_pt(col_x(i, first, w), code_to_y(s_frame->s[i], scope_acq_vpos_view(c->ch[0].vpos)));
        }
        lv_obj_set_hidden(s_tr[0].obj, !c->ch[0].on || !scope_frame_has(s_frame, 0));
        trace_commit(&s_tr[0]);
        show_ch2(c, i0, i1, first, w);
    }
    if (scope_view()->cur_mode != SCOPE_CUR_OFF) {
        wfm_cursors(c);
    } else {
        wfm_cursors_hide();
        wfm_slots(s_frame, c, i0, c->disp == SCOPE_DISP_XY ? FPGA_CAPTURE_DEPTH : n);
    }
}

void screen_waveform_render(void *ctx)
{
    ARG_UNUSED(ctx);
    if (!s_scr) {
        return;
    }
    bool fresh = false;

    if (scope_menus_take_recall()) {
        s_recalled = true;
        fresh = true;
    } else if (!s_recalled && scope_acq_latest(s_frame, &s_seen)) {
        fresh = true;
        scope_autoset_frame(s_frame);
        wfm_meter(s_frame);
    }
    scope_menus_tick();
    uint32_t g = scope_cfg_gen();
    bool settling = !s_recalled && scope_acq_settling();

    if (settling != s_settling) {   /* old trace stays on screen until the change is captured: dash it */
        s_settling = settling;
        s_dirty = true;
        for (int k = 0; k < 2; k++) {
            s_tr[k].stale = settling;
            if (s_tr[k].obj) {
                lv_obj_invalidate(s_tr[k].obj);
            }
        }
    }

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
