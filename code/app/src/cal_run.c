/* Calibration (awto-2000#246, docs/hantek/calibration-process.md "Our calibration (aw2)").
 * Measure, then change once: no search, no settle-until-agree loops. Everything is linear. */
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

#if defined(CONFIG_AW2_UFM) && defined(CONFIG_AW2_AWG) && defined(CONFIG_AW2_DMM)

#include "a2k/dsp/cal.h"
#include "a2k/dsp/meter.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/battery.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "a2k_board/power.h"
#include "scope_acq.h"
#include "scope_arena.h"
#include "scope_cfg.h"

LOG_MODULE_REGISTER(a2k_cal, LOG_LEVEL_INF);

/* Wall-clock limits: measured stage times x 1.25 (#246 comment). Expiry: the run fails, the log names the stage. */
#define CAL_LIMIT_MS      17400   /* 1.25 x the two-channel cal stages incl. the signal probe (awto-2000#386) */
#define VER_LIMIT_MS      22900   /* 1.25 x the two-channel verify stages (awto-2000#338) */

static struct k_thread s_thread;
static volatile enum cal_state s_state;
static volatile bool s_abort;
static char s_msg[64] = "";
static int64_t s_t0, s_limit_ms;

#define MAX_STAGES 8
static struct { const char *name; uint32_t ms; } s_stage[MAX_STAGES];
static unsigned int s_nstage;
static int64_t s_stage_t0;
uint32_t cal_total_ms, cal_run_ms;
static const char *s_cur_stage = "";
static unsigned int s_stage_no, s_stage_n;
static bool s_verify_only;
static int s_skip_rc;   /* why the last cal run left CH2 uncalibrated: -ENODATA = no test signal; 0 = it was calibrated */

void cal_msg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(s_msg, sizeof(s_msg), fmt, ap);
	va_end(ap);
}

void cal_stage_begin(const char *name)
{
	s_cur_stage = name;
	s_stage_no++;
	if (s_nstage < MAX_STAGES) {
		s_stage[s_nstage].name = name;
		s_stage[s_nstage].ms = 0;
	}
	s_stage_t0 = k_uptime_get();
}

void cal_stage_end(void)
{
	const uint32_t ms = (uint32_t)(k_uptime_get() - s_stage_t0);

	if (s_nstage < MAX_STAGES) {
		s_stage[s_nstage++].ms = ms;
		LOG_INF("cal: stage %s %u ms", s_stage[s_nstage - 1].name, ms);
	}
}

/* abort request or wall-clock limit */
int cal_chk(void)
{
	if (s_abort) {
		return -ECANCELED;
	}
	if (k_uptime_get() - s_t0 > s_limit_ms) {
		LOG_ERR("cal: %lld ms exceeds the limit %lld ms", k_uptime_get() - s_t0, s_limit_ms);
		return -ETIMEDOUT;
	}
	return 0;
}

/* ---- session (instrument state around a run) ---- */

struct session {
	struct scope_setup setup;
	struct awg_cfg awg;
	enum dmm_func dmm;
	bool was_running, held;
};

static int session_begin(struct session *s)
{
	scope_setup_get(&s->setup);
	s->awg = *awg_cfg();
	s->dmm = dmm_func_get();
	s->was_running = scope_acq_running();
	int rc = scope_acq_cal_begin();

	if (rc) {
		return rc;
	}
	s->held = true;
	/* AWG: DC from a sine of zero amplitude */
	rc = awg_set_type(A2K_AWG_SINE) ?: awg_set_peak_mv(0) ?: awg_set_offset_mv(0) ?: awg_enable(true);
	for (unsigned int ch = 0; ch < 2; ch++) {   /* an off channel is disconnected; AC or GND would hide the test levels */
		scope_ch_set_on(ch, true);
		scope_ch_set_coupling(ch, SCOPE_CPL_DC);
	}
	return rc;
}

static void session_end(struct session *s)
{
	awg_set_offset_mv(s->awg.off_mv);
	awg_set_peak_mv(s->awg.peak_mv);
	awg_set_type(s->awg.type);
	awg_set_freq(s->awg.freq_hz);
	awg_enable(s->awg.on);
	dmm_func_set(s->dmm);
	scope_setup_apply(&s->setup);   /* range, timebase, trigger as before; the afe re-applies the stored words */
	if (s->held) {
		scope_acq_cal_end();
		if (s->was_running) {
			scope_acq_start();
		}
	}
}

int cal_save_records(bool awg_too)
{
	const bool was = ufm_writes_armed();

	ufm_arm_writes(true);
	int rc = awg_too ? persist_cal_save(UFM_ID_CAL_AWG) : 0;

	rc = rc ?: persist_cal_save(UFM_ID_CAL_SCOPE);
	if (rc == -ENOSPC) {   /* log full: rewrite the live records into a fresh UFM */
		rc = persist_compact();
	}
	ufm_arm_writes(was);
	return rc;
}


/* ---- run ---- */

enum job { JOB_CAL, JOB_VERIFY };

/* AWG vs DMM, scope vs AWG per channel, store, then verify; on a failed stage the old records come back. */
static int run_cal(uint32_t unix_s, uint32_t seq, const struct persist_cal_scope *old_sc, const struct persist_cal_awg *old_aw)
{
	static struct persist_cal_scope sc;
	static struct persist_cal_awg aw;
	int rc;

	memset(&sc, 0, sizeof(sc));
	memset(&aw, 0, sizeof(aw));
	sc.ver = PERSIST_VER_SCOPE;
	cal_conditions(&sc.cond, unix_s, seq);
	cal_conditions(&aw.cond, unix_s, seq);
	persist_cal_scope()->valid = 0;   /* raw readings: no gain, zero trim or offset word */
	cal_stage_begin("awg");
	rc = cal_stage_awg(&aw);
	if (rc == 0) {
		*persist_cal_awg() = aw;   /* the AWG is the reference from here on, with its levels corrected */
	}
	cal_stage_end();
	cal_stage_begin("scope");
	for (unsigned int ch = 0; ch < 2 && rc == 0; ch++) {
		rc = cal_stage_scope(ch, &sc);
		if (rc && rc != -ECANCELED && ch > 0) {   /* CH1 is required; a later channel that fails stays uncal */
			s_skip_rc = rc;
			LOG_ERR("cal: CH%u not calibrated (%d)", ch + 1, rc);
			rc = 0;
		}
	}
	cal_cur_ch = UINT_MAX;
	cal_stage_end();
	if (rc == 0 && !sc.ch_mask) {
		rc = -ENODEV;
	}
	if (rc == 0) {
		sc.valid = 1;
		cal_base_set(old_sc, old_aw);
		*persist_cal_scope() = sc;
		cal_stage_begin("store");
		rc = cal_save_records(true);
		cal_stage_end();
	}
	cal_total_ms = (uint32_t)(k_uptime_get() - s_t0);
	if (rc == 0) {
		return cal_verify_all();   /* last stage; a failed verify marks the records invalid */
	}
	*persist_cal_scope() = *old_sc;
	*persist_cal_awg() = *old_aw;
	return rc;
}

static void run(void *p1, void *p2, void *p3)
{
	const uint32_t unix_s = (uint32_t)(uintptr_t)p1;
	const enum job job = (enum job)(uintptr_t)p2;
	const struct persist_cal_scope old_sc = *persist_cal_scope();
	const struct persist_cal_awg old_aw = *persist_cal_awg();
	struct session ses = { 0 };
	int rc;

	ARG_UNUSED(p3);
	s_t0 = k_uptime_get();
	s_nstage = 0;
	cal_total_ms = 0;
	cal_run_ms = 0;
	s_stage_no = 0;
	if (job == JOB_CAL) {
		s_skip_rc = 0;
	}
	s_stage_n = job == JOB_CAL ? 5 : 2;
	s_verify_only = job == JOB_VERIFY;
	s_cur_stage = "";
	s_limit_ms = job == JOB_CAL ? CAL_LIMIT_MS + VER_LIMIT_MS : VER_LIMIT_MS;
	rc = session_begin(&ses);
	if (rc == 0) {
		rc = job == JOB_CAL ? run_cal(unix_s, old_sc.cond.seq + 1, &old_sc, &old_aw) : cal_verify_all();
	}
	session_end(&ses);
	cal_run_ms = (uint32_t)(k_uptime_get() - s_t0);
	if (job == JOB_VERIFY) {
		cal_total_ms = (uint32_t)(k_uptime_get() - s_t0);
	}
	if (rc == -ECANCELED) {
		s_state = CAL_ABORTED;
		snprintf(s_msg, sizeof(s_msg), "aborted");
	} else if (rc) {
		s_state = CAL_FAILED;
		snprintf(s_msg, sizeof(s_msg), "failed %d", rc);
	} else {
		s_state = CAL_DONE;
		snprintf(s_msg, sizeof(s_msg), "done %u ms, verify %s%s", cal_total_ms, cal_vstate == VER_PASS ? "PASS" : "FAIL",
			 s_skip_rc == -ENODATA ? ", CH2 uncal: no signal" : s_skip_rc ? ", CH2 uncal: failed" : "");
	}
	LOG_INF("cal: %s (whole run %lld ms)", s_msg, k_uptime_get() - s_t0);
}

static int start(uint32_t unix_s, enum job job)
{
	if (s_state == CAL_RUNNING) {
		return -EBUSY;
	}
	void *stack = arena_take(&s_thread);   /* the 4 KB stack is shared with adcab step and CAN mode */

	if (!stack) {
		return -EBUSY;
	}
	s_abort = false;
	s_state = CAL_RUNNING;
	snprintf(s_msg, sizeof(s_msg), "starting");
	k_thread_create(&s_thread, (k_thread_stack_t *)stack, ARENA_SIZE, run, (void *)(uintptr_t)unix_s,
			(void *)(uintptr_t)job, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&s_thread, "cal");
	return 0;
}

int cal_run_start(uint32_t unix_s) { return start(unix_s, JOB_CAL); }
int cal_verify_start(void) { return start(0, JOB_VERIFY); }
void cal_run_abort(void) { s_abort = true; }
enum cal_state cal_run_state(void) { return s_state; }
const char *cal_run_msg(void) { return s_msg; }
bool cal_run_active(void) { return s_state == CAL_RUNNING; }
const char *cal_verify_msg(void) { return cal_vstate == VER_RUNNING ? "RUNNING" : cal_vmsg; }

void cal_run_progress(struct cal_progress *p)
{
	p->state = s_state;
	p->verify_only = s_verify_only;
	p->stage_no = (uint8_t)s_stage_no;
	p->stage_n = (uint8_t)s_stage_n;
	p->stage = s_cur_stage;
	p->elapsed_ms = s_state == CAL_RUNNING ? (uint32_t)(k_uptime_get() - s_t0) : cal_run_ms;
	snprintf(p->step, sizeof(p->step), "%s", s_msg);
}

bool cal_stage_time(unsigned int idx, const char **name, uint32_t *ms)
{
	if (idx >= s_nstage) {
		return false;
	}
	*name = s_stage[idx].name;
	*ms = s_stage[idx].ms;
	return true;
}

void cal_result_get(struct cal_result *r)
{
	memset(r, 0, sizeof(*r));
	r->ran = cal_vstate == VER_PASS || cal_vstate == VER_FAIL;
	r->pass = cal_vstate == VER_PASS;
	r->awg_pass = cal_va.pass;
	r->awg_dev_uv = cal_va.max_dev_uv;
	r->total_ms = cal_run_ms;
	for (unsigned int ch = 0; ch < 2; ch++) {
		r->ch_ran[ch] = r->ran && cal_vscope_ran[ch];
		for (unsigned int i = 0; i < NSTEP; i++) {
			const struct vrow *v = &cal_v[ch][i];

			r->r[ch][i] = (struct cal_range){ v->mv, v->gain_ppm, v->off_mcode, v->inl_mcode, v->gain_checked, v->pass };
		}
	}
}

#else

int cal_run_start(uint32_t unix_s) { ARG_UNUSED(unix_s); return -ENOTSUP; }
int cal_verify_start(void) { return -ENOTSUP; }
void cal_run_abort(void) {}
uint16_t cal_nominal_word(unsigned int step) { ARG_UNUSED(step); return 0x8000; }
enum cal_state cal_run_state(void) { return CAL_IDLE; }
const char *cal_run_msg(void) { return "not built"; }
bool cal_run_active(void) { return false; }
const char *cal_verify_msg(void) { return "NONE not built"; }
void cal_run_progress(struct cal_progress *p) { memset(p, 0, sizeof(*p)); p->stage = ""; }
bool cal_stage_time(unsigned int idx, const char **name, uint32_t *ms) { ARG_UNUSED(idx); ARG_UNUSED(name); ARG_UNUSED(ms); return false; }
void cal_result_get(struct cal_result *r) { memset(r, 0, sizeof(*r)); }
bool cal_show_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }
bool cal_diff_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }
bool cal_verify_line(unsigned int idx, char *buf, size_t n) { ARG_UNUSED(idx); ARG_UNUSED(buf); ARG_UNUSED(n); return false; }

#endif
