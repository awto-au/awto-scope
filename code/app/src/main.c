#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "a2k_board/supervisor.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k/zephyr/lvgl_task.h"
#include "screens/keys.h"
#include "screens/screen_boot.h"
#include "screens/screen_home.h"
#include "screens/screen_splash.h"
#include "screens/screen_waveform.h"
#include "screens/screen_dmm.h"
#include "screens/screen_awg.h"
#include "screens/screen_menu.h"
#include "a2k_board/diag_log.h"
#include "remote/scpi_port.h"

LOG_MODULE_REGISTER(aw2_main, LOG_LEVEL_INF);

static void go(const a2k_screen_ops_t *ops)
{
	if (a2k_screen_top() != ops) {
		a2k_screen_set_root(ops, NULL);
	}
}

/* App-wide keys, before the top screen sees them. Only one screen's objects live at a time.
 * Standard: Head = home, Scope/DMM/AWG/Menu = modes. Diag: home <-> F1 key-test grid; the
 * grid gets every key (it is testing them) and returns home by itself; bench commands post
 * DIAG_KEY_SHOW to bring home (with its log) up on the UI thread. */
static bool app_key(uint8_t key)
{
#if defined(CONFIG_AW2_KEY_TEST)
	if (key == DIAG_KEY_SHOW) {
		go(&screen_home_ops);
		return true;
	}
	if (a2k_screen_top() == &screen_home_ops && key == KEY_F1) {
		go(&screen_boot_ops);
		return true;
	}
	return false;
#else
	switch (key) {
	case KEY_HEAD:  go(&screen_home_ops); return true;
	case KEY_SCOPE: go(&screen_waveform_ops); return true;
	case KEY_DMM:   go(&screen_dmm_ops); return true;
	case KEY_AWG:   go(&screen_awg_ops); return true;
	case KEY_MENU:  go(&screen_menu_ops); return true;
	default:        return false;
	}
#endif
}

int main(void)
{
	LOG_INF("aw2 — booting (Hantek 2D82)");
	supervisor_init();
	scpi_usb_init();
	a2k_lvgl_task_init();
	a2k_screen_mgr_init();
	a2k_screen_set_key_filter(app_key);
	a2k_screen_push(&screen_splash_ops, NULL);
	LOG_INF("init complete — entering supervisor");
	supervisor_run();
	return 0;
}
