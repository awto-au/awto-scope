#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "a2k_board/supervisor.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k/zephyr/lvgl_task.h"
#include "screens/keys.h"
#include "screens/screen_boot.h"
#include "screens/screen_diag.h"
#include "a2k_board/diag_log.h"
#include "screens/screen_waveform.h"
#include "screens/screen_dmm.h"
#include "screens/screen_awg.h"
#include "screens/screen_menu.h"
#include "remote/scpi_port.h"

LOG_MODULE_REGISTER(aw2_main, LOG_LEVEL_INF);

#if defined(CONFIG_AW2_STOCK_FPGA)
/* Bench commands post DIAG_KEY_SHOW to bring up the diag screen on the UI thread. */
static bool diag_key(uint8_t key)
{
	if (key != DIAG_KEY_SHOW) {
		return false;
	}
	if (a2k_screen_top() != &screen_diag_ops) {
		a2k_screen_set_root(&screen_diag_ops, NULL);
	}
	return true;
}
#endif

#if !defined(CONFIG_AW2_KEY_TEST)
/* Mode keys switch the root screen from anywhere; only one screen's objects live at a time. */
static bool mode_key(uint8_t key)
{
	const a2k_screen_ops_t *ops;

	switch (key) {
	case KEY_SCOPE: ops = &screen_waveform_ops; break;
	case KEY_DMM:   ops = &screen_dmm_ops; break;
	case KEY_AWG:   ops = &screen_awg_ops; break;
	case KEY_MENU:  ops = &screen_menu_ops; break;
	default:        return false;
	}
	if (a2k_screen_top() != ops) {
		a2k_screen_set_root(ops, NULL);
	}
	return true;
}
#endif

int main(void)
{
	LOG_INF("aw2 — booting (Hantek 2D82)");
	supervisor_init();
	scpi_usb_init();
	a2k_lvgl_task_init();
	a2k_screen_mgr_init();
#if defined(CONFIG_AW2_KEY_TEST)
	a2k_screen_push(&screen_boot_ops, NULL);   /* diag load: key-test grid */
#if defined(CONFIG_AW2_STOCK_FPGA)
	a2k_screen_set_key_filter(diag_key);
#endif
#else
	a2k_screen_set_key_filter(mode_key);
	a2k_screen_push(&screen_waveform_ops, NULL);
#endif
	LOG_INF("init complete — entering supervisor");
	supervisor_run();
	return 0;
}
