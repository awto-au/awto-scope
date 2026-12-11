#ifndef SCOPE_ACQ_H
#define SCOPE_ACQ_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/fpga.h"

/* Trigger sits at this index of each frame: the screen centre. */
#define SCOPE_ACQ_TRIG_INDEX (FPGA_CAPTURE_DEPTH / 2)

/* Trigger level range: level +/- hysteresis must stay inside the 8-bit ADC code range. */
#define SCOPE_ACQ_HYST      8u
#define SCOPE_ACQ_LEVEL_MIN SCOPE_ACQ_HYST
#define SCOPE_ACQ_LEVEL_MAX (255u - SCOPE_ACQ_HYST)

struct scope_frame {
	uint32_t seq;                          /* increments per completed capture */
	uint8_t  level;                        /* trigger level used */
	uint8_t  edge;                         /* FPGA_EDGE_* used */
	uint8_t  s[FPGA_CAPTURE_DEPTH];        /* oldest first, trigger at SCOPE_ACQ_TRIG_INDEX */
};

/* Run captures, one per consumed frame, until stopped (the scope screen owns this). */
void scope_acq_start(void);
void scope_acq_stop(void);
bool scope_acq_running(void);
/* Applies from the next capture; level is clamped to SCOPE_ACQ_LEVEL_MIN..MAX. */
void scope_acq_set_trigger(uint8_t level, uint8_t edge);
void scope_acq_get_trigger(uint8_t *level, uint8_t *edge);
/* Copy the newest frame if it is newer than *seen; returns true and updates *seen. */
bool scope_acq_latest(struct scope_frame *out, uint32_t *seen);

#endif /* SCOPE_ACQ_H */
