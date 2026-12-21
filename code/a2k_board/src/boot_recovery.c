/* App -> MCUboot serial recovery: boot-mode flag in retained SRAM, then a warm reset. */
#include <zephyr/kernel.h>
#include <zephyr/retention/bootmode.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include "a2k_board/boot_recovery.h"

int a2k_recovery_enter(void)
{
	int rc = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);

	if (rc) {
		return rc;
	}
	sys_reboot(SYS_REBOOT_WARM);
	return -EIO;
}

static int cmd_dfu(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "rebooting into MCUboot serial recovery (mcumgr over USB CDC)...");
	int rc = a2k_recovery_enter();

	shell_error(sh, "dfu: failed (%d)", rc);
	return rc;
}
SHELL_CMD_REGISTER(dfu, NULL, "reboot into MCUboot USB serial recovery", cmd_dfu);
