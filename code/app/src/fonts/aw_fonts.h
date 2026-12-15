#ifndef AW_FONTS_H
#define AW_FONTS_H

#include <lvgl.h>

/* One row per generated font (aw_fonts_gen.c, from code/app/fonts/fonts.toml) */
typedef struct {
	const char *name;
	const lv_font_t *font;
	uint8_t px;
	uint8_t bpp;          /* 1/2/4/8 = mask, 16 = RGB565 pre-composited */
	uint32_t flash;       /* glyph data + tables, bytes (generator count) */
	const char *sample;   /* UTF-8 line for the diag page; "" = strip font */
} aw_font_info_t;

extern const aw_font_info_t aw_fonts[];
extern const unsigned int aw_fonts_n;

#endif /* AW_FONTS_H */
