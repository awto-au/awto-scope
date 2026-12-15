/* Included from lv_conf: default font is aw_b16 (fonts.toml). */
#ifndef AW_LV_FONT_H
#define AW_LV_FONT_H

#define LV_FONT_CUSTOM_DECLARE LV_FONT_DECLARE(aw_b16) LV_FONT_DECLARE(aw_s12) LV_FONT_DECLARE(aw_u28)
#undef LV_FONT_DEFAULT
#define LV_FONT_DEFAULT (&aw_b16)

#endif
