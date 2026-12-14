#include "a2k/zephyr/lvgl_task.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/printk.h>
#include <string.h>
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
	LOG_INF("lvgl: display ready, %dx%d",
		lv_display_get_horizontal_resolution(disp),
		lv_display_get_vertical_resolution(disp));
#endif
}

void a2k_lvgl_tick(uint32_t ms)
{
#ifdef CONFIG_LVGL
	lv_tick_inc(ms);
#else
	ARG_UNUSED(ms);
#endif
}

#ifdef CONFIG_LVGL
static uint32_t s_run_us, s_run_max_us, s_run_slow;   /* lv_timer_handler cost, for `lvperf` */
#endif

void a2k_lvgl_run(void)
{
#ifdef CONFIG_LVGL
	uint32_t t0 = k_cycle_get_32();

	lv_timer_handler();
	s_run_us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);
	s_run_max_us = MAX(s_run_max_us, s_run_us);
	s_run_slow += s_run_us > 20000;
#endif
}

#if defined(CONFIG_LVGL) && defined(CONFIG_SHELL)
/* `lvperf [reset]`: last and worst lv_timer_handler time; runs over 20 ms */
static int cmd_lvperf(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "lv_timer_handler: last %u us, max %u us, >20ms %u",
		    s_run_us, s_run_max_us, s_run_slow);
	if (argc > 1) {
		s_run_max_us = s_run_slow = 0;
	}
	ARG_UNUSED(argv);
	return 0;
}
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
