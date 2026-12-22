#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM) && defined(CONFIG_SHELL)

#include <errno.h>
#include <stdlib.h>
#include <zephyr/shell/shell.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/dmm.h"
#include "dmm_priv.h"

static int cmd_dmm(const struct shell *sh, size_t argc, char **argv)
{
	static const char * const flag_names[] = {
		"AC", "DC", "AUTO", "DIODE", "BEEP", "HOLD", "REL", "BAT",
	};
	struct dmm_reading r;
	struct dmm_stats st;
	uint8_t nib[DMM_FRAME_LEN];
	uint32_t seq;
	char text[24];

	dmm_stats_get(&st);
	shell_print(sh, "frames ok %u, resyncs %u", st.frames_ok, st.frames_bad_seq);
	int rc = dmm_reading_get(&r, &seq);

	if (rc == -EAGAIN) {
		shell_print(sh, "no frame received yet");
		return 0;
	}
	dmm_reading_format(&r, text, sizeof(text));
	shell_fprintf(sh, SHELL_NORMAL, "frame %u: %s  (count %d e%d)", seq, text, r.count, r.exp10);
	for (int i = 0; i < ARRAY_SIZE(flag_names); i++) {
		if (r.flags & BIT(i)) {
			shell_fprintf(sh, SHELL_NORMAL, " %s", flag_names[i]);
		}
	}
	shell_print(sh, "");
	dmm_frame_get(nib);
	shell_hexdump(sh, nib, sizeof(nib));
	return 0;
}

#ifdef DMM_HAS_FRONT
/* dmm sr [<1|2> <byte>]: show or write a 74HC595 function/range register */
static int cmd_sr(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 3) {
		uint32_t sr, v;

		if (!a2k_parse_num(argv[1], 2, &sr) || sr < 1 || !a2k_parse_hex(argv[2], 0xFF, &v)) {
			shell_error(sh, "dmm sr: <1|2 dec> <byte hex 0..ff>");
			return -EINVAL;
		}
		dmm_sr_write(sr - 1, v);
	}
	shell_print(sh, "SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

static int cmd_dcv(const struct shell *sh, size_t argc, char **argv)
{
	dmm_dc_volts();
	shell_print(sh, "DC volts: SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

/* dmm func [n]: list functions, or select one (same path as the DMM screen, guard included) */
static int cmd_func(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2) {
		int rc = dmm_func_set((enum dmm_func)strtoul(argv[1], NULL, 10));

		if (rc) {
			shell_error(sh, "dmm func %s: %d", argv[1], rc);
			return rc;
		}
	}
	for (int f = 0; f < DMM_FN_COUNT; f++) {
		shell_print(sh, "%c %d %s", f == dmm_func_get() ? '*' : ' ', f, dmm_func_name(f));
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_dmm,
	SHELL_CMD_ARG(sr, NULL, "sr [<1|2 dec> <byte hex>]: show/write 74HC595 register", cmd_sr, 1, 2),
	SHELL_CMD(dcv, NULL, "select DC volts (stock fw_dmm_range_set)", cmd_dcv),
	SHELL_CMD_ARG(func, NULL, "func [n dec]: list or select a DMM function", cmd_func, 1, 1),
	SHELL_SUBCMD_SET_END);
#define DMM_SUB &sub_dmm
#else
#define DMM_SUB NULL
#endif
SHELL_CMD_REGISTER(dmm, DMM_SUB, "Latest CS7721 DMM reading, flags, counters, raw frame", cmd_dmm);


#endif /* CONFIG_AW2_DMM && CONFIG_SHELL */
