#include "meter.h"
#include "remote/scpi_port.h"

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#if defined(CONFIG_AW2_UFM)
#include "a2k_board/persist.h"
#endif

static K_MUTEX_DEFINE(s_lock);     /* one read at a time: SCPI and shell share the acquisition mean mode */

#define UV_PER_MV_DIV (1000u / A2K_CODES_PER_DIV)   /* uV per code = mV/div * 40 */

static int zero_q(unsigned ch, uint16_t mv)
{
#if !defined(CONFIG_AW2_UFM)
	ARG_UNUSED(ch); ARG_UNUSED(mv);
	return 0;
#else
	int step = a2k_cal_step(mv);

	if (ch > 1 || step < 0 || !persist_cal_scope()->valid) {
		return 0;
	}
	return persist_cal_scope()->offset[ch][step];
#endif
}

static void reading(const a2k_meter_acc_t *a, unsigned ch, uint16_t mv, float ts, struct meter_reading *r)
{
	a2k_meter_t m;

	a2k_meter_result(a, mv * UV_PER_MV_DIV, zero_q(ch, mv), &m);
	r->mv = mv;
	r->valid = m.valid;
	r->whole = m.whole;
	r->frames = m.frames;
	r->n_eff = m.n_eff;
	r->dc_uv = m.mean_uv;
	r->acrms_uv = m.acrms_uv;
	r->rms_uv = m.rms_uv;
	r->freq_hz = m.period_q8 ? 256.0f / ((float)m.period_q8 * ts) : 0.0f;
}

static bool add_frame(a2k_meter_acc_t *a, const struct scope_frame *f, unsigned ch)
{
	const uint8_t *s = (ch ? f->s2 : f->s) + f->valid_from;   /* roll: only the real points */
	const unsigned int n = FPGA_CAPTURE_DEPTH - f->valid_from;
	a2k_measure_t m;

	if (!scope_frame_has(f, ch)) {
		return false;
	}
	a2k_measure(s, n, &m);
	a2k_meter_add(a, s, n,
		      m.period_valid ? (uint32_t)(m.period_samples * 256.0f + 0.5f) : 0);
	return true;
}

bool meter_stream_feed(struct meter_stream *st, const struct scope_frame *f, unsigned ch, unsigned frames)
{
	uint16_t mv = ch ? f->mv_per_div2 : f->mv_per_div;

	if (st->seq == f->seq && st->acc.frames) {
		return true;     /* already counted */
	}
	if (st->acc.frames >= MIN(frames, A2K_METER_MAX_FRAMES) || st->mv != mv || st->ts != f->ts) {
		a2k_meter_reset(&st->acc);
		st->mv = mv;
		st->ts = f->ts;
	}
	if (!add_frame(&st->acc, f, ch)) {
		return false;
	}
	st->seq = f->seq;
	reading(&st->acc, ch, mv, f->ts, &st->last);
	return true;
}

int meter_read(unsigned ch, unsigned frames, struct meter_reading *out, struct scope_frame *f)
{
	struct meter_stream st = { 0 };
	int rc = 0;

	frames = CLAMP(frames, 1u, A2K_METER_MAX_FRAMES);
	k_mutex_lock(&s_lock, K_FOREVER);
	uint32_t seen = 0;

	scope_acq_set_mean_mode(true);   /* (min, max) frames bias the mean with the noise skew (#341) */
	for (unsigned i = 0; i < frames; i++) {
		/* first frame begins after the call; the rest are consecutive (a fresh one each would take two captures) */
		if (i == 0 ? !scope_acq_fresh(f) : !scope_acq_next(f, &seen)) {
			rc = -ENODATA;
			break;
		}
		seen = f->seq;
		if (st.acc.frames && (f->seq == st.seq || st.mv != (ch ? f->mv_per_div2 : f->mv_per_div))) {
			break;     /* stopped (same frame again), or the range changed mid-read */
		}
		if (!meter_stream_feed(&st, f, ch, frames)) {
			rc = -ENODEV;
			break;
		}
		if (!scope_acq_running()) {
			break;
		}
	}
	scope_acq_set_mean_mode(false);
	k_mutex_unlock(&s_lock);
	*out = st.last;
	out->mv = st.mv;
	return rc ? rc : (st.last.valid ? 0 : -ENODATA);
}

int meter_zero(unsigned ch, unsigned frames, struct scope_frame *scratch)
{
#if !defined(CONFIG_AW2_UFM)
	ARG_UNUSED(ch); ARG_UNUSED(frames); ARG_UNUSED(scratch);
	return -ENOTSUP;
#else
	struct meter_reading r;
	struct persist_cal_scope *c = persist_cal_scope();
	int rc;

	if (ch > 1 || !scope_acq_running()) {
		return -EINVAL;
	}
	rc = meter_read(ch, frames, &r, scratch);
	if (rc) {
		return rc;
	}
	uint16_t mv = r.mv;
	int step = a2k_cal_step(mv);

	if (step < 0 || !mv) {
		return -EINVAL;
	}
	if (!c->valid) {
		memset(c->offset, 0, sizeof(c->offset));
	}
	/* residual = reading with the old trim added back, new trim = that residual */
	int64_t uvpc = (int64_t)mv * UV_PER_MV_DIV;
	int64_t raw_uv = r.dc_uv + (int64_t)zero_q(ch, mv) * uvpc / A2K_METER_ZERO_Q;

	c->offset[ch][step] = (int16_t)CLAMP(raw_uv * A2K_METER_ZERO_Q / uvpc, INT16_MIN, INT16_MAX);
	c->valid = 1;
	return persist_cal_save(UFM_ID_CAL_SCOPE);
#endif
}

static void print_uv(const struct shell *sh, const char *name, int32_t uv)
{
	int64_t a = uv < 0 ? -(int64_t)uv : uv;

	shell_print(sh, "  %-6s %s%d.%06d V", name, uv < 0 ? "-" : "", (int)(a / 1000000), (int)(a % 1000000));
}

/* meter [1|2] [frames] | meter zero [1|2] [frames] */
static int cmd_meter(const struct shell *sh, size_t argc, char **argv)
{
	bool zero = argc > 1 && !strcmp(argv[1], "zero");
	size_t i = zero ? 2 : 1;
	unsigned ch = (argc > i && !strcmp(argv[i], "2")) ? 1 : 0;
	unsigned frames = argc > i + 1 ? (unsigned)strtoul(argv[i + 1], NULL, 0) : METER_FRAMES_DEFAULT;
	struct meter_reading r;
	int rc = zero ? meter_zero(ch, frames, scpi_shell_frame()) : meter_read(ch, frames, &r, scpi_shell_frame());

	if (rc) {
		shell_error(sh, "meter: %d (needs the scope running and a capture)", rc);
		return rc;
	}
	if (zero) {
		shell_print(sh, "CH%u zero stored", ch + 1);
		return 0;
	}
	shell_print(sh, "CH%u %u mV/div, %u frames, n_eff %u%s", ch + 1, r.mv, r.frames, r.n_eff,
		    r.whole ? "" : " (not whole periods)");
	print_uv(sh, "dc", r.dc_uv);
	print_uv(sh, "acrms", (int32_t)r.acrms_uv);
	print_uv(sh, "rms", (int32_t)r.rms_uv);
	shell_print(sh, "  freq   %d Hz", (int)(r.freq_hz + 0.5f));
	return 0;
}

SHELL_CMD_ARG_REGISTER(meter, NULL, "meter [zero] [1|2] [frames]: DC mean, AC/total RMS, freq", cmd_meter, 1, 3);
