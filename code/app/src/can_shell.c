/* `can` shell, bench builds only (CONFIG_AW2_CAN_TEST, awto-2000#391): status, frames, AWG test source. The product interface is SCPI CAN:... */
#include <zephyr/kernel.h>

#ifdef CONFIG_AW2_CAN_TEST
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/supervisor.h"
#include "can_mode.h"
#include "screens/keys.h"

static const char *const s_in[] = { "diff", "ch1", "ch2" };
static const char *const s_rate[] = { "1M", "500k", "250k", "125k", "auto" };

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	struct can_stats s;

	can_stats(&s);
	shell_print(sh, "can: open %d input %s rate %s%s frames %u ok %u err %u fpga_drop %u ring_lost %u", s.open,
		    s_in[can_input()], s_rate[s.rate], s.locked ? " locked" : "", s.frames, s.ok, s.err, s.fpga_drop, s.ring_lost);
	return 0;
}

static int cmd_dump(const struct shell *sh, size_t argc, char **argv)
{
	struct a2k_can_frame f;
	char b[96];
	unsigned int n = argc > 1 ? strtoul(argv[1], NULL, 0) : 64;

	while (n-- && can_frame_next(&f)) {
		can_frame_line(b, sizeof(b), &f);
		shell_print(sh, "%s", b);
	}
	return 0;
}

/* can play <rate 0..3> <rec_mv> <dom_mv> <nbits> <hex of the on-wire bits, first bit = MSB of the first byte> */
static int cmd_play(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t bits[128];
	const unsigned int nb = strtoul(argv[4], NULL, 0), hl = strlen(argv[5]);

	if (nb > sizeof(bits) || hl < (nb + 3) / 4) {
		shell_error(sh, "bits");
		return -EINVAL;
	}
	for (unsigned int i = 0; i < nb; i++) {
		const char c = argv[5][i / 4];
		const unsigned int v = c <= '9' ? c - '0' : (c | 32) - 'a' + 10;

		bits[i] = v >> (3 - i % 4) & 1;
	}
	int rc = can_test_play(bits, nb, strtoul(argv[1], NULL, 0), strtol(argv[2], NULL, 0), strtol(argv[3], NULL, 0));

	shell_print(sh, "play rc %d", rc);
	return rc;
}

static int cmd_page(const struct shell *sh, size_t argc, char **argv)
{
	return supervisor_post(MSG_KEYPAD, UI_CAN_PAGE);
}

static int cmd_open(const struct shell *sh, size_t argc, char **argv)
{
	int rc = can_open();

	shell_print(sh, "open rc %d", rc);
	return rc;
}

static int cmd_close(const struct shell *sh, size_t argc, char **argv)
{
	can_close();
	return 0;
}

static int cmd_thr(const struct shell *sh, size_t argc, char **argv)
{
	return can_test_thr(strtol(argv[1], NULL, 0), strtol(argv[2], NULL, 0));
}

static int cmd_stop(const struct shell *sh, size_t argc, char **argv)
{
	return can_test_stop();
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_can,
	SHELL_CMD(status, NULL, "counters", cmd_status),
	SHELL_CMD_ARG(dump, NULL, "[n] print new frames, candump style", cmd_dump, 1, 1),
	SHELL_CMD_ARG(play, NULL, "<rate> <rec_mv> <dom_mv> <nbits> <hex>: AWG test source", cmd_play, 6, 0),
	SHELL_CMD(open, NULL, "open the decoder (driver only)", cmd_open),
	SHELL_CMD(close, NULL, "close the decoder", cmd_close),
	SHELL_CMD_ARG(thr, NULL, "<hi_mv> <lo_mv>: decoder thresholds", cmd_thr, 3, 0),
	SHELL_CMD(stop, NULL, "stop the test source", cmd_stop),
	SHELL_CMD(page, NULL, "frames / health page", cmd_page),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(can, &sub_can, "CAN decoder mode", NULL);

#endif
