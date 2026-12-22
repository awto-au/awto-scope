#ifndef SCREEN_TRACE_H
#define SCREEN_TRACE_H

/* Scope trace as one y-span per screen column, drawn as 1 px fills (awto-2000#289); X-Y keeps its points. */
#include <stdbool.h>
#include <stdint.h>
#include <lvgl.h>

#define TRACE_W 300
#define TRACE_H 175

/* X-Y point i, computed from the live frame when drawn (no point buffer). */
typedef void (*trace_xy_fn)(int i, int *x, int *y);

struct trace {
    lv_obj_t *obj;
    trace_xy_fn xy_fn;   /* set = X-Y points instead of the spans */
    bool stale;   /* drawn before the last change reached a capture: dashed (awto-2000#303) */
    uint8_t lo[TRACE_W], hi[TRACE_W];   /* lo > hi: column empty */
};

void trace_create(struct trace *t, lv_obj_t *parent, lv_color_t col);
void trace_span_begin(void);
/* Next trace point (x nondecreasing) */
void trace_span_pt(int x, int y);
/* Take the built spans; invalidate only what differs from the screen */
void trace_commit(struct trace *t);

#endif
