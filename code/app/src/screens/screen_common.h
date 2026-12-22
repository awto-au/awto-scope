#ifndef SCREEN_COMMON_H
#define SCREEN_COMMON_H

/* Scaffolding shared by the LVGL screens: widget makers, change-only text set, scope key and frame helpers. */
#include <stdint.h>
#include <lvgl.h>
#include "scope_acq.h"

lv_obj_t *scr_rect(lv_obj_t *p, int x, int y, int w, int h, lv_color_t c);
lv_obj_t *scr_label(lv_obj_t *p, const lv_font_t *f, lv_color_t c, int x, int y, const char *t);
/* LVGL redraws even an unchanged string: only set on a change */
void scr_set_text(lv_obj_t *l, const char *t);

/* Filled colour tag on the dark background: says whose reading follows */
lv_obj_t *scr_tag(lv_obj_t *p, const char *txt, lv_color_t col, int x, int y);
void scr_set_tag(lv_obj_t *t, const char *txt, lv_color_t col);
void scr_set_text_color(lv_obj_t *o, lv_color_t c);
void scr_set_bg_color(lv_obj_t *o, lv_color_t c);

/* Four softkey buttons across the bottom, black on white; bg[] may be NULL */
void scr_softkeys(lv_obj_t *scr, lv_obj_t *key[4], lv_obj_t *bg[4], const char *const *txt, int y, int h);

/* One-label-per-character readout in a strip font (code points U+E000..); centred on x0 + span/2 */
void scr_put_strips(lv_obj_t *const *lbl, int nlbl, const lv_font_t *f, const char *set, int strips,
		    const char *t, int x0, int span);

/* Dark text page: nrows labels from (x, y0) step dy, row 0 white, last row grey footer at foot_y; loads it */
lv_obj_t *scr_text_page(lv_obj_t **row, int nrows, const lv_font_t *f, int x, int y0, int dy, int foot_y,
			const char *foot);

enum { SCR_KEY_NONE, SCR_KEY_TRIG, SCR_KEY_TB };
/* UP/DOWN trigger level, LEFT/RIGHT time/div; returns what changed */
int scr_scope_key(uint8_t key);
/* Samples on screen for a frame: record index of the left edge, width in samples, first and last index */
void scr_frame_window(const struct scope_frame *f, float *first, float *w, int *i0, int *i1);

#endif
