#ifndef WAVEFORM_MEAS_H
#define WAVEFORM_MEAS_H

/* Measurement bar and cursor readouts of the scope screen: meter row, four slots, cursor lines. */
#include <lvgl.h>
#include "scope_acq.h"
#include "scope_cfg.h"

void wfm_create(lv_obj_t *measbar);
void wfm_cursors_create(lv_obj_t *grat);
void wfm_cursors_hide(void);
/* CH1 meter row: DC mean, AC RMS, total RMS over the last live frames */
void wfm_meter(const struct scope_frame *fr);
/* Slots show the configured measurements of the n samples from i0 */
void wfm_slots(const struct scope_frame *fr, const struct scope_cfg *c, int i0, int n);
/* Cursor lines and their readout in the slots */
void wfm_cursors(const struct scope_cfg *c);

#endif
