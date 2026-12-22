#ifndef COMBINED_BAND_H
#define COMBINED_BAND_H

/* DMM value band of the combined screen (awto-2000#255): value strips, unit, function tags. */
#include <lvgl.h>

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

/* Build the band and its separator on scr (geometry in code/vendors mockups, variant B2) */
void combined_band_create(lv_obj_t *scr);
/* Redraw from the newest meter reading; current mode paints the band red (#256) */
void combined_band_render(void);

#endif
