#include "screens/screen_trace.h"
#include <string.h>
#include <zephyr/sys/util.h>
#include "scope_acq.h"

#define STALE_DASH 4      /* columns on / off while the trace is stale */

static uint8_t s_nlo[TRACE_W], s_nhi[TRACE_W];   /* spans being built */
static int s_px, s_py;
static bool s_havep;
static struct { uint16_t x, y; } s_xy[FPGA_CAPTURE_DEPTH];

void trace_xy_set(int i, int x, int y)
{
    s_xy[i].x = (uint16_t)x;
    s_xy[i].y = (uint16_t)y;
}

static void span_add(int x, int a, int b)
{
    if (a > b) {
        int t = a;

        a = b;
        b = t;
    }
    s_nlo[x] = MIN(s_nlo[x], a);
    s_nhi[x] = MAX(s_nhi[x], b);
}

void trace_span_begin(void)
{
    memset(s_nlo, 255, sizeof(s_nlo));
    memset(s_nhi, 0, sizeof(s_nhi));
    s_havep = false;
}

/* Next trace point (x nondecreasing): each column the segment crosses gets the y range of its
 * +-0.5 px slice, so the columns join up like a 1 px line. */
void trace_span_pt(int x, int y)
{
    int dx = x - s_px, dy = y - s_py;

    if (!s_havep) {
        span_add(x, y, y);
    } else if (dx <= 0) {
        span_add(x, dx ? y : s_py, y);
    } else {
        for (int c = s_px; c <= x; c++) {
            int a = c == s_px ? s_py : s_py + dy * (2 * (c - s_px) - 1) / (2 * dx);
            int b = c == x ? y : s_py + dy * (2 * (c - s_px) + 1) / (2 * dx);

            span_add(c, a, b);
        }
    }
    s_px = x;
    s_py = y;
    s_havep = true;
}

/* Take the built spans; invalidate only the columns (and y range) that differ from what is on screen. */
void trace_commit(struct trace *t)
{
    int c0 = TRACE_W, c1 = -1, y0 = TRACE_H, y1 = -1;

    for (int c = 0; c < TRACE_W; c++) {
        if (t->lo[c] != s_nlo[c] || t->hi[c] != s_nhi[c]) {
            c0 = MIN(c0, c);
            c1 = c;
            y0 = MIN(y0, MIN(t->lo[c], s_nlo[c]));
            y1 = MAX(y1, MAX(t->hi[c], s_nhi[c]));
        }
    }
    memcpy(t->lo, s_nlo, sizeof(t->lo));
    memcpy(t->hi, s_nhi, sizeof(t->hi));
    if (t->xy) {
        t->xy = false;
        lv_obj_invalidate(t->obj);
    } else if (c1 >= 0) {
        lv_area_t a;

        lv_obj_get_coords(t->obj, &a);
        a.x2 = a.x1 + c1;
        a.x1 += c0;
        a.y2 = a.y1 + y1;
        a.y1 += y0;
        lv_obj_invalidate_area(t->obj, &a);
    }
}

static void trace_draw(lv_event_t *e)
{
    struct trace *t = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    const lv_area_t *clip = &layer->_clip_area;
    lv_area_t a;
    lv_draw_line_dsc_t ld;

    lv_obj_get_coords(t->obj, &a);
    lv_draw_line_dsc_init(&ld);
    ld.base.layer = layer;
    lv_obj_init_draw_line_dsc(t->obj, LV_PART_MAIN, &ld);
    if (t->xy) {
        for (int i = 0; i + 1 < FPGA_CAPTURE_DEPTH; i++) {
            ld.p1.x = a.x1 + s_xy[i].x;
            ld.p1.y = a.y1 + s_xy[i].y;
            ld.p2.x = a.x1 + s_xy[i + 1].x;
            ld.p2.y = a.y1 + s_xy[i + 1].y;
            lv_draw_line(layer, &ld);
        }
        return;
    }

    lv_draw_fill_dsc_t f;

    lv_draw_fill_dsc_init(&f);
    f.color = ld.color;
    f.opa = ld.opa;
    int x1 = MIN(TRACE_W - 1, clip->x2 - a.x1);

    for (int x = MAX(0, clip->x1 - a.x1); x <= x1;) {
        int lo = t->lo[x], hi = t->hi[x], end = x;

        if (lo > hi || (t->stale && (x / STALE_DASH) % 2)) {
            x++;
            continue;
        }
        while (end < x1 && t->lo[end + 1] == lo && t->hi[end + 1] == hi &&
               !(t->stale && (end + 1) % STALE_DASH == 0)) {
            end++;
        }
        if (a.y1 + hi >= clip->y1 && a.y1 + lo <= clip->y2) {
            lv_area_t r = { a.x1 + x, a.y1 + lo, a.x1 + end, a.y1 + hi };

            lv_draw_fill(layer, &f, &r);
        }
        x = end + 1;
    }
}

void trace_create(struct trace *t, lv_obj_t *parent, lv_color_t col)
{
    t->obj = lv_obj_create(parent);
    lv_obj_remove_style_all(t->obj);
    lv_obj_set_clickable(t->obj, false);
    lv_obj_set_scrollable(t->obj, false);
    lv_obj_set_pos(t->obj, 0, 0);
    lv_obj_set_size(t->obj, TRACE_W, TRACE_H);
    lv_obj_set_style_line_color(t->obj, col, LV_PART_MAIN);
    lv_obj_set_style_line_width(t->obj, 1, LV_PART_MAIN);
    lv_obj_add_event_cb(t->obj, trace_draw, LV_EVENT_DRAW_MAIN, t);
    trace_span_begin();
    trace_commit(t);
}
