#include "cal_run.h"
#include "cal_priv.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#if defined(CONFIG_SHELL) && defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_AWG) && defined(CONFIG_AW2_DMM)

static int cmd_run(const struct shell *sh, size_t argc, char **argv)
{
	int rc = cal_run_start(argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0);

	shell_print(sh, "cal run: %d", rc);
	return rc;
}

static int cmd_verify(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	int rc = cal_verify_start();

	shell_print(sh, "cal verify: %d", rc);
	return rc;
}

static int cmd_blind(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	const int ch = !strcmp(argv[1], "off") ? -1 : (int)strtol(argv[1], NULL, 0) - 1;

	cal_blind_set(ch);
	shell_print(sh, "cal blind: %d", ch + 1);
	return 0;
}

static int cmd_abort(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	cal_run_abort();
	shell_print(sh, "cal abort requested");
	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const n[] = { "IDLE", "RUNNING", "DONE", "FAILED", "ABORTED" };
	const struct persist_cal_scope *s = persist_cal_scope();
	const struct persist_cal_awg *a = persist_cal_awg();

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	shell_print(sh, "cal %s: %s", n[cal_run_state()], cal_run_msg());
	const char *name;
	uint32_t ms;

	for (unsigned int i = 0; cal_stage_time(i, &name, &ms); i++) {
		shell_print(sh, "  stage %-14s %u ms", name, ms);
	}
	shell_print(sh, "  cal stages (awg..store) %u ms", cal_total_ms);
	shell_print(sh, "awg: valid %u gain q15 %u offset %d uV  (seq %u, %d.%d C, %u mV, unix %u)", a->valid,
		    a->gain_q15, (int)a->offset_uv, (unsigned)a->cond.seq, a->cond.temp_c10 / 10, abs(a->cond.temp_c10) % 10,
		    a->cond.vbat_mv, (unsigned)a->cond.unix_s);
	shell_print(sh, "scope: valid %u ch_mask %u (seq %u, %d.%d C, %u mV, unix %u)", s->valid, s->ch_mask,
		    (unsigned)s->cond.seq, s->cond.temp_c10 / 10, abs(s->cond.temp_c10) % 10, s->cond.vbat_mv,
		    (unsigned)s->cond.unix_s);
	for (unsigned int ch = 0; ch < 2; ch++) {
		for (unsigned int i = 0; (s->ch_mask & BIT(ch)) && i < PERSIST_STEPS; i++) {
			shell_print(sh, "  CH%u step %u: word %04x gain %u zero %d, adc B gain %u add %d", ch + 1, i, s->dac[ch][i],
				    s->gain_q15[ch][i], s->offset[ch][i], s->b_gain_q15[ch][i], s->b_add[ch][i]);
		}
	}
	return 0;
}

/* last verify: per range gain error, offset, INL */
static int cmd_vtable(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	shell_print(sh, "verify: %s", cal_verify_msg());
	if (cal_va.ran) {
		shell_print(sh, "VA awg max_dev_uv %d worst_mv %d slope_ppm %d limit_uv %d %s", cal_va.max_dev_uv, cal_va.worst_mv,
			    cal_va.gain_ppm, cal_va.lim_uv, cal_va.pass ? "PASS" : "FAIL");
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		for (int i = NSTEP - 1; cal_vscope_ran[ch] && i >= 0; i--) {
			const struct vrow *v = &cal_v[ch][i];

			shell_print(sh, "VR CH%u mv %u gain_ppm %d%s off_mcode %d inl_mcode %d inl_ppm_span %d span_mcode %d "
				    "worst_mv %d lim_inl_mcode %d lim_off_mcode %d se_mcode %d %s", ch + 1, v->mv, v->gain_ppm,
				    v->gain_checked ? "" : "(n/a)", v->off_mcode, v->inl_mcode,
				    v->span_mcode ? (int32_t)((int64_t)v->inl_mcode * 1000000 / v->span_mcode) : 0, v->span_mcode,
				    v->worst_mv, v->lim_inl_mcode, v->lim_off_mcode, v->se_mcode,
				    v->pass ? "PASS" : "FAIL");
		}
	}
	return 0;
}

static int print_lines(const struct shell *sh, bool (*line)(unsigned int, char *, size_t))
{
	char b[64];

	for (unsigned int i = 0; line(i, b, sizeof(b)); i++) {
		shell_print(sh, "%s", b);
	}
	return 0;
}

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return print_lines(sh, cal_show_line);
}

static int cmd_diff(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	return print_lines(sh, cal_diff_line);
}

static int cmd_times(const struct shell *sh, size_t argc, char **argv)
{
	const char *name;
	uint32_t ms;

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	for (unsigned int i = 0; cal_stage_time(i, &name, &ms); i++) {
		shell_print(sh, "%s %u ms", name, ms);
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_cal,
	SHELL_CMD_ARG(run, NULL, "run [unix_time]: AWG vs DMM, scope vs AWG per range, store, verify", cmd_run, 1, 1),
	SHELL_CMD(verify, NULL, "verify the stored cal (linearity per range, AWG vs DMM) without recalibrating", cmd_verify),
	SHELL_CMD(vtable, NULL, "last verify results", cmd_vtable),
	SHELL_CMD(show, NULL, "stored cal record as text", cmd_show),
	SHELL_CMD(diff, NULL, "what the last run changed vs the record before it", cmd_diff),
	SHELL_CMD(times, NULL, "stage times of the last run", cmd_times),
	SHELL_CMD_ARG(blind, NULL, "blind <1|2|off>: that channel's cal stage sees 0 V (tests the no-signal check)", cmd_blind, 2, 0),
	SHELL_CMD(abort, NULL, "stop a running calibration", cmd_abort),
	SHELL_CMD(status, NULL, "state, stage times, stored cal records", cmd_status),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(cal, &sub_cal, "calibration (awto-2000#246)", NULL);
#endif
