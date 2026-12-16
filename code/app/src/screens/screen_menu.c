/* Menu: settings list. One row so far: Boot to (combined screen / last mode), awto-2000#255.
 * Keys: ENTER/LEFT/RIGHT/UP/DOWN toggle the value; mode keys and HEAD leave (app_key). */
#include "screens/screen_menu.h"
#include "screens/keys.h"
#include "screens/screen_auto.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/persist.h"
#include <lvgl.h>

static lv_obj_t *s_scr, *s_val;

static const char *boot_text(void)
{
	return persist_boot_get() == PERSIST_BOOT_LAST ? "Last mode" : "Combined screen";
}

void screen_menu_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);

	lv_obj_t *t = lv_label_create(s_scr);

	lv_label_set_text(t, LV_SYMBOL_LIST "  Menu");
	lv_obj_set_style_text_color(t, lv_color_white(), LV_PART_MAIN);
	lv_obj_align(t, LV_ALIGN_TOP_LEFT, 6, 6);

	lv_obj_t *k = lv_label_create(s_scr);

	lv_label_set_text(k, "Boot to");
	lv_obj_set_style_text_color(k, lv_color_make(0xC0, 0xC0, 0xC0), LV_PART_MAIN);
	lv_obj_align(k, LV_ALIGN_TOP_LEFT, 6, 40);
	s_val = lv_label_create(s_scr);
	lv_label_set_text(s_val, boot_text());
	lv_obj_set_style_text_color(s_val, lv_color_make(0xFF, 0xE0, 0x00), LV_PART_MAIN);
	lv_obj_align(s_val, LV_ALIGN_TOP_RIGHT, -6, 40);

	lv_obj_t *h = lv_label_create(s_scr);

	lv_label_set_text(h, "ENTER: change   F1: Vehicle diagnosis");
	lv_obj_set_style_text_color(h, lv_color_make(0x60, 0x60, 0x60), LV_PART_MAIN);
	lv_obj_align(h, LV_ALIGN_BOTTOM_MID, 0, -6);
	lv_screen_load(s_scr);
}

void screen_menu_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

void screen_menu_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
	case KEY_F1:
		a2k_screen_set_root(&screen_auto_ops, NULL);
		break;
	case KEY_ENTER:
	case KEY_LEFT:
	case KEY_RIGHT:
	case KEY_UP:
	case KEY_DOWN:
		persist_boot_set(persist_boot_get() == PERSIST_BOOT_LAST ? PERSIST_BOOT_COMBINED
									 : PERSIST_BOOT_LAST);
		lv_label_set_text(s_val, boot_text());
		break;
	default:
		break;
	}
}

void screen_menu_render(void *ctx) { ARG_UNUSED(ctx); }

const a2k_screen_ops_t screen_menu_ops = {
	.on_enter  = screen_menu_enter,
	.on_exit   = screen_menu_exit,
	.on_key    = screen_menu_key,
	.on_render = screen_menu_render,
};
