#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/logging/log.h>
#include "a2k_board/supervisor.h"
#include "a2k/ui/screen_mgr.h"
#include "a2k/zephyr/lvgl_task.h"
#include "screens/keys.h"
#include "screens/screen_boot.h"
#include "screens/screen_diagpage.h"
#ifdef CONFIG_AW2_DIAG_MODE
#include "screens/screen_diag.h"
#endif
#ifdef CONFIG_AW2_CAN_MODE
#include "screens/screen_can.h"
#endif
#include "screens/screen_home.h"
#include "screens/screen_auto.h"
#include "screens/screen_splash.h"
#include "screens/screen_waveform.h"
#include "screens/screen_dmm.h"
#include "screens/screen_awg.h"
#include "screens/screen_combined.h"
#include "a2k_board/persist.h"
#include "scope_cfg.h"
#include "screens/screen_menu.h"
#include "screens/screen_cal.h"
#include "cal_run.h"
#include "screens/ui_overlay.h"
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
 * F2 key-test grid, F3 register page; the bench log is System info (F1 stays Vehicle diagnosis). Those pages get every
 * key and return by themselves; bench commands post DIAG_KEY_SHOW for the log. */
static bool app_key(uint8_t key)
{
	switch (key) {   /* bench shell `screen`: pages without a panel key, then the panel keys */
#if defined(CONFIG_AW2_KEY_TEST)
	case UI_SCREEN_HOME:    go(&screen_home_ops); return true;
	case UI_SCREEN_KEYTEST: go(&screen_boot_ops); return true;
	case UI_SCREEN_REGS:    go(&screen_diagpage_ops); return true;
#endif
	case UI_SCREEN_AUTO:    go(&screen_auto_ops); return true;
	default: break;
	}
	switch (key) {   /* map to the panel key, so the screen logic stays in one place */
	case UI_SCREEN_SCOPE: key = KEY_SCOPE; break;
	case UI_SCREEN_DMM:   key = KEY_DMM; break;
	case UI_SCREEN_COMB:  key = KEY_HEAD; break;
	case UI_SCREEN_AWG:   key = KEY_AWG; break;
	case UI_SCREEN_MENU:  key = KEY_MENU; break;
	default: break;
	}
#ifdef CONFIG_AW2_DIAG_MODE
	if (key == UI_DIAG_OPEN) {
		screen_diag_open();
		return true;
	}
#endif
#ifdef CONFIG_AW2_CAN_MODE
	if (key == UI_CAN_OPEN) {
		screen_can_open();
		return true;
	}
#endif
	if (key == UI_CAL_OPEN) {   /* bench shell `ui cal`: same entry as Menu > Calibrate */
		screen_cal_open();
		return true;
	}
	if (a2k_screen_top() == &screen_cal_ops && cal_run_active()) {
		return false;   /* a running cal keeps the screen: the cal screen takes every key (F4 aborts) */
	}
#if defined(CONFIG_AW2_KEY_TEST)
	const a2k_screen_ops_t *top = a2k_screen_top();

	if (key == DIAG_KEY_SHOW) {
		go(&screen_home_ops);
		return true;
	}
	if (top == &screen_boot_ops) {
		return false;
	}
	if (top == &screen_menu_ops || top == &screen_home_ops) {
		switch (key) {
		case KEY_F2: go(&screen_boot_ops); return true;
		case KEY_F3: go(&screen_diagpage_ops); return true;
		default: break;
		}
	}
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

#if defined(CONFIG_SHELL)
/* `screen <scope|dmm|combined|awg|menu>`: bench path to the panel's mode keys, no keypad scan. */
static int cmd_screen(const struct shell *sh, size_t argc, char **argv)
{
	static const struct { const char *n; uint8_t key; } t[] = {
		{ "scope", UI_SCREEN_SCOPE }, { "dmm", UI_SCREEN_DMM }, { "combined", UI_SCREEN_COMB },
		{ "awg", UI_SCREEN_AWG }, { "menu", UI_SCREEN_MENU }, { "auto", UI_SCREEN_AUTO },
#if defined(CONFIG_AW2_KEY_TEST)
		{ "home", UI_SCREEN_HOME }, { "keytest", UI_SCREEN_KEYTEST }, { "regs", UI_SCREEN_REGS },
#endif
	};

	for (size_t i = 0; argc > 1 && i < ARRAY_SIZE(t); i++) {
		if (strcmp(argv[1], t[i].n) == 0) {
			return supervisor_post(MSG_KEYPAD, t[i].key);
		}
	}
	shell_error(sh, "screen scope|dmm|combined|awg|menu|auto|home|keytest|regs");
	return -EINVAL;
}
SHELL_CMD_ARG_REGISTER(screen, NULL, "screen <scope|dmm|combined|awg|menu|auto|home|keytest|regs>: switch screen", cmd_screen, 2, 0);
#endif

int main(void)
{
	LOG_INF("aw2 — booting (Hantek 2D82)");
	supervisor_init();
	scope_persist_restore();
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
