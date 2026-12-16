#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "a2k_board/supervisor.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k/zephyr/lvgl_task.h"
#include "screens/keys.h"
#include "screens/screen_boot.h"
#include "screens/screen_diagpage.h"
#include "screens/screen_home.h"
#include "screens/screen_splash.h"
#include "screens/screen_waveform.h"
#include "screens/screen_dmm.h"
#include "screens/screen_awg.h"
#include "screens/screen_combined.h"
#include "a2k_board/persist.h"
#include "screens/screen_menu.h"
#include "screens/ui_overlay.h"
#if defined(CONFIG_AW2_KEY_TEST) && defined(CONFIG_AW2_STOCK_FPGA)
#include "screens/screen_relaytest.h"
#endif
#include "a2k_board/diag_log.h"
#include "remote/scpi_port.h"
#if defined(CONFIG_AW2_CONSOLE_USB)
#include "a2k_board/console_usb.h"
#endif
#include "a2k_board/unit_id.h"

LOG_MODULE_REGISTER(aw2_main, LOG_LEVEL_INF);

static void go(const a2k_screen_ops_t *ops)
{
	if (a2k_screen_top() != ops) {
		a2k_screen_set_root(ops, NULL);
	}
}

/* App-wide keys, before the top screen sees them. Only one screen's objects live at a time.
 * Mode keys (Head/Scope/DMM/AWG/Menu) always work. CONFIG_AW2_KEY_TEST adds, on the Menu screen:
 * F2 key-test grid, F3 register page, F4 relay test; the bench log is System info (F1 stays Vehicle diagnosis). Those pages get every
 * key and return by themselves; bench commands post DIAG_KEY_SHOW for the log. */
static bool app_key(uint8_t key)
{
#if defined(CONFIG_AW2_KEY_TEST)
	const a2k_screen_ops_t *top = a2k_screen_top();

	if (key == DIAG_KEY_SHOW) {
		go(&screen_home_ops);
		return true;
	}
	if (top == &screen_boot_ops
#if defined(CONFIG_AW2_STOCK_FPGA)
	    || top == &screen_relaytest_ops
#endif
	    ) {
		return false;
	}
	if (top == &screen_menu_ops || top == &screen_home_ops) {
		switch (key) {
		case KEY_F2: go(&screen_boot_ops); return true;
		case KEY_F3: go(&screen_diagpage_ops); return true;
		case KEY_F4: go(&screen_relaytest_ops); return true;
		default: break;
		}
	}
#if defined(CONFIG_AW2_STOCK_FPGA)
	if (key == DIAG_KEY_RELAYTEST) {
		go(&screen_relaytest_ops);
		return true;
	}
#endif
#endif
	switch (key) {
	case KEY_DMM:   go(&screen_dmm_ops); persist_last_mode_set(PERSIST_MODE_DMM); return true;
	case KEY_HEAD:  go(&screen_combined_ops); persist_last_mode_set(PERSIST_MODE_COMBINED); return true;
	case KEY_SCOPE: go(&screen_waveform_ops); persist_last_mode_set(PERSIST_MODE_SCOPE); return true;
	case KEY_AWG:   /* no AWG board: key inert (-1 = unknown, allowed) */
		if (unit_id_awg_present() == 0) {
			return false;
		}
		go(&screen_awg_ops);
		persist_last_mode_set(PERSIST_MODE_AWG);
		return true;
	case KEY_MENU:  go(&screen_menu_ops); return true;
	default:        return false;
	}
}

int main(void)
{
	LOG_INF("aw2 — booting (Hantek 2D82)");
	supervisor_init();
	unit_id_init();
	scpi_usb_init();
#if defined(CONFIG_AW2_CONSOLE_USB)
	console_usb_init();
#endif
	a2k_lvgl_task_init();
	a2k_screen_mgr_init();
	ui_overlay_init();
	a2k_screen_set_key_filter(app_key);
	a2k_screen_push(&screen_splash_ops, NULL);
	LOG_INF("init complete — entering supervisor");
	supervisor_run();
	return 0;
}
