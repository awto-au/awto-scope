#include "a2k/zephyr/lvgl_task.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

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

void a2k_lvgl_run(void)
{
#ifdef CONFIG_LVGL
	lv_timer_handler();
#endif
}
