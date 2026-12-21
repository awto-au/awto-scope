#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_PROBE_COMP)

#include <errno.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/awg.h"
#include "a2k_board/probe_comp.h"

LOG_MODULE_REGISTER(a2k_probe_comp, LOG_LEVEL_INF);

/* Stock factory AWG defaults, fw_awg_param_struct_init @ 0x0801ae6c (awto-2000#385). */
#define PC_FREQ_HZ  1000
#define PC_PEAK_MV  2000
#define PC_DUTY_PCT 50

static a2k_drv_t s_status = { .name = "probe_comp" };

int probe_comp_init(void)
{
	s_status.enabled = true;
	s_status.ok = awg_status()->ok;
	s_status.err = 0;
	return 0;
}

const a2k_drv_t *probe_comp_status(void) { return &s_status; }

bool probe_comp_active(void)
{
	const struct awg_cfg *c = awg_cfg();

	return c->on && c->type == A2K_AWG_SQUARE && c->freq_hz == PC_FREQ_HZ && c->peak_mv == PC_PEAK_MV &&
	       c->off_mv == 0 && c->sq_duty == PC_DUTY_PCT;
}

static int result(int rc)
{
	s_status.err = rc;
	s_status.ok = rc == 0;
	if (rc) {
		LOG_ERR("probe_comp: rc=%d", rc);
	}
	return rc;
}

int probe_comp_start(void)
{
	int rc = awg_set_offset_mv(0);   /* offset first: peak + |offset| stays within the limit */

	rc = rc ?: awg_set_peak_mv(PC_PEAK_MV);
	rc = rc ?: awg_set_type(A2K_AWG_SQUARE);
	rc = rc ?: awg_set_freq(PC_FREQ_HZ);
	rc = rc ?: awg_set_square_duty(PC_DUTY_PCT);
	rc = rc ?: awg_enable(true);
	return result(rc);
}

int probe_comp_stop(void) { return result(awg_enable(false)); }

#if defined(CONFIG_SHELL)
static int cmd_pcomp(const struct shell *sh, size_t argc, char **argv)
{
	int rc = 0;

	if (argc > 1 && !strcmp(argv[1], "on")) {
		rc = probe_comp_start();
	} else if (argc > 1 && !strcmp(argv[1], "off")) {
		rc = probe_comp_stop();
	} else if (argc > 1 && strcmp(argv[1], "show")) {
		shell_error(sh, "pcomp show|on|off");
		return -EINVAL;
	}
	const struct awg_cfg *c = awg_cfg();

	shell_print(sh, "pcomp %s (AWG %s type %u %u Hz peak %d mV off %d mV duty %u) rc=%d",
		    probe_comp_active() ? "ACTIVE" : "inactive", c->on ? "ON" : "off", c->type, c->freq_hz,
		    c->peak_mv, c->off_mv, c->sq_duty, rc);
	return rc;
}
SHELL_CMD_ARG_REGISTER(pcomp, NULL, "pcomp [show|on|off]: probe comp = AWG square 1 kHz 2 V pk (awto-2000#385)",
		       cmd_pcomp, 1, 1);
#endif

#endif /* CONFIG_AW2_PROBE_COMP */
