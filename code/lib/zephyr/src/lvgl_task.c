#include "a2k/zephyr/lvgl_task.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/printk.h>
#include <string.h>
#include <stdlib.h>
#ifdef CONFIG_SHELL
#include <zephyr/shell/shell.h>
#endif

#ifdef CONFIG_LVGL
#include <lvgl.h>
#endif
#if defined(CONFIG_LV_Z_MEM_POOL_SYS_HEAP) && defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && \
	defined(CONFIG_SHELL)
#include <lvgl_mem.h>
#include <zephyr/shell/shell.h>

/* `lvmem`: LVGL heap use now and peak since boot, against the pool size */
static int cmd_lvmem(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	struct sys_memory_stats st;

	lvgl_heap_stats(&st);
	shell_print(sh, "lvgl heap: used %u, peak %u, free %u, pool %u",
		    (unsigned int)st.allocated_bytes, (unsigned int)st.max_allocated_bytes,
		    (unsigned int)st.free_bytes, CONFIG_LV_Z_MEM_POOL_SIZE);
	return 0;
}
SHELL_CMD_REGISTER(lvmem, NULL, "LVGL heap used/peak/free", cmd_lvmem);
#endif

LOG_MODULE_REGISTER(a2k_lvgl, LOG_LEVEL_INF);

#ifdef CONFIG_LVGL
static uint32_t s_refr_n, s_refr_t0;                  /* display refreshes since `lvperf reset` */

static void refr_finish_cb(lv_event_t *e)
{
	ARG_UNUSED(e);
	s_refr_n++;
}
#endif

void a2k_lvgl_task_init(void)
{
#ifdef CONFIG_LVGL
	/* Zephyr auto-init (LV_Z_AUTO_INIT=y) calls lv_init() and binds the
	 * display device at POST_KERNEL priority — by the time main() calls us,
	 * LVGL is ready. Draw the initial boot screen. */
	lv_display_t *disp = lv_display_get_default();
	if (!disp) {
		LOG_ERR("lvgl: no display — check DTS chosen zephyr,display");
		return;
	}
	lv_tick_set_cb(k_uptime_get_32);   /* LVGL time = wall time, not loop passes */
	lv_display_add_event_cb(disp, refr_finish_cb, LV_EVENT_REFR_START, NULL);
	LOG_INF("lvgl: display ready, %dx%d",
		lv_display_get_horizontal_resolution(disp),
		lv_display_get_vertical_resolution(disp));
#endif
}

#ifdef CONFIG_LVGL
static uint32_t s_run_us, s_run_max_us, s_run_slow;   /* lv_timer_handler cost, for `lvperf` */
#endif

#ifdef CONFIG_LVGL
/* `lvredraw`: runs on the thread that drives LVGL (no LVGL lock exists); the shell only waits */
static volatile uint32_t s_rd_left;            /* iterations still to run, incl. 1 warm-up */
static uint32_t s_rd_min, s_rd_max, s_rd_n;
static uint64_t s_rd_sum;

static void redraw_step(void)
{
	if (!s_rd_left) {
		return;
	}
	uint32_t t0 = k_cycle_get_32();

	lv_obj_invalidate(lv_screen_active());
	lv_refr_now(NULL);
	uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);

	if (s_rd_left <= s_rd_n) {   /* the first pass is a warm-up: it pays no previous flush tail */
		s_rd_min = MIN(s_rd_min, us);
		s_rd_max = MAX(s_rd_max, us);
		s_rd_sum += us;
	}
	s_rd_left--;
}
#endif

static volatile bool s_paused, s_running;

/* While paused, a2k_lvgl_run is a no-op. Pausing waits for a render in progress to end:
 * limit 1.25 x a forced full redraw (awto-2000#235) or the worst run seen; expiry logs. */
#define FULL_REDRAW_LIMIT_MS 115U
int a2k_lvgl_pause(bool on)
{
	s_paused = on;
#ifdef CONFIG_LVGL
	if (!on) {
		return 0;
	}
	uint32_t limit_ms = MAX(s_run_max_us * 5U / 4000U, FULL_REDRAW_LIMIT_MS) + 1U;
	uint32_t t0 = k_uptime_get_32();

	while (s_running) {
		if (k_uptime_get_32() - t0 > limit_ms) {
			LOG_ERR("lvgl pause: render still running after %u ms", limit_ms);
			return -ETIMEDOUT;
		}
		k_msleep(1);
	}
#endif
	return 0;
}

void a2k_lvgl_invalidate_all(void)
{
#ifdef CONFIG_LVGL
	lv_obj_invalidate(lv_screen_active());
#endif
}

void a2k_lvgl_run(void)
{
#ifdef CONFIG_LVGL
	if (s_paused) {
		return;
	}
	uint32_t t0 = k_cycle_get_32();

	s_running = true;
	lv_timer_handler();
	s_running = false;
	s_run_us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);
	s_run_max_us = MAX(s_run_max_us, s_run_us);
	s_run_slow += s_run_us > 20000;
	redraw_step();
#endif
}

#if defined(CONFIG_LVGL) && defined(CONFIG_SHELL)
/* `lvperf [reset]`: last and worst lv_timer_handler time; runs over 20 ms */
static int cmd_lvperf(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t ms = k_uptime_get_32() - s_refr_t0;

	shell_print(sh, "lv_timer_handler: last %u us, max %u us, >20ms %u",
		    s_run_us, s_run_max_us, s_run_slow);
	shell_print(sh, "lv_tick %u ms, uptime %u ms; %u refreshes in %u ms",
		    lv_tick_get(), k_uptime_get_32(), s_refr_n, ms);
	if (argc > 1) {
		s_run_max_us = s_run_slow = 0;
		s_refr_n = 0;
		s_refr_t0 = k_uptime_get_32();
	}
	ARG_UNUSED(argv);
	return 0;
}
/* `lvredraw [n]`: n forced full-screen redraws (default 10, max 100), min/avg/max us each.
 * Wait limit: (n+1) x 140 ms (1.25 x the slowest full redraw seen) + 100 ms supervisor tick. */
static int cmd_lvredraw(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t n = argc > 1 ? strtoul(argv[1], NULL, 0) : 10;

	if (n < 1 || n > 100 || s_rd_left) {
		shell_error(sh, "usage: lvredraw [1..100] (or a run is active)");
		return -EINVAL;
	}
	s_rd_min = UINT32_MAX;
	s_rd_max = 0;
	s_rd_sum = 0;
	s_rd_n = n;
	s_rd_left = n + 1;
	int64_t end = k_uptime_get() + (n + 1) * 140 + 100;

	while (s_rd_left && k_uptime_get() < end) {
		k_msleep(10);
	}
	if (s_rd_left) {
		shell_error(sh, "lvredraw: timed out, %u passes left", (unsigned int)s_rd_left);
		s_rd_left = 0;
		return -ETIMEDOUT;
	}
	shell_print(sh, "lvredraw: %u full redraws: min %u us, avg %u us, max %u us",
		    (unsigned int)n, s_rd_min, (uint32_t)(s_rd_sum / n), s_rd_max);
	return 0;
}
SHELL_CMD_ARG_REGISTER(lvredraw, NULL, "forced full redraw time [n]", cmd_lvredraw, 1, 1);

static void inv_cb(lv_event_t *e)
{
	const lv_area_t *a = lv_event_get_param(e);

	printk("inv %d,%d %dx%d\n", (int)a->x1, (int)a->y1, (int)lv_area_get_width(a),
	       (int)lv_area_get_height(a));
}

/* `lvinv on|off`: print every invalidated area (what the next refresh redraws) */
static int cmd_lvinv(const struct shell *sh, size_t argc, char **argv)
{
	lv_display_t *d = lv_display_get_default();

	ARG_UNUSED(sh); ARG_UNUSED(argc);
	lv_display_remove_event_cb_with_user_data(d, inv_cb, NULL);
	if (strcmp(argv[1], "on") == 0) {
		lv_display_add_event_cb(d, inv_cb, LV_EVENT_INVALIDATE_AREA, NULL);
	}
	return 0;
}
SHELL_CMD_ARG_REGISTER(lvinv, NULL, "print invalidated areas on|off", cmd_lvinv, 2, 0);
SHELL_CMD_ARG_REGISTER(lvperf, NULL, "LVGL handler time [reset]", cmd_lvperf, 1, 1);
#endif
