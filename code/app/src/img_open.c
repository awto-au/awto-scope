/* Host stream that IS the open of the Diag / CAN mode (awto-2000#391). SCPI :FPGA:IMAGe:* and shell `fpga img` land here. */
#include "img_open.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/fpga_can.h"
#include "a2k_board/fpga_diag.h"
#include "a2k_board/fpga_image.h"
#include "a2k_board/supervisor.h"
#include "screens/keys.h"
#include "screens/screen_diag.h"
#include "can_mode.h"

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)

/* UI thread: acquisition stop + SSPI prep before the stream opens. */
#define BEGIN_WAIT_MS CONFIG_AW2_FPGA_IMG_BEGIN_MS
/* After the load: front-end resend, CAN setup / Diag ident. */
#define OPEN_WAIT_MS  CONFIG_AW2_FPGA_IMG_OPEN_MS

static uint8_t s_kind;

int img_open_begin(uint8_t kind, uint32_t len, uint32_t crc)
{
	int rc = fpga_img_begin(kind, len, crc);

	if (rc) {
		return rc;
	}
	s_kind = kind;
	/* a screen left on top by an earlier failed open would ignore the open key */
	supervisor_post(MSG_KEYPAD, kind == FPGA_IMG_CAN ? UI_CAN_CLOSE : UI_DIAG_CLOSE);
	supervisor_post(MSG_KEYPAD, kind == FPGA_IMG_CAN ? UI_CAN_OPEN : UI_DIAG_OPEN);
	return fpga_img_wait_stream(BEGIN_WAIT_MS);
}

int img_open_put(const uint8_t *d, size_t n)
{
	return fpga_img_put(d, n);
}

static bool opened(void)
{
	return s_kind == FPGA_IMG_CAN ? IS_ENABLED(CONFIG_AW2_CAN_MODE) && can_is_open() :
					IS_ENABLED(CONFIG_AW2_DIAG_MODE) && screen_diag_loaded();
}

static bool active(void)
{
	return s_kind == FPGA_IMG_CAN ? fpga_can_active() : fpga_diag_active();
}

int img_open_end(void)
{
	int rc = fpga_img_end();

	for (int64_t t0 = k_uptime_get(); !rc && !opened(); k_msleep(10)) {
		if (!active() || k_uptime_get() - t0 > OPEN_WAIT_MS) {
			rc = active() ? -ETIMEDOUT : -EIO;
		}
	}
	return rc;
}

static int cmd_begin(const struct shell *sh, size_t argc, char **argv)
{
	const int kind = !strcmp(argv[1], "diag") ? FPGA_IMG_DIAG : !strcmp(argv[1], "can") ? FPGA_IMG_CAN : 0;
	int rc = kind ? img_open_begin(kind, strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 16)) : -EINVAL;

	shell_print(sh, "img begin rc %d", rc);
	return rc;
}

/* put <hex bytes>: up to 100 bytes per line (shell line limit) */
static int cmd_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t b[100];
	const size_t hl = strlen(argv[1]);
	int rc = hl % 2 || hl / 2 > sizeof(b) ? -EINVAL : 0;

	for (size_t i = 0; !rc && i < hl / 2; i++) {
		char t[3] = { argv[1][2 * i], argv[1][2 * i + 1], 0 };
		char *e;

		b[i] = strtoul(t, &e, 16);
		rc = *e ? -EINVAL : 0;
	}
	rc = rc ?: img_open_put(b, hl / 2);
	shell_print(sh, "img put rc %d", rc);
	return rc;
}

static int cmd_end(const struct shell *sh, size_t argc, char **argv)
{
	int rc = img_open_end();

	shell_print(sh, "img end rc %d", rc);
	return rc;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t len, crc;

	for (unsigned int k = FPGA_IMG_DIAG; k <= FPGA_IMG_CAN; k++) {
		if (fpga_img_info(k, &len, &crc)) {
			shell_print(sh, "img %s: open, %u B crc32 %08x", k == FPGA_IMG_CAN ? "can" : "diag", len, crc);
			return 0;
		}
	}
	shell_print(sh, "img: no streamed mode open");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_img,
	SHELL_CMD_ARG(begin, NULL, "begin <diag|can> <len> <crc32 hex>: start streaming an image (this opens the mode)", cmd_begin, 4, 0),
	SHELL_CMD_ARG(put, NULL, "put <hex>: stream bytes (max 100)", cmd_put, 2, 0),
	SHELL_CMD(end, NULL, "end: check length + CRC32, finish the open", cmd_end),
	SHELL_CMD(info, NULL, "info: the streamed image of the open mode", cmd_info),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), img, &sub_fpga_img, "host image stream for Diag / CAN: begin | put | end | info", NULL, 1, 0);
#endif
