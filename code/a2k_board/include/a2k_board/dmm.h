#ifndef A2K_BOARD_DMM_H
#define A2K_BOARD_DMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/sys/util.h>
#include "a2k_board/drv.h"
#include "a2k/dsp/fs9721.h"

struct dmm_stats {
	uint32_t frames_ok;
	uint32_t frames_bad_seq;  /* resync events: a byte arrived out of sequence */
};

int dmm_init(void);
/* Front end (hardware builds): 74HC595 register n (0, 1) write/shadow; DC volts setup. */
void dmm_sr_write(unsigned int n, uint8_t v);
uint8_t dmm_sr_get(unsigned int n);
void dmm_dc_volts(void);

/* Meter function requests run on the system workqueue (stock sequences take 0.2-1 s).
 * The meter only auto-ranges; HOLD/REL are software (no 595 lines, awto-2000#240). */
enum dmm_func {
	DMM_FN_DCV, DMM_FN_ACV, DMM_FN_MV, DMM_FN_OHM, DMM_FN_CONT, DMM_FN_DIODE, DMM_FN_CAP,
	DMM_FN_DCA, DMM_FN_ACA, DMM_FN_DCMA, DMM_FN_ACMA, DMM_FN_COUNT,
};
int dmm_func_set(enum dmm_func f);
enum dmm_func dmm_func_get(void);   /* last requested */
int dmm_switch_wait(void);          /* until a function switch (guard, sequence, settled readings) ends; -ETIMEDOUT */
bool dmm_settling(void);            /* a switch runs or its readings have not settled */
bool dmm_func_supported(enum dmm_func f);
const char *dmm_func_name(enum dmm_func f);

/* Current functions (A, mA) are refused while more than DMM_GUARD_MV is on the terminals
 * (awto-2000#256). The check is asynchronous: dmm_func_set() returns 0, the refusal shows up in
 * dmm_guard_refusals(). */
#define DMM_GUARD_MV 1000
static inline bool dmm_func_is_current(enum dmm_func f) { return f >= DMM_FN_DCA && f < DMM_FN_COUNT; }
bool dmm_is_current_mode(void);   /* function applied to the meter, not merely requested */
/* Refusals so far; *mv = measured millivolts (magnitude), -1 = overload or no reading. */
uint32_t dmm_guard_refusals(int32_t *mv);

const a2k_drv_t *dmm_status(void);

/* Newest complete frame decoded. Returns 0, -EAGAIN (no frame yet) or the decode result:
 * -EOVERFLOW for DMM_OVERLOAD, -EBADMSG for DMM_INVALID. *seq gets the frame number. */
int dmm_reading_get(struct dmm_reading *out, uint32_t *seq);
/* dmm_reading_get for users: -ETIMEDOUT when the newest frame is older than the meter's slowest frame gap (no live reading),
 * -ESTALE while a function switch is running or the frame's unit/mode is not the selected function. */
int dmm_reading_fresh(struct dmm_reading *out, uint32_t *seq);
/* Raw low nibbles of the newest frame. */
int dmm_frame_get(uint8_t out[DMM_FRAME_LEN]);
void dmm_stats_get(struct dmm_stats *out);


#endif /* A2K_BOARD_DMM_H */
