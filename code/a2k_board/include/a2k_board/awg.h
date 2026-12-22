#ifndef A2K_BOARD_AWG_H
#define A2K_BOARD_AWG_H

#include <stdint.h>
#include <stdbool.h>
#include "a2k_board/drv.h"
#include "a2k/dsp/awg_wave.h"

/* One AWG API over two backends: stock V07 design (primary, all types) and aw2 gateware
 * (sine/square/ramp/triangle only; others -ENOTSUP). Setters validate (-ERANGE, state unchanged),
 * store, and write hardware only while the output is on. Thread-safe. */
struct awg_cfg {
	uint8_t  type;       /* enum a2k_awg_type */
	bool     on;
	uint32_t freq_hz;
	int32_t  peak_mv;    /* zero-to-peak; Vpp = 2 x peak */
	int32_t  off_mv;     /* peak + |offset| <= A2K_AWG_PEAK_MAX_MV */
	uint8_t  sq_duty, ramp_sym, trap_rise, trap_high, trap_fall;   /* percent */
};

int              awg_init(void);
const a2k_drv_t *awg_status(void);
/* Live copy; read-only. Output state is cfg->on. */
const struct awg_cfg *awg_cfg(void);
/* Changes with every setting change that can alter the output (awto-2000#303); the scope settles on it. */
#if defined(CONFIG_AW2_AWG)
uint32_t awg_gen(void);
#else
static inline uint32_t awg_gen(void) { return 0; }
#endif

int  awg_set_type(unsigned type);                 /* clamps freq to the type's maximum */
int  awg_set_freq(uint32_t hz);                   /* min .. per-type max */
int  awg_set_peak_mv(int32_t mv);
int  awg_set_offset_mv(int32_t mv);
int  awg_set_square_duty(unsigned pct);           /* 1..99 */
int  awg_set_ramp_sym(unsigned pct);              /* 1..99 */
int  awg_set_trap(unsigned rise, unsigned high, unsigned fall);   /* each >= 1, sum <= 100 */
int  awg_enable(bool on);
int  awg_resync(void);                            /* after an FPGA reload: rewrite table and frequency of a running output */
int  awg_defaults(void);                          /* sine, 1 V peak, 0 V, duty 50 / 25-25-25; output unchanged */

uint32_t awg_freq_word(uint32_t freq_hz);
/* Running frequency: configured frequency while the output is on, else 0. */
uint32_t awg_freq_get(void);
/* Logical sample 0..511 of the current shape (+ = positive; arb: 0, no copy is kept), for previews. */
int16_t  awg_sample(unsigned idx);

/* Arb data is not kept (awto-2000#403): an upload is scaled with the current amplitude/offset and streamed into the
 * FPGA table. awg_arb_load writes get(ctx, i), i < count, at `first` (the table is invalid from first == 0 until
 * awg_arb_commit; the output is held); commit makes slot the loaded arb and selects it. Only the loaded arb can be
 * selected, and amplitude/offset changes on it return -ENODATA (upload from PC). */
int  awg_arb_load(unsigned slot, unsigned first, unsigned count, int16_t (*get)(void *ctx, unsigned i), void *ctx);
int  awg_arb_commit(unsigned slot);
bool awg_arb_valid(unsigned slot);   /* slot is the table the FPGA holds */

#endif /* A2K_BOARD_AWG_H */
