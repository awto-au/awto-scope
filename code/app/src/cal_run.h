#ifndef CAL_RUN_H
#define CAL_RUN_H

#include <stdbool.h>
#include <stdint.h>

/* Self-calibration against the built-in DMM (awto-2000#246): AWG vs DMM, then each scope channel and
 * V/div vs the AWG with the DMM as the reference. Needs the AWG output wired to CH1 (CH2) and the DMM. */
enum cal_state { CAL_IDLE, CAL_RUNNING, CAL_DONE, CAL_FAILED, CAL_ABORTED };

/* Start in a background thread; unix_s = wall time to store (0 = unknown). -EBUSY, -ENOTSUP. */
int cal_run_start(uint32_t unix_s);
void cal_run_abort(void);
enum cal_state cal_run_state(void);
/* Short text of the current step, or the failure reason. */
const char *cal_run_msg(void);
bool cal_run_active(void);

#endif
