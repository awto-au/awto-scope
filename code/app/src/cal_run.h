#ifndef CAL_RUN_H
#define CAL_RUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Self-calibration (awto-2000#246): AWG vs the built-in DMM, then each scope channel and V/div vs the AWG; the last
 * stage is the linearity verify. Needs the AWG output wired to CH1 (CH2) and the DMM input. */
enum cal_state { CAL_IDLE, CAL_RUNNING, CAL_DONE, CAL_FAILED, CAL_ABORTED };

/* Start in a background thread; unix_s = wall time to store (0 = unknown). -EBUSY, -ENOTSUP. */
int cal_run_start(uint32_t unix_s);
/* Verify the stored cal without recalibrating (AWG vs DMM, linearity per range). -EBUSY, -ENOTSUP. */
int cal_verify_start(void);
/* "RUNNING", or "PASS|FAIL|NONE,<summary>" of the last verify. */
const char *cal_verify_msg(void);
void cal_run_abort(void);
uint16_t cal_nominal_word(unsigned int step);   /* offset PWM word that centres range step on a nominal board, no cal */
enum cal_state cal_run_state(void);
/* Short text of the current step, or the failure reason. */
const char *cal_run_msg(void);
bool cal_run_active(void);


/* Live progress for a screen: stage name and number, the current step text, elapsed ms (whole run once finished). */
struct cal_progress {
	enum cal_state state;
	bool verify_only;
	uint8_t stage_no, stage_n;
	uint32_t elapsed_ms;
	const char *stage;
	char step[40];
};
void cal_run_progress(struct cal_progress *p);

/* Stage times of the last run: index into the list, false past the last. */
bool cal_stage_time(unsigned int idx, const char **name, uint32_t *ms);

/* Last verify (this boot): one row per calibrated channel and V/div step. */
struct cal_range {
	uint16_t mv;
	int32_t gain_ppm, off_mcode, inl_mcode;
	bool gain_checked, pass;
};
struct cal_result {
	bool ran, pass, awg_pass;
	int32_t awg_dev_uv;
	uint32_t total_ms;
	bool ch_ran[2];
	struct cal_range r[2][10];
};
void cal_result_get(struct cal_result *r);

/* Text lines (idx from 0, false past the last): the stored cal record; what the last run changed (old -> new, delta)
 * against the record before it (nominal when there was none); the last verify per range. The screen, shell and SCPI
 * all print these. */
bool cal_show_line(unsigned int idx, char *buf, size_t n);
bool cal_diff_line(unsigned int idx, char *buf, size_t n);
bool cal_verify_line(unsigned int idx, char *buf, size_t n);

#endif
