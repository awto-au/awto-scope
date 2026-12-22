/* Menu: system settings, the stock "Utility" set (awto-2000#280). Saved in the UFM settings record.
 * UP/DOWN select a row, LEFT/RIGHT change it (ENTER steps forward, or opens System info);
 * mode keys and HEAD leave (app_key). Language: English only; Chinese is parked. */
#include "screens/screen_menu.h"
#include "screens/screen_home.h"
#if __has_include("screens/screen_auto.h")
#include "screens/screen_auto.h"
#define HAVE_AUTO 1
#endif
#include "screens/keys.h"
#include "screens/screen_cal.h"
#ifdef CONFIG_AW2_DIAG_MODE
#include "screens/screen_diag.h"
#endif
#ifdef CONFIG_AW2_CAN_MODE
#include "screens/screen_can.h"
#endif
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/backlight.h"
#include "a2k_board/persist.h"
#include "a2k_board/probe_comp.h"
#include "a2k_board/usbd_dev.h"
#include <stdio.h>
#include <zephyr/sys/util.h>
#include <lvgl.h>

enum { R_BACKLIGHT, R_DIM, R_OFF, R_SOUND, R_BOOT, R_USB, R_LANG, R_CAL,
#ifdef CONFIG_AW2_PROBE_COMP
       R_PCOMP,
#endif
#ifdef CONFIG_AW2_DIAG_MODE
       R_DIAG,
#endif
#ifdef CONFIG_AW2_CAN_MODE
       R_CAN,
#endif
       R_INFO, N_ROWS };

#ifdef HAVE_AUTO
#define HINT "UP/DN L/R change  F1 Vehicle diag"   /* the long form is wider than the 320 px screen */
#else
#define HINT "UP/DN select  L/R change"
#endif
#define ROW_Y0  32
#define ROW_H   20
#define VISIBLE  8   /* rows end at y 192: clear of both hint lines; more rows scroll */
#define VAL_W  150

static const char *const s_name[N_ROWS] = {
	"Backlight", "Dim after", "Auto power off", "Key sound", "Boot to", "USB mode", "Language", "Calibrate",
#ifdef CONFIG_AW2_PROBE_COMP
	"Probe comp",
#endif
#ifdef CONFIG_AW2_DIAG_MODE
	"Diag",
#endif
#ifdef CONFIG_AW2_CAN_MODE
	"CAN",
#endif
	"System info",
};
static const char *const s_dim_txt[] = { "Never", "30 s", "60 s", "90 s", "120 s" };
static const char *const s_off_txt[] = { "Never", "5 min", "10 min", "20 min", "30 min" };
static const char *const s_level_txt[BACKLIGHT_LEVEL_MAX + 1] = {
	"", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10",
};

static lv_obj_t *s_scr, *s_sel, *s_val[N_ROWS], *s_nm[N_ROWS], *s_thumb;
static int s_cur, s_top;

static const char *value_text(int row)
{
	const struct persist_sys *s = persist_sys_get();

	switch (row) {
	case R_BACKLIGHT: return s_level_txt[persist_sys_backlight(s)];
	case R_DIM:       return s_dim_txt[MIN(s->dim, 4)];
	case R_OFF:       return s_off_txt[MIN(s->auto_off, 4)];
	case R_SOUND:     return s->key_sound_off ? "Off" : "On";
	case R_BOOT:      return persist_boot_get() == PERSIST_BOOT_LAST ? "Last mode" : "Combined";
	case R_USB:
		return persist_usb_mode_get() != (uint8_t)a2k_usbd_mode() ?
		       (persist_usb_mode_get() ? "Hantek, reboot" : "SCPI, reboot") :
		       (persist_usb_mode_get() ? "Hantek" : "SCPI + shell");
	case R_LANG:      return "English";
#ifdef CONFIG_AW2_PROBE_COMP
	case R_PCOMP:     return probe_comp_active() ? "On" : "Off";
#endif
	default:          return LV_SYMBOL_RIGHT;
	}
}

static void show_values(void)
{
	for (int i = 0; i < N_ROWS; i++) {
		lv_label_set_text_static(s_val[i], value_text(i));
	}
	if (s_cur < s_top) {
		s_top = s_cur;
	} else if (s_cur >= s_top + VISIBLE) {
		s_top = s_cur - VISIBLE + 1;
	}
	for (int i = 0; i < N_ROWS; i++) {
		bool in = i >= s_top && i < s_top + VISIBLE;

		lv_obj_set_hidden(s_nm[i], !in);
		lv_obj_set_hidden(s_val[i], !in);
		lv_obj_set_y(s_nm[i], ROW_Y0 + (i - s_top) * ROW_H);
		lv_obj_set_y(s_val[i], ROW_Y0 + (i - s_top) * ROW_H);
	}
	lv_obj_set_y(s_sel, ROW_Y0 + (s_cur - s_top) * ROW_H - 2);
	if (s_thumb) {
		lv_obj_set_y(s_thumb, ROW_Y0 + s_top * (VISIBLE * ROW_H) / N_ROWS);
	}
}

static lv_obj_t *text(lv_color_t c, const char *t)
{
	lv_obj_t *l = lv_label_create(s_scr);

	lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
	lv_label_set_text_static(l, t);
	return l;
}

void screen_menu_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0x10, 0x10, 0x10), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_border_width(s_scr, 0, LV_PART_MAIN);
	lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

	s_sel = lv_obj_create(s_scr);
	lv_obj_remove_style_all(s_sel);
	lv_obj_set_size(s_sel, LV_HOR_RES - 8, ROW_H - 2);
	lv_obj_set_x(s_sel, 4);
	lv_obj_set_style_bg_color(s_sel, lv_color_make(0x30, 0x30, 0x70), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(s_sel, LV_OPA_COVER, LV_PART_MAIN);

	lv_obj_align(text(lv_color_white(), "Menu"), LV_ALIGN_TOP_LEFT, 8, 6);
	for (int i = 0; i < N_ROWS; i++) {
		s_nm[i] = text(lv_color_make(0xC0, 0xC0, 0xC0), s_name[i]);
		lv_obj_align(s_nm[i], LV_ALIGN_TOP_LEFT, 8, ROW_Y0 + i * ROW_H);
		s_val[i] = text(lv_color_make(0xFF, 0xE0, 0x00), "");
		lv_obj_set_width(s_val[i], VAL_W);
		lv_obj_set_style_text_align(s_val[i], LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
		lv_obj_align(s_val[i], LV_ALIGN_TOP_RIGHT, -8, ROW_Y0 + i * ROW_H);
	}
	s_thumb = NULL;
	if (N_ROWS > VISIBLE) {   /* scroll bar: track and thumb at the right edge */
		lv_obj_t *track = lv_obj_create(s_scr);

		lv_obj_remove_style_all(track);
		lv_obj_set_size(track, 3, VISIBLE * ROW_H);
		lv_obj_set_pos(track, LV_HOR_RES - 3, ROW_Y0);
		lv_obj_set_style_bg_color(track, lv_color_make(0x30, 0x30, 0x30), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(track, LV_OPA_COVER, LV_PART_MAIN);
		s_thumb = lv_obj_create(s_scr);
		lv_obj_remove_style_all(s_thumb);
		lv_obj_set_size(s_thumb, 3, VISIBLE * VISIBLE * ROW_H / N_ROWS);
		lv_obj_set_x(s_thumb, LV_HOR_RES - 3);
		lv_obj_set_style_bg_color(s_thumb, lv_color_make(0xC0, 0xC0, 0xC0), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(s_thumb, LV_OPA_COVER, LV_PART_MAIN);
	}
	lv_obj_align(text(lv_color_make(0x80, 0x80, 0x80), HINT),
		     LV_ALIGN_BOTTOM_MID, 0, -4);
#if defined(CONFIG_AW2_KEY_TEST)
	lv_obj_align(text(lv_color_make(0x80, 0x80, 0x80), "Diag: F2 keys F3 regs F4 relay"),
		     LV_ALIGN_BOTTOM_MID, 0, -22);
#endif
	show_values();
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

static int wrap(int v, int n, int dir) { return (v + n + dir) % n; }

static void change(int row, int dir)
{
	struct persist_sys s = *persist_sys_get();

	switch (row) {
	case R_BACKLIGHT: {
		int v = CLAMP(persist_sys_backlight(&s) + dir, 1, BACKLIGHT_LEVEL_MAX);

		s.backlight = v == BACKLIGHT_LEVEL_MAX ? 0 : v;
		backlight_set_level(v);
		break;
	}
	case R_DIM:   s.dim = wrap(s.dim, 5, dir); break;
	case R_OFF:   s.auto_off = wrap(s.auto_off, 5, dir); break;
	case R_SOUND: s.key_sound_off = !s.key_sound_off; break;
	case R_BOOT:
		persist_boot_set(persist_boot_get() == PERSIST_BOOT_LAST ? PERSIST_BOOT_COMBINED
									 : PERSIST_BOOT_LAST);
		break;
	case R_USB:
		if (IS_ENABLED(CONFIG_AW2_USB_HANTEK)) {
			persist_usb_mode_set(persist_usb_mode_get() ? 0 : 1);
		}
		return;
#ifdef CONFIG_AW2_PROBE_COMP
	case R_PCOMP:
		if (probe_comp_active()) {
			probe_comp_stop();
		} else {
			probe_comp_start();
		}
		return;
#endif
	default:
		return;
	}
	persist_sys_set(&s);
}

void screen_menu_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx);
	switch (key) {
#ifdef HAVE_AUTO
	case KEY_F1:
		a2k_screen_set_root(&screen_auto_ops, NULL);
		return;
#endif
	case KEY_UP:    s_cur = wrap(s_cur, N_ROWS, -1); break;
	case KEY_DOWN:  s_cur = wrap(s_cur, N_ROWS, 1); break;
	case KEY_LEFT:  change(s_cur, -1); break;
	case KEY_RIGHT: change(s_cur, 1); break;
	case KEY_ENTER:
		if (s_cur == R_CAL) {
			screen_cal_open();
			return;
		}
#ifdef CONFIG_AW2_DIAG_MODE
		if (s_cur == R_DIAG) {
			screen_diag_open();
			return;
		}
#endif
#ifdef CONFIG_AW2_CAN_MODE
		if (s_cur == R_CAN) {
			screen_can_open();
			return;
		}
#endif
		if (s_cur == R_INFO) {
			a2k_screen_set_root(&screen_home_ops, NULL);
			return;
		}
		change(s_cur, 1);
		break;
	default:
		return;
	}
	show_values();
}

void screen_menu_render(void *ctx) { ARG_UNUSED(ctx); }

const a2k_screen_ops_t screen_menu_ops = {
	.on_enter  = screen_menu_enter,
	.on_exit   = screen_menu_exit,
	.on_key    = screen_menu_key,
	.on_render = screen_menu_render,
};
