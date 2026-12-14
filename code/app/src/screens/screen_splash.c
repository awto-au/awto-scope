/* Boot splash: awto logo, then a backlight fade into the home (summary) screen. */
#include "screens/screen_splash.h"
#include "screens/screen_home.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k_board/backlight.h"
#include <zephyr/kernel.h>
#include <lvgl.h>

extern const lv_image_dsc_t awto_logo;

#define HOLD_MS    1200   /* logo on screen; a look, not a wait for hardware */
#define FADE_MS     400
#define FADE_STEP    20   /* backlight step period: 50 Hz looks smooth */
#define BL_ON_PCT   100   /* backlight_init default */

static lv_obj_t *s_scr;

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
	lv_obj_set_style_bg_color(s_scr, lv_color_white(), LV_PART_MAIN);

	lv_obj_t *img = lv_image_create(s_scr);

	lv_image_set_src(img, &awto_logo);
	lv_obj_align(img, LV_ALIGN_CENTER, 0, -10);

	lv_obj_t *l = lv_label_create(s_scr);

	lv_label_set_text_static(l, "aw2 scope firmware");
	lv_obj_set_style_text_color(l, lv_color_make(0x60, 0x60, 0x60), LV_PART_MAIN);
	lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -10);
	lv_screen_load(s_scr);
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
	if (s_scr) {
		lv_obj_delete(s_scr);
		s_scr = NULL;
	}
}

/* Any key skips the splash. */
static void splash_key(void *ctx, uint8_t key)
{
	ARG_UNUSED(ctx); ARG_UNUSED(key);
	a2k_screen_set_root(&screen_home_ops, NULL);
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
	a2k_screen_set_root(&screen_home_ops, NULL);   /* deletes this screen */
	k_work_schedule(&s_fade_in, K_MSEC(FADE_STEP));
}

const a2k_screen_ops_t screen_splash_ops = {
	.on_enter  = splash_enter,
	.on_exit   = splash_exit,
	.on_key    = splash_key,
	.on_render = splash_render,
};
