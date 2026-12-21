#ifndef SCOPE_ACQ_PRIV_H
#define SCOPE_ACQ_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/atomic.h>
#include "scope_acq.h"

/* The capture design behind scope_acq: aw2_gateware (scope_acq.c). */
struct acq_backend {
	/* Capture f->level / f->edge / f->tb into f; -EAGAIN once scope_acq_cancelled(gen). */
	int (*capture)(struct scope_frame *f, atomic_val_t gen);
	/* Seconds per sample for timebase step tb. */
	float (*sample_s)(uint8_t tb);
	/* Worst-case ms for one capture at tb, trigger wait and bus work included. */
	uint32_t (*worst_ms)(uint8_t tb);
	/* ms to switch one channel's front end (relay pulse + settle), before the next capture. */
	uint32_t afe_ms;
};

/* Stopped, or trigger / timebase changed since gen was read: abandon the wait and re-arm. */
bool scope_acq_cancelled(atomic_val_t gen);
/* Last applied V/div for channel ch; applies the default first if the relays are unknown. */
void scope_acq_afe(unsigned int ch, struct fpga_afe *afe);
/* Cal gain (Q15) for mode, channel and V/div; unity (nominal) until our own cal records exist. */
uint16_t scope_acq_cal_gain(unsigned int mode, unsigned int ch, uint16_t mv_per_div);
/* Polling period while armed: one display refresh, a result can't be shown sooner. */
#define SCOPE_ACQ_POLL_MS CONFIG_LV_DEF_REFR_PERIOD

/* Even/odd offset balance (awto-2000#318): whole-record mean difference, applied to ring-byte parity corr (record
 * starts at ring byte `start`). Clipped or implausible records keep st's last value (fallback_codes until first). */
struct il_state {
	int32_t bal;   /* 1 / 16 codes */
	bool    valid;
};
void il_balance_apply(uint8_t *d, size_t n, uint16_t start, unsigned int corr, struct il_state *st, int32_t fallback_codes);

#endif /* SCOPE_ACQ_PRIV_H */
