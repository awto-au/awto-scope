#ifndef CAL_RUN_H
#define CAL_RUN_H

#include <stdbool.h>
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
enum cal_state cal_run_state(void);
/* Short text of the current step, or the failure reason. */
const char *cal_run_msg(void);
bool cal_run_active(void);

#endif
