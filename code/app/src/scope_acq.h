#ifndef SCOPE_ACQ_H
#define SCOPE_ACQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "a2k_board/fpga.h"

/* Trigger sits at this index of a frame at horizontal position 0: the screen centre. */
#define SCOPE_ACQ_TRIG_INDEX ((int)(FPGA_CAPTURE_DEPTH / 2))
#define SCOPE_ACQ_TRIG_MIN   8     /* trigger index range under horizontal position */
#define SCOPE_ACQ_TRIG_MAX   248

/* Trigger level range: level +/- hysteresis must stay inside the 8-bit ADC code range. */
#define SCOPE_ACQ_HYST      8u
#define SCOPE_ACQ_MINMAX_DECIM 2   /* aw2 decim at and above: min/max per window, not subsampled A (no aliasing) */
#define SCOPE_ACQ_DIG_POST_WORDS 32   /* aw2 digital mode: run-length words kept after the trigger word */
#define SCOPE_ACQ_DIG_PRE_WORDS 128   /* ... and required before it (edge words; flat stretches add their cap-length words) */
#define SCOPE_ACQ_DIG_SLOW_PRE_WORDS 8   /* ... on slow-timebase screens (image >= 9) */
#define DIG_SHIFT_MAX 26   /* base sample << 26 per column; the slowest timebase needs 24 */
#define SCOPE_ACQ_LEVEL_MIN SCOPE_ACQ_HYST
#define SCOPE_ACQ_LEVEL_MAX (255u - SCOPE_ACQ_HYST)

/* Ring slice (byte parity) of CH1 in dual mode; CH2 is the other. awto-2000#338 */
#define SCOPE_DUAL_CH1_PAR 1u

struct scope_frame {
	uint32_t seq;                          /* increments per completed capture */
	uint32_t start;                        /* capture-start count when this one began */
	uint8_t  level;                        /* trigger level used */
	uint8_t  edge;                         /* FPGA_EDGE_* used */
	uint8_t  tb;                           /* timebase step used (a2k_tb_ns index) */
	uint8_t  decim;                        /* log2 decimation used (aw2 gateware; 0 on V07) */
	uint8_t  trig_idx;                     /* index of the trigger sample, as placed by the capture (horizontal position, clamped to the ring) */
	uint8_t  have;                         /* bit n: channel n's samples were captured (the others are not data) */
	uint8_t  valid_from;                   /* roll: s[] / s2[] hold real points from this index on (history still filling) */
	uint8_t  sweep;                        /* enum scope_sweep used */
	uint8_t  src;                          /* trigger source channel used */
	bool     roll;                         /* roll mode: s[] is a scrolling history, newest last */
	bool     pairs;                        /* s[] holds (min, max) byte pairs (aw2 ring frames at decim >= 1) */
	bool     triggered;                    /* a trigger event ended the capture (V07 STATUS b0); AUTO timeout = false */
	bool     force;                        /* forced trigger requested for this capture */
	bool     src_off;                      /* trigger source channel is off: no triggering */
	bool     roll_primed;                  /* backend state: s[] already holds roll history */
	int16_t  vpos[2];                      /* position codes the offset DAC applied (0 = view shift) */
	uint16_t mv_per_div;                   /* CH1 V/div used */
	uint16_t mv_per_div2;                  /* CH2 V/div used; 0 = no CH2 data in s2 */
	uint16_t gain;                         /* Q15 stock gain already applied to s[] */
	uint16_t gain2;                        /* same for s2[] */
	float    ts;                           /* seconds per sample */
	float    ring_ts;                      /* aw2 gateware: seconds per ring byte (:WAV:MODE RAW); 0 = no ring */
	uint8_t  ring_stride;                  /* ring bytes per sample of one channel: 2 = analog dual (CH1 odd, CH2 even bytes) */
	uint8_t  s[FPGA_CAPTURE_DEPTH];        /* CH1, oldest first, trigger at SCOPE_ACQ_TRIG_INDEX */
	uint8_t  s2[FPGA_CAPTURE_DEPTH];       /* CH2, same time base; valid if mv_per_div2 */
};

/* The channel the trigger acts on: the trigger source setting with both channels on; the one channel on otherwise (stock). */
unsigned int scope_acq_trig_src(void);

static inline bool scope_frame_has(const struct scope_frame *f, unsigned int ch)
{
	return ch < 2 && (f->have >> ch & 1u) != 0;
}

/* Horizontal position the newest capture applied, in 1/SCOPE_HPOS_UNIT div (+ = trigger left of centre); the
 * requested position where it can't be (ring too short at this timebase) differs. 0 before the first capture. */
int scope_acq_hpos_applied(void);
/* Positions the ring can place at the current timebase and channel mode, 1/SCOPE_HPOS_UNIT div (0..0: none: roll, digital). */
void scope_acq_hpos_range(int *lo, int *hi);
/* The set horizontal position limited to that range: what the next capture places. */
int scope_acq_hpos_effective(void);

/* Run captures, one per consumed frame, until stopped (the scope screen owns this). */
void scope_acq_start(void);
void scope_acq_stop(void);
bool scope_acq_running(void);
/* Applies from the next capture; level is clamped to SCOPE_ACQ_LEVEL_MIN..MAX. */
void scope_acq_set_trigger(uint8_t level, uint8_t edge);
void scope_acq_get_trigger(uint8_t *level, uint8_t *edge);
#define SCOPE_ACQ_TB_DEFAULT 7   /* a2k_tb_ns index: the 1e-6 s/div step */
/* Timebase step (a2k_tb_ns index); applies from the next capture, clamped to the table. */
void scope_acq_set_timebase(uint8_t tb);
uint8_t scope_acq_get_timebase(void);
/* Frames carry means instead of (min, max) pairs while on (the meter's DC and RMS readings): re-arms on change. */
void scope_acq_set_mean_mode(bool on);
/* Q15 gain (stock volt-cal) for CH1 at the current V/div; A2K_CAL_UNITY if none.
 * Frame samples are already corrected; trigger codes are raw: a2k_cal_fwd/inv with this. */
uint16_t scope_acq_gain(void);
/* Same for channel 0 / 1 (CH2 exists on the V07 backend only). */
uint16_t scope_acq_gain_ch(unsigned int ch);
/* Copy the newest frame if it is newer than *seen; returns true and updates *seen. */
bool scope_acq_latest(struct scope_frame *out, uint32_t *seen);
/* a2k_meas_all over n bytes of channel ch from byte i0; pair frames take the envelope path (even i0, n). */
struct a2k_meas_all;

/* Full-depth ring of the next capture (aw2 gateware, scope running), oldest byte first (whole ring freshly written), fn(chunk, n, ctx) per page-bounded
 * chunk on the caller's thread; the chunk is valid until fn returns. Cal gain, invert and GND as in the frame; digital
 * mode streams the run-length words. Returns the ring depth streamed (the trigger sits at depth / 2), or < 0:
 * -ENOTSUP (no aw2 ring), -ETIMEDOUT (no capture), -EIO (stream broke off after fn calls). */
typedef void (*scope_ring_fn)(const uint8_t *chunk, size_t n, void *ctx);
int scope_acq_ring(scope_ring_fn fn, void *ctx);
/* Ring address parity of byte 0 of the last ring streamed (valid inside fn and after): 0 = ADC A, 1 = ADC B. */
unsigned int scope_acq_ring_first_par(void);
void scope_frame_meas(const struct scope_frame *f, unsigned int ch, unsigned int i0, unsigned int n, struct a2k_meas_all *out);
/* A frame whose capture started after this call (current settings); stopped: the newest.
 * Falls back to the newest on timeout. Returns false if there has been no capture. */
bool scope_acq_fresh(struct scope_frame *out);
/* The next frame after *seen (a consumer reading consecutive frames: one capture each, not two as scope_acq_fresh);
 * false after the scope_acq_fresh bound or when stopped. */
bool scope_acq_next(struct scope_frame *out, uint32_t *seen);
/* The newest frame; after a position change (offset DAC) it waits for the settle (FPGA_OFFSET_SETTLE_MS) and returns a frame that began
 * after it. The display uses scope_acq_latest and never waits. Returns false if there has been no capture (awto-2000#319). */
bool scope_acq_latest_clean(struct scope_frame *out);
/* Until no change (front end, timebase, AWG, offset DAC position) is waiting to be captured and settled (awto-2000#303);
 * 0 at once if the scope is stopped. -ETIMEDOUT after the same bound as scope_acq_fresh. */
int scope_acq_settle_wait(void);

/* Calibration capture path (awto-2000#246): the cal thread takes the capture hardware (acquisition stops), then each
 * scope_acq_cal_capture() is an immediate forced capture at 250 MSa/s that reads only the newest n ring bytes (n <= 1024).
 * Means are raw ADC codes (no cal gain, invert or GND); a = even ring bytes (the interleave reference), b = odd.
 * -ERANGE if a byte clipped (means still set). CH2 routes through both halves (FAST_CH2). In scope_acq_cal_mode(true) (dual) each channel
 * is its own ADC half and both means are that half's bytes. cal_end releases the hardware; restart with scope_acq_start. */
int scope_acq_cal_begin(void);
void scope_acq_cal_mode(bool dual);   /* after cal_begin (which selects single); needs the dual image, else stays single */
bool scope_acq_cal_dual(void);
void scope_acq_cal_end(void);
int scope_acq_cal_capture(unsigned int ch, unsigned int n, float *mean_a, float *mean_b);

/* true while a change is not yet captured and settled (Normal armed and waiting counts as settled) */
bool scope_acq_settling(void);

/* Stops the run and makes f the newest frame (stored waveform recall). */
void scope_acq_inject(const struct scope_frame *f);

/* Re-arm with the current settings (scope_cfg setters call this). */
void scope_acq_kick(void);
/* Captures begun so far: a frame whose start is above this was captured after the call. */
uint32_t scope_acq_started(void);
/* Next capture completes without a trigger event (stock FORCE); applies once. */
void scope_acq_force(void);
/* Trigger level to the middle of the source channel's newest frame; false if there is none. */
bool scope_acq_trigger_50(void);
/* Same from a given frame (a fresh capture, not the newest one that may predate a setting change). */
bool scope_acq_trigger_50_of(const struct scope_frame *f);

/* Position codes the display still has to apply: 0 where the offset DAC moves the data (a unit with a scope cal),
 * else vpos (view shift). */
int scope_acq_vpos_view(int vpos);
/* Position codes the offset DAC applies to channel ch's data (0 when the display shifts instead). */
int scope_acq_vpos_dac(unsigned int ch);
/* Trigger level in volts as shown (probe applied) <-> ADC code of the trigger source at its applied relays, gain and position.
 * level_from_volts: -ERANGE when the code is outside SCOPE_ACQ_LEVEL_MIN..MAX. */
int scope_acq_level_from_volts(float volts, uint8_t *code);
float scope_acq_level_to_volts(uint8_t code);
/* True once the relays and position of the newest scope_cfg are applied (a stopped scope applies at its next start). */
bool scope_acq_cfg_applied(void);
/* Offset DAC word for position vpos (codes, + = up) at the range; false without a zero word for the channel. */
bool scope_acq_vpos_word(unsigned int ch, int vpos, uint16_t mv_per_div, bool invert, uint16_t *word);

enum scope_status { SCOPE_ST_STOP, SCOPE_ST_AUTO, SCOPE_ST_WAIT, SCOPE_ST_TRIGD, SCOPE_ST_ROLL };
enum scope_status scope_acq_status(void);
const char *scope_status_name(enum scope_status st);

#endif /* SCOPE_ACQ_H */
