#ifndef SCOPE_ACQ_PRIV_H
#define SCOPE_ACQ_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/atomic.h>
#include "scope_acq.h"

/* One capture design behind scope_acq: aw2_gateware (scope_acq.c) or the stock V07 (scope_acq_stock.c). */
struct acq_backend {
	/* Capture f->level / f->edge / f->tb into f; -EAGAIN once scope_acq_cancelled(gen). */
	int (*capture)(struct scope_frame *f, atomic_val_t gen);
	/* Seconds per sample for timebase step tb. */
	float (*sample_s)(uint8_t tb);
	/* Worst-case ms for one capture at tb, trigger wait and bus work included. */
	uint32_t (*worst_ms)(uint8_t tb);
	/* ms to switch one channel's front end (relay pulse + settle), before the next capture. */
	uint32_t afe_ms;
	/* Optional: called before channel ch's relays switch to *want (stock: offset DAC first). */
	void (*afe_pre)(unsigned int ch, const struct fpga_afe *want);
	/* AUTO can freeze before the pre-trigger part refills (V07): drop the first record after a change. */
	bool stale_start;
};

/* Stopped, or trigger / timebase changed since gen was read: abandon the wait and re-arm. */
bool scope_acq_cancelled(atomic_val_t gen);
/* Last applied V/div for channel ch; applies the default first if the relays are unknown. */
void scope_acq_afe(unsigned int ch, struct fpga_afe *afe);
/* Stock volt-cal gain (Q15) for mode 0 single / 1 dual, channel and V/div; unity if none. */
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

/* Stock offset-DAC word (UFM refs) for position pos; scope_acq_stock.c, needs CONFIG_AW2_STOCK_FPGA. */
uint16_t scope_acq_dac_code(unsigned int cal, unsigned int ch, uint16_t mv_per_div, int pos);

extern const struct acq_backend acq_stock;

#endif /* SCOPE_ACQ_PRIV_H */
