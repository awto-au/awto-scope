#ifndef SCOPE_ACQ_PRIV_H
#define SCOPE_ACQ_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/dig_decode.h"
#include "a2k/dsp/ring_reduce.h"
#include "scope_acq.h"
#include "scope_cfg.h"

/* The capture design behind scope_acq: aw2_gateware (scope_acq_capture.c). */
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
int scope_acq_afe(unsigned int ch, struct fpga_afe *afe);   /* relay state of ch; rc != 0: not applied, afe is a guess */
/* Cal gain (Q15) for mode, channel and V/div; unity (nominal) until our own cal records exist. */
uint16_t scope_acq_cal_gain(unsigned int mode, unsigned int ch, uint16_t mv_per_div);
/* Polling period while armed: one display refresh, a result can't be shown sooner. */
#define SCOPE_ACQ_POLL_MS CONFIG_LV_DEF_REFR_PERIOD

/* ADC B (odd ring bytes) trim onto ADC A for mode / channel / range, from the scope cal; unity until it ran. */
void scope_acq_adc_b(unsigned int mode, unsigned int ch, uint16_t mv_per_div, struct a2k_adc_b *t);

/* Even/odd balance (awto-2000#318, #340): the calibrated B gain, and the offset from the whole-record mean difference,
 * applied to ring-byte parity corr (record starts at ring byte `start`). A clipped record, or one more than 16 codes
 * from the calibrated offset, keeps st's last value (the calibrated offset until the first). */
struct il_state {
	int32_t bal;   /* 1 / 16 codes */
	bool    valid;
};
void il_balance_apply(uint8_t *d, size_t n, uint16_t start, unsigned int corr, struct il_state *st, const struct a2k_adc_b *cal);

/* Capture state shared by the scope_acq_*.c units; owned by scope_acq.c. */
extern atomic_t acq_running;
extern atomic_t acq_trig_gen;     /* bumped by set_trigger: re-arm with the new settings */
extern atomic_t acq_started;      /* captures begun */
extern atomic_t acq_mean;         /* meter reading: frames hold means */
extern atomic_t acq_state;        /* enum scope_status while running */
extern atomic_t acq_idle_state;   /* acq_state once a capture has waited a refresh without an edge */
extern struct k_sem acq_go;
extern struct k_mutex acq_hw;     /* the capture hardware: per capture for the acq thread, the whole run for cal */
extern const struct acq_backend *acq_be;   /* last picked; NULL until the first capture */
extern struct scope_frame acq_latest;
extern const struct acq_backend acq_aw2;

#define WAIT_POLL_MS SCOPE_ACQ_POLL_MS
#define AUTO_MIN_MS 50   /* AUTO force delay floor: a slow edge still wins; the frame rate of an untriggered DC input */

#define AW2_DUAL_CH1_PAR SCOPE_DUAL_CH1_PAR
/* Dual: stream bytes per channel the frame can use. The ring has depth / 2 per channel; 4 ring bytes of window alignment slack. */
#define AW2_DUAL_USABLE (((FPGA_RING_DEPTH / 2u - 4u) / FPGA_CAPTURE_DEPTH) * FPGA_CAPTURE_DEPTH)

/* Ring decimation and ring bytes per frame byte for timebase tb. Frame = 256 bytes around the trigger.
 * Fast steps (old decim < MINMAX_DECIM) and digital mode: one ring byte per frame byte. Else the deepest ring that
 * covers the screen at the lowest decim; k ring bytes per frame byte, (min, max) of 2k bytes per frame byte pair. */
struct aw2_plan {
	uint8_t decim;   /* FPGA_REG_DECIM n */
	uint8_t k;
	uint8_t deff;    /* log2 decimation of the time per channel byte: a2k_sample_s(deff); = decim except dual SAMPLE (decim + 1) */
	bool    mm;      /* dual only: MINMAX ring */
};

/* Capture mode from the channel switches: both on = dual (each ADC half its own channel), else one channel through
 * both halves (FAST route). A one-channel setting with CH1 off captures CH2. */
struct acq_mode {
	bool dual;
	unsigned int ch;   /* single: the channel captured */
};

/* Digital thresholds as registers: the Schmitt is level +- hyst, so level = mid and hyst = half the span (raw ADC codes of the source channel). */
struct dig_th {
	uint8_t hi, lo;
};

/* One frame from the ring, chunk by chunk (RAM holds a chunk and the frame, never the ring). */
struct aw2_stream {
	struct a2k_reduce red;
	struct a2k_il_acc acc;
	uint32_t idx;      /* ring index of the next byte */
	uint16_t depth;
	struct a2k_adc_b odd;   /* ADC B's trim: decim 0, k > 1 on the odd ring bytes; MINMAX on both parities (below) */
	bool    odd_on;
	bool    mm_on;     /* MINMAX ring: even address = min, odd = max over both ADCs */
	bool    acc_on;
};

/* Dual: ring bytes alternate CH1 / CH2 (one pair per window at 125 MSa/s >> n; MINMAX: (min, min), (max, max) entries).
 * Each channel's bytes (one ring parity) are the same stream a single channel's ring gives, reduced the same way. */
struct dual_stream {
	struct a2k_reduce red[2];   /* by ring byte parity */
	struct a2k_adc_b b1;        /* CH1 sits on ADC B: its calibrated trim onto A (the single-channel cal's reference) */
};

/* Per-capture time split, last frame (shell `acq_perf`). */
struct acq_perf {
	uint32_t arm_us, read_us, proc_us, n;
};
extern struct acq_perf acq_perf;
extern uint8_t acq_chunk[FPGA_MAX_BURST];
extern struct il_state acq_il[2][10];   /* per channel and range */
extern int acq_hpos_applied;   /* placement of the newest capture, 1/SCOPE_HPOS_UNIT div */

/* scope_acq_plan.c */
struct aw2_plan aw2_plan_for(uint8_t tb, bool dig);
struct aw2_plan aw2_plan_dual(uint8_t tb);
struct aw2_plan aw2_plan_dual_dig(uint8_t tb);
struct aw2_plan aw2_plan_cur(uint8_t tb, bool dig);
struct acq_mode acq_mode_of(const struct scope_cfg *c);
struct acq_mode acq_mode_now(void);
bool aw2_dig(void);
bool acq_dig_fits(uint8_t shift);
uint8_t acq_place_trigger(int hpos, uint8_t tb, float ts, unsigned int rb, unsigned int slack);
void acq_sweep_apply(struct fpga_trigger *t, const struct scope_frame *f);
void aw2_trig_plan(struct fpga_trigger *trig, struct aw2_plan pl, bool dig, unsigned int idx);

/* scope_acq_hw.c */
int acq_capture(const struct fpga_trigger *t, atomic_val_t gen, uint16_t *wp, bool *forced);
int acq_fast_route(int ch);   /* ch 0/1: that channel to both ADC halves; ch < 0: dual */

/* scope_acq_sync.c: settle tracking and the offset DAC / relay sync */
void acq_afe_sync(void);
int64_t acq_fresh_limit_ms(const struct acq_backend *be);
bool acq_pos_wait(const struct acq_backend *be);
void acq_pos_mark(uint32_t start);   /* start: the capture about to begin; flags it when the DAC is still settling */
void acq_settle_armed(atomic_val_t gen, uint32_t awg_gen, uint8_t tb);
void acq_settle_done(atomic_val_t gen, uint32_t awg_gen, uint8_t tb);

/* scope_acq_stream.c */
void acq_minmax_order(uint8_t *s, size_t n);
void acq_il_acc_finish(const struct a2k_il_acc *a, struct il_state *st, const struct a2k_adc_b *cal);
void aw2_chunk(uint8_t *t, size_t n, void *ctx);
void acq_dual_chunk(uint8_t *t, size_t n, void *ctx);
int acq_dig_thresholds(struct scope_frame *f, struct fpga_trigger *t, struct dig_th *th);
int aw2_capture_dig(struct scope_frame *f, uint8_t *dst, uint8_t *dst2, uint16_t oldest, unsigned tw, unsigned lw, uint16_t depth, uint8_t decim, uint8_t *chunk,
		    uint8_t hi, uint8_t lo);
void acq_ring_init(void);
bool acq_ring_pending(void);   /* a :WAV:MODE RAW reader has asked: the next plans fill the whole ring */
bool acq_ring_wanted(const struct scope_frame *f);   /* a :WAV:MODE RAW reader wants this capture's ring */
void acq_ring_serve(uint16_t oldest, uint16_t depth, bool dig, uint8_t *chunk);

/* scope_acq_roll.c */
#define ROLL_OVERHEAD_US 3000u   /* arm writes + one poll + page read; the capture itself is n * ROLL_SAMPLE_US */
#define ROLL_SAMPLE_US 131u      /* sample period << ROLL_DECIM */
float roll_point_s(uint8_t tb);
uint16_t roll_points(uint8_t tb, bool dual);
int aw2_roll(struct scope_frame *f, atomic_val_t gen, bool dual, unsigned int ch);

/* scope_acq_conv.c */
void acq_trim_set(bool off);   /* shell `adcab trim off`: bench A/B against the uncalibrated per-capture balance */

#endif /* SCOPE_ACQ_PRIV_H */
