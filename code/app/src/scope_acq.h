#ifndef SCOPE_ACQ_H
#define SCOPE_ACQ_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/fpga.h"

/* Trigger sits at this index of each frame: the screen centre. */
#define SCOPE_ACQ_TRIG_INDEX (FPGA_CAPTURE_DEPTH / 2)

struct scope_frame {
	uint32_t seq;                          /* increments per completed capture */
	uint8_t  level;                        /* trigger level used */
	uint8_t  s[FPGA_CAPTURE_DEPTH];        /* oldest first, trigger at SCOPE_ACQ_TRIG_INDEX */
};

/* Run captures back to back until stopped (the scope screen owns this). */
void scope_acq_start(void);
void scope_acq_stop(void);
/* Copy the newest frame if it is newer than *seen; returns true and updates *seen. */
bool scope_acq_latest(struct scope_frame *out, uint32_t *seen);

#endif /* SCOPE_ACQ_H */
