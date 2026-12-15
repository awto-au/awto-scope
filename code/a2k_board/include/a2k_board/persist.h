#ifndef A2K_BOARD_PERSIST_H
#define A2K_BOARD_PERSIST_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/ufm.h"
#include "a2k/dsp/cal.h"

/*
 * aw2-owned cal + settings in the UFM log (awto-2000#248). Stock's pages 0..47 are never touched.
 * Each blob carries its own version byte; a mismatch loads defaults and keeps the stored record.
 */
#define PERSIST_VER_SCOPE  1
#define PERSIST_VER_AWG    1
#define PERSIST_VER_DMM    1
#define PERSIST_VER_SET    2

#define PERSIST_STEPS   10   /* V/div steps per channel, as the stock cal */
#define PERSIST_DMM_FN  11   /* DMM_FN_COUNT, asserted in persist.c */

struct persist_cal_scope {
	uint8_t  ver, valid;
	int16_t  offset[2][PERSIST_STEPS];     /* offset DAC trim, codes */
	uint16_t gain_q15[2][PERSIST_STEPS];   /* 0x8000 = 1.0 */
} __packed;

struct persist_cal_awg {
	uint8_t  ver, valid;
	int16_t  offset;                       /* codes added to the REG1e zero */
	uint16_t gain_q15;                     /* 0x8000 = 1.0 */
} __packed;

struct persist_cal_dmm {
	uint8_t ver, valid;
	struct { int32_t offset_u; int32_t gain_ppm; } fn[PERSIST_DMM_FN];   /* offset in 1e-6 base units */
} __packed;

/* mv_per_div == 0: channel not set. */
struct persist_settings {
	uint8_t  ver;
	uint8_t  dmm_func;
	uint8_t  afe_flags[2];                 /* bit0 dc, bit1 bw_limit, bit2 gnd */
	uint16_t afe_mv[2];
	uint32_t awg_hz;
	uint8_t  boot_to;                      /* PERSIST_BOOT_*; 0 = default */
	uint8_t  last_mode;                    /* PERSIST_MODE_*: screen in use at the last change */
} __packed;

/* boot_to: which screen follows the splash (awto-2000#255). Zero is the default. */
#define PERSIST_BOOT_COMBINED 0
#define PERSIST_BOOT_LAST     1
#define PERSIST_MODE_COMBINED 0
#define PERSIST_MODE_SCOPE    1
#define PERSIST_MODE_AWG      2
#define PERSIST_MODE_DMM      3

/* After calibration_init (stock backup) and fpga_init: read-only scan + load. Never writes. */
int persist_init(void);

/* Stock volt-cal gains read from UFM pages 31..41 (read-only); NULL if the stock image has
 * no valid volt block (flags at 0x1f8 / 0x2f4 != 1): callers use unity. */
const struct a2k_cal *persist_stock_cal(void);

/* Stock AWG cal factor and offset trim from UFM (flag 0x29C == 1); false = absent, use 1 and 0. */
bool persist_stock_awg_cal(float *cal, float *trim);

/* Apply loaded settings to the drivers. Call once, after all drivers are up and before arming. */
void persist_apply_settings(void);

/* Allow writes. Call once boot has finished. */
void persist_arm(void);

/* Setting changed: save ~5 s after the last call. Ignored until armed. */
void persist_settings_touch(void);

#if defined(CONFIG_AW2_UFM)
uint8_t persist_boot_get(void);
void persist_boot_set(uint8_t boot_to);      /* saved ~5 s later */
uint8_t persist_last_mode_get(void);
void persist_last_mode_set(uint8_t mode);    /* saved ~5 s later */
#else
static inline uint8_t persist_boot_get(void) { return PERSIST_BOOT_COMBINED; }
static inline void persist_boot_set(uint8_t b) { (void)b; }
static inline uint8_t persist_last_mode_get(void) { return PERSIST_MODE_COMBINED; }
static inline void persist_last_mode_set(uint8_t m) { (void)m; }
#endif

/* Run from a periodic loop (<= 100 ms): saves a debounced settings change. */
void persist_poll(void);

/* Live cal copies; edit, set .valid = 1, then persist_cal_save(id). */
struct persist_cal_scope *persist_cal_scope(void);
struct persist_cal_awg   *persist_cal_awg(void);
struct persist_cal_dmm   *persist_cal_dmm(void);

/* Explicit request only: UFM_ID_CAL_SCOPE / _AWG / _DMM. */
int persist_cal_save(uint8_t id);

/* Explicit request only; scratch holds UFM_STOCK_BYTES. Erases the whole UFM (see ufm.h). */
int persist_compact(uint8_t *scratch);

#endif /* A2K_BOARD_PERSIST_H */
