/* `fpga spi hz|soak`: runtime SPI1 SCK and a byte/bit integrity soak of the three SPI1 paths.
 * Rate decision and bench method: awto-2000#283. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA) && defined(CONFIG_SHELL)

#include <errno.h>
#include <string.h>
#include <zephyr/shell/shell.h>
#include <a2k_board/spi1.h>
#include "a2k/util/hexarg.h"
#include "a2k/zephyr/lvgl_task.h"

static int cmd_hz(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t hz;

	if (argc > 1 && (!a2k_parse_num(argv[1], 0xFFFFFFFFu, &hz) || aw2_spi1_hz_set(hz))) {
		shell_error(sh, "fpga spi hz: <hz> not below pclk/256 (%u Hz)", aw2_spi1_pclk() >> 8);
		return -EINVAL;
	}
	hz = aw2_spi1_hz_get();
	uint32_t act = aw2_spi1_hz_actual(hz);

	shell_print(sh, "spi1 sck: requested %u Hz, actual %u Hz (pclk %u / %u)", hz, act,
		    aw2_spi1_pclk(), act ? aw2_spi1_pclk() / act : 0);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_spi,
	SHELL_CMD_ARG(hz, NULL, "hz [hz]: show or set the runtime FPGA link SCK (all SPI1 users)", cmd_hz, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), spi, &sub_fpga_spi, "spi hz [hz]", NULL, 1, 0);

#endif
