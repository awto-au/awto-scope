#include "screens/waveform_meas.h"
#include "screens/screen_common.h"
#include "screens/screen_trace.h"
#include "meter.h"
#include "scope_view.h"
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/scale.h"
#include <stdio.h>
#include <string.h>

#define COL_CH1    lv_color_make(0xFF,0xE0,0x00)
#define COL_CH2    lv_color_make(0x00,0xE0,0x40)
#define COL_WHITE  lv_color_white()
#define COL_METER  lv_color_make(0x00,0xD8,0xFF)   /* cyan: meter row, distinct from CH1/CH2 */

static lv_obj_t *s_slot[SCOPE_MEAS_SLOTS], *s_slottag[SCOPE_MEAS_SLOTS];
static lv_obj_t *s_meter_val;
static struct meter_stream s_meter;
static lv_obj_t *s_curline[2];
static lv_point_precise_t s_curpts[2][2];

static lv_color_t ch_col(unsigned int ch)
{
    return ch ? COL_CH2 : COL_CH1;
}

void wfm_cursors_create(lv_obj_t *grat)
{
    for (int i = 0; i < 2; i++) {   /* cursors: hidden until a mode is chosen */
        s_curline[i] = lv_line_create(grat);
        lv_line_set_points(s_curline[i], s_curpts[i], 2);
        lv_obj_set_style_line_color(s_curline[i], i ? lv_color_make(0x80, 0xC0, 0xFF) : COL_WHITE, LV_PART_MAIN);
        lv_obj_set_style_line_width(s_curline[i], 1, LV_PART_MAIN);
        lv_obj_set_style_line_dash_width(s_curline[i], 4, LV_PART_MAIN);
        lv_obj_set_style_line_dash_gap(s_curline[i], 3, LV_PART_MAIN);
        lv_obj_set_hidden(s_curline[i], true);
    }
}

void wfm_cursors_hide(void)
{
    for (int k = 0; k < 2; k++) {
        lv_obj_set_hidden(s_curline[k], true);
    }
}

/* row 0: CH1 meter (DC mean / AC RMS / true RMS over frames); rows 1-2: four slots, each tagged */
void wfm_create(lv_obj_t *measbar)
{
    scr_tag(measbar, "METER CH1", COL_METER, 4, 0);
    s_meter_val = scr_label(measbar, &aw_s12, COL_METER, 74, 0, "---");
    for (int i = 0; i < SCOPE_MEAS_SLOTS; i++) {
        s_slottag[i] = scr_tag(measbar, "CH1", COL_CH1, 4 + (i & 1) * 160, 13 + (i >> 1) * 13);
        s_slot[i] = scr_label(measbar, &aw_s12, COL_CH1, 32 + (i & 1) * 160, 13 + (i >> 1) * 13, "");
    }
    lv_label_set_text(s_slot[0], "waiting for trigger");
    memset(&s_meter, 0, sizeof(s_meter));
}

/* CH1 meter row: DC mean, AC RMS, total RMS over the last METER_FRAMES_DEFAULT live frames */
void wfm_meter(const struct scope_frame *fr)
{
    char dc[12], ac[12], rms[12], buf[48];

    if (!meter_stream_feed(&s_meter, fr, 0, METER_FRAMES_DEFAULT) || !s_meter.last.valid) {
        scr_set_text(s_meter_val, "DC ---  AC ---  RMS ---");   /* CH1 off, or no reading yet */
        return;
    }
    a2k_fmt_si(dc, sizeof(dc), (float)s_meter.last.dc_uv * 1e-6f, "V");
    a2k_fmt_si(ac, sizeof(ac), (float)s_meter.last.acrms_uv * 1e-6f, "V");
    a2k_fmt_si(rms, sizeof(rms), (float)s_meter.last.rms_uv * 1e-6f, "V");
    snprintf(buf, sizeof(buf), "DC %s  AC %s  RMS %s", dc, ac, rms);
    scr_set_text(s_meter_val, buf);
}

void wfm_slots(const struct scope_frame *fr, const struct scope_cfg *c, int i0, int n)
{
    struct a2k_meas_all m[SCOPE_CHANNELS];
    bool have[SCOPE_CHANNELS] = { false, false };
    const struct scope_view *v = scope_view();

    for (int i = 0; i < SCOPE_MEAS_SLOTS; i++) {
        unsigned int ch = v->meas[i].src;
        char val[16] = "---", txt[40];
        const char *unit;

        if (!have[ch] && c->ch[ch].on && scope_frame_has(fr, ch) && n >= 2) {
            scope_frame_meas(fr, ch, i0, n, &m[ch]);
            have[ch] = true;
        }
        if (have[ch] && m[ch].ok[v->meas[i].item]) {
            float x = a2k_meas_scaled(v->meas[i].item, m[ch].v[v->meas[i].item],
                                      a2k_volts_per_code(ch ? fr->mv_per_div2 : fr->mv_per_div) *
                                      (float)scope_probe_x(c->ch[ch].probe), fr->ts, &unit);

            a2k_fmt_si(val, sizeof(val), x, unit);
        }
        snprintf(txt, sizeof(txt), "%s %s", a2k_meas_name(v->meas[i].item), val);
        scr_set_text(s_slot[i], txt);
        scr_set_text_color(s_slot[i], ch_col(ch));
        scr_set_tag(s_slottag[i], ch ? "CH2" : "CH1", ch_col(ch));
    }
}

/* Cursor lines and their readout (slots 0..3 become A, B, delta, 1/delta or the span). */
void wfm_cursors(const struct scope_cfg *c)
{
    const struct scope_view *v = scope_view();
    bool tcur = v->cur_mode == SCOPE_CUR_TIME;
    unsigned int ch = v->cur_src;
    float val[2];
    char s[2][12], d[12], r[12], txt[40];

    for (int k = 0; k < 2; k++) {
        int p = v->cur_pos[tcur][k];
        lv_point_precise_t pts[2];

        if (tcur) {
            int x = p * (TRACE_W - 1) / 255;

            pts[0] = (lv_point_precise_t){ x, 0 };
            pts[1] = (lv_point_precise_t){ x, TRACE_H };
            val[k] = scope_view_cur_value(c, true, ch, (uint8_t)p);
        } else {
            int y = p * (TRACE_H - 1) / 255;

            pts[0] = (lv_point_precise_t){ 0, y };
            pts[1] = (lv_point_precise_t){ TRACE_W, y };
            val[k] = scope_view_cur_value(c, false, ch, (uint8_t)p);
        }
        if (memcmp(pts, s_curpts[k], sizeof(pts))) {
            memcpy(s_curpts[k], pts, sizeof(pts));
            lv_line_set_points(s_curline[k], s_curpts[k], 2);
        }
        lv_obj_set_hidden(s_curline[k], false);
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
        scr_set_text(s_slot[i], txt);
        scr_set_text_color(s_slot[i], i < 2 ? COL_WHITE : ch_col(ch));
        scr_set_tag(s_slottag[i], ch ? "CH2" : "CH1", ch_col(ch));
    }
}
