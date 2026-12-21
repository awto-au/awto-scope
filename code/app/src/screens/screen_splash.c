/* Boot splash: awto logo, then a backlight fade into the boot screen (setting, awto-2000#255). */
#include "screens/screen_splash.h"
#include "screens/screen_home.h"
#include "screens/screen_combined.h"
#include "screens/screen_waveform.h"
#include "screens/screen_dmm.h"
#include "screens/screen_awg.h"
#include "screens/ui_overlay.h"
#include "a2k_board/persist.h"
#include "a2k_board/unit_id.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/backlight.h"
#include <zephyr/kernel.h>
#include <lvgl.h>

extern const lv_image_dsc_t awto_wordmark;   /* "awto-2000", Poppins SemiBold, A8 mask */

/* Mark geometry from awto_logo_primary.svg (1024 canvas), scaled by K_NUM/K_DEN, cropped to its ink bbox */
#define K_NUM 23
#define K_DEN 100
#define PX(v) (((v) * K_NUM + K_DEN / 2) / K_DEN)
#define MARK_W PX(750)    /* box outer 134..884 */
#define MARK_H PX(732)    /* circle top 128 .. box bottom 860 */
#define GAP    12

static lv_obj_t *mark_part(lv_obj_t *parent, int x, int y, int w, int h, int border, bool round, lv_color_t red)
{
	lv_obj_t *o = lv_obj_create(parent);

	lv_obj_remove_style_all(o);
	lv_obj_set_pos(o, PX(x), PX(y));
	lv_obj_set_size(o, PX(w), PX(h));
	lv_obj_set_style_border_width(o, border, 0);
	lv_obj_set_style_border_color(o, lv_color_white(), 0);
	lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
	lv_obj_set_style_bg_color(o, red, 0);
	lv_obj_set_style_bg_opa(o, round ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	lv_obj_set_style_radius(o, round ? LV_RADIUS_CIRCLE : 0, 0);
	return o;
}

#define HOLD_MS    1200   /* logo on screen; a look, not a wait for hardware */
#define FADE_MS     400
#define FADE_STEP    20   /* backlight step period: 50 Hz looks smooth */
#define BL_ON_PCT   backlight_level_pct()   /* user level from the Menu */

static lv_obj_t *s_scr;

/* Combined screen, or the last mode used (menu setting). */
static const a2k_screen_ops_t *boot_screen(void)
{
	if (persist_boot_get() == PERSIST_BOOT_LAST) {
		switch (persist_last_mode_get()) {
		case PERSIST_MODE_SCOPE: return &screen_waveform_ops;
		case PERSIST_MODE_DMM:   return &screen_dmm_ops;
		case PERSIST_MODE_AWG:
			if (unit_id_awg_present() != 0) {
				return &screen_awg_ops;
			}
			break;
		default:
			break;
		}
	}
	return &screen_combined_ops;
}

/* Renode builds have no backlight PWM: the fade is a no-op there. */
static void bl(int pct)
{
#if defined(CONFIG_AW2_BACKLIGHT)
	backlight_set_percent(pct);
#else
	ARG_UNUSED(pct);
#endif
}
static int64_t s_t0;
static int s_pct;
static bool s_fading;   /* render handed over to the fade-in; exit must not restore */
static void fade_in_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(s_fade_in, fade_in_fn);

/* Runs after the switch to home: ramp the backlight back up. */
static void fade_in_fn(struct k_work *w)
{
	s_pct = MIN(BL_ON_PCT, s_pct + BL_ON_PCT * FADE_STEP / FADE_MS);
	bl(s_pct);
	if (s_pct < BL_ON_PCT) {
		k_work_schedule(&s_fade_in, K_MSEC(FADE_STEP));
	}
}

static void splash_enter(void *ctx)
{
	ARG_UNUSED(ctx);
	s_scr = lv_obj_create(NULL);
	lv_obj_set_style_bg_color(s_scr, lv_color_make(0xDC, 0x03, 0x08), LV_PART_MAIN);   /* brand red */
	lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);

	lv_color_t red = lv_color_make(0xDC, 0x03, 0x08);
	int top = (240 - (MARK_H + GAP + awto_wordmark.header.h)) / 2;

	lv_obj_t *mark = lv_obj_create(s_scr);

	lv_obj_remove_style_all(mark);
	lv_obj_set_size(mark, MARK_W, MARK_H);
	lv_obj_align(mark, LV_ALIGN_TOP_MID, 0, top);
	mark_part(mark, 0, 120, 750, 612, PX(24), false, red);       /* box: 726x588 + stroke 24, y 248 */
	mark_part(mark, 244, 0, 264, 264, PX(22), true, red);        /* ring: r 121 + stroke 22, centre (510,260) */

	lv_obj_t *img = lv_image_create(s_scr);

	lv_image_set_src(img, &awto_wordmark);
	lv_obj_set_style_image_recolor(img, lv_color_white(), 0);   /* A8 mask: white over the red screen */
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_align(img, LV_ALIGN_TOP_MID, 0, top + MARK_H + GAP);
	lv_screen_load(s_scr);
	ui_overlay_gauge_show(false);   /* top layer draws over every screen; not on the splash */
	s_t0 = k_uptime_get();
	s_pct = BL_ON_PCT;
	s_fading = false;
}

static void splash_exit(void *ctx)
{
	ARG_UNUSED(ctx);
	if (!s_fading) {   /* left early (key or mode key): undo any partial fade */
		bl(BL_ON_PCT);
	}
	ui_overlay_gauge_show(true);
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

/* Any key skips the splash. */
static void splash_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx); ARG_UNUSED(key);
	a2k_screen_set_root(boot_screen(), NULL);
}

static void splash_render(void *ctx)
{
	ARG_UNUSED(ctx);
	int64_t t = k_uptime_get() - s_t0;

	if (t < HOLD_MS) {
		return;
	}
	int pct = BL_ON_PCT - (int)(BL_ON_PCT * (t - HOLD_MS) / FADE_MS);

	if (pct > 0) {
		bl(pct);
		return;
	}
	bl(0);
	s_pct = 0;
	s_fading = true;
	a2k_screen_set_root(boot_screen(), NULL);   /* deletes this screen */
	k_work_schedule(&s_fade_in, K_MSEC(FADE_STEP));
}

const a2k_screen_ops_t screen_splash_ops = {
	.on_enter  = splash_enter,
	.on_exit   = splash_exit,
	.on_key    = splash_key,
	.on_render = splash_render,
};
