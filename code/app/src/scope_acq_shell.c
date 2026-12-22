#include "scope_acq_priv.h"
#include "scope_cfg.h"
#include "scope_arena.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/shell/shell.h>
#include "a2k/dsp/cal.h"

LOG_MODULE_DECLARE(scope_acq, LOG_LEVEL_INF);

#ifdef CONFIG_SHELL

/* adcab: per range, the calibrated ADC B trim and the per-capture offset in use. */
static int cmd_adcab(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	for (unsigned int i = 0; i < ARRAY_SIZE(acq_il[0]); i++) {
		static const uint16_t mv[10] = { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000 };
		struct a2k_adc_b t;

		for (unsigned int ch = 0; ch < 2; ch++) {
			scope_acq_adc_b(0, ch, mv[i], &t);
			shell_print(sh, "adcab %5u mV ch %u: cal gain %u/32768 add %d/16, capture add %d/16 (%s)", mv[i], ch + 1, t.g_q15,
				    (int)t.add, (int)acq_il[ch][i].bal, acq_il[ch][i].valid ? "valid" : "none yet");
		}
	}
	return 0;
}

/* adcab cap [frames] [ch 0|1]: forced 512-byte captures at the channel's current range; per-ADC means raw and with the stored trim. */
static int cmd_adcab_cap(const struct shell *sh, size_t argc, char **argv)
{
	const unsigned int frames = argc > 1 ? CLAMP(strtoul(argv[1], NULL, 0), 1, 64) : 20;
	const unsigned int ch = argc > 2 ? CLAMP(strtoul(argv[2], NULL, 0), 0, 1) : 0;
	struct fpga_afe afe;
	struct a2k_adc_b t;
	float a = 0, b = 0, aa = 0, bb = 0, clip = 0;
	const bool was = scope_acq_running();
	int rc = scope_acq_cal_begin();

	if (rc) {
		shell_error(sh, "adcab cap: acq not parked (%d)", rc);
		return rc;
	}
	scope_acq_afe(ch, &afe);
	scope_acq_adc_b(0, ch, afe.mv_per_div, &t);
	for (unsigned int i = 0; i < frames; i++) {
		rc = scope_acq_cal_capture(ch, 512, &aa, &bb);
		if (rc && rc != -ERANGE) {
			break;
		}
		clip += rc == -ERANGE;
		a += aa;
		b += bb;
		rc = 0;
	}
	scope_acq_cal_end();
	if (was) {
		scope_acq_start();
	}
	if (rc) {
		return rc;
	}
	a /= frames;
	b /= frames;
	const float bt = 128.0f + (float)t.g_q15 / 32768.0f * (b - 128.0f) + (float)t.add / 16.0f;

	shell_print(sh, "adcab cap %u mV: A %d B %d B-A %d trimB %d trimB-A %d mcode (%u frames, %u clipped) ch %u", afe.mv_per_div,
		    (int)lroundf(a * 1000.0f), (int)lroundf(b * 1000.0f), (int)lroundf((b - a) * 1000.0f), (int)lroundf(bt * 1000.0f),
		    (int)lroundf((bt - a) * 1000.0f), frames, (unsigned int)clip, ch + 1);
	return 0;
}

/* adcab step <ch 0|1> <pos0> <pos1> [n [gap_ms]]: offset word for position pos0 (codes), 1.5 s hold, then pos1 and n back-to-back forced
 * captures (mean of both ADC halves) timestamped from the write: the DAC tail without the shell round trip (awto-2000#319).
 * Prints "t_us:mcode" pairs. */
#define STEP_MAX 500
static int cmd_adcab_step(const struct shell *sh, size_t argc, char **argv)
{
	const unsigned int ch = CLAMP(strtoul(argv[1], NULL, 0), 0, 1);
	const int p0 = strtol(argv[2], NULL, 0), p1 = strtol(argv[3], NULL, 0);
	struct fpga_afe afe;
	uint16_t w0, w1;
	const unsigned int n = argc > 4 ? CLAMP(strtoul(argv[4], NULL, 0), 1, STEP_MAX) : STEP_MAX;
	const unsigned int gap = argc > 5 ? CLAMP(strtoul(argv[5], NULL, 0), 0, 100) : 0;
	const bool was = scope_acq_running();
	float a, b;
	uint8_t *const mem = arena_take(NULL);   /* s_t then s_m: shared with cal and CAN mode */

	if (!mem) {
		shell_error(sh, "adcab step: busy (cal or CAN mode holds the buffer)");
		return -EBUSY;
	}
	uint32_t *const s_t = (uint32_t *)mem;
	int32_t *const s_m = (int32_t *)(mem + sizeof(uint32_t) * STEP_MAX);
	int rc = scope_acq_cal_begin();

	if (rc) {
		arena_give();
		shell_error(sh, "adcab step: acq not parked (%d)", rc);
		return rc;
	}
	scope_acq_afe(ch, &afe);
	if (!scope_acq_vpos_word(ch, p0, afe.mv_per_div, false, &w0) || !scope_acq_vpos_word(ch, p1, afe.mv_per_div, false, &w1)) {
		scope_acq_cal_end();
		arena_give();
		shell_error(sh, "adcab step: no cal zero word for the channel and range");
		return -ENOENT;
	}
	(void)fpga_offset_set(ch, w0);
	k_msleep(1500);   /* >> the tail being measured; the word is at w0 before the step */
	const uint32_t c0 = k_cycle_get_32();

	(void)fpga_offset_set(ch, w1);
	unsigned int got = 0;

	for (; got < n; got++) {
		rc = scope_acq_cal_capture(ch, 512, &a, &b);
		if (rc && rc != -ERANGE) {
			break;
		}
		s_t[got] = (uint32_t)k_cyc_to_us_floor64(k_cycle_get_32() - c0);
		s_m[got] = (int32_t)lroundf((a + b) * 500.0f);
		rc = 0;
		k_msleep(gap);
	}
	scope_acq_cal_end();
	if (was) {
		scope_acq_start();
	}
	for (unsigned int i = 0; i < got; i += 8) {
		char ln[160];
		size_t o = 0;

		for (unsigned int j = i; j < MIN(i + 8, got); j++) {
			o += snprintf(ln + o, sizeof(ln) - o, " %u:%d", (unsigned int)s_t[j], (int)s_m[j]);
		}
		shell_print(sh, "adcab step%s", ln);
	}
	arena_give();
	shell_print(sh, "adcab step done ch %u pos %d -> %d (word %u -> %u) n %u", ch + 1, p0, p1, w0, w1, got);
	return rc;
}

static int cmd_adcab_trim(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	const bool off = !strcmp(argv[1], "off");

	acq_trim_set(off);
	memset(acq_il, 0, sizeof(acq_il));   /* offsets measured under the other setting */
	shell_print(sh, "adcab trim: %s", off ? "off" : "on");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_adcab, SHELL_CMD_ARG(trim, NULL, "trim <on|off>: apply the calibrated B trim (off = bench baseline)", cmd_adcab_trim, 2, 0),
			       SHELL_CMD_ARG(cap, NULL, "cap [frames] [ch]: per-ADC means at the channel's range", cmd_adcab_cap, 1, 2),
			       SHELL_CMD_ARG(step, NULL, "step <ch> <pos0> <pos1> [n]: position step in codes, timestamped captures", cmd_adcab_step, 4, 2),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(adcab, &sub_adcab, "adcab: calibrated ADC B trim and per-capture offset per range (awto-2000#340)", cmd_adcab);
#endif

static int cmd_acq_perf(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	int lo, hi;

	scope_acq_hpos_range(&lo, &hi);
	shell_print(sh, "frames %u: arm+wait %u us, read %u us, process %u us", acq_perf.n, acq_perf.arm_us, acq_perf.read_us, acq_perf.proc_us);
	shell_print(sh, "newest: seq %u trig_idx %u sweep %u triggered %d have %u valid_from %u",
		    acq_latest.seq, acq_latest.trig_idx, acq_latest.sweep, acq_latest.triggered, acq_latest.have, acq_latest.valid_from);
	shell_print(sh, "hpos applied %d range %d..%d", acq_hpos_applied, lo, hi);
	return 0;
}

SHELL_CMD_REGISTER(acq_perf, NULL, "acq_perf: time split of the last capture", cmd_acq_perf);
