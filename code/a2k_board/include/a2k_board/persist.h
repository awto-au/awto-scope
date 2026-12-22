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
#define PERSIST_VER_SCOPE  3
#define PERSIST_VER_AWG    2
#define PERSIST_VER_DMM    1
#define PERSIST_VER_SET    4

#define PERSIST_STEPS   10   /* V/div steps per channel, as the stock cal */
#define PERSIST_DMM_FN  11   /* DMM_FN_COUNT, asserted in persist.c */

/* Conditions of the run that produced a cal record (awto-2000#246). 0 / INT16_MIN = unknown. */
struct persist_cal_cond {
	uint32_t unix_s;       /* host-supplied wall time; no RTC on the unit */
	uint32_t seq;          /* cal runs since the last compact */
	int16_t  temp_c10;     /* MCU die temperature, 0.1 C */
	uint16_t vbat_mv;
} __packed;

/* Scope cal per channel and V/div step, reference = the built-in DMM through the AWG. */
struct persist_cal_scope {
	uint8_t  ver, valid;
	uint8_t  ch_mask;                      /* bit n: channel n calibrated */
	uint8_t  spare;
	struct persist_cal_cond cond;
	uint16_t dac[2][PERSIST_STEPS];        /* offset PWM word that puts 0 V at code 128; 0 = not set */
	int16_t  offset[2][PERSIST_STEPS];     /* residual at 0 V after gain, 1/16 code (A2K_METER_ZERO_Q) */
	uint16_t gain_q15[2][PERSIST_STEPS];   /* 0x8000 = 1.0; 0 = not set */
	/* ADC B (odd ring bytes) onto ADC A (even) with both on the channel, a2k_adc_b (awto-2000#318, #340). */
	uint16_t b_gain_q15[2][PERSIST_STEPS]; /* 0x8000 = equal to A; 0 = not set */
	int16_t  b_add[2][PERSIST_STEPS];      /* 1/16 code, raw A scale, at 0 V */
} __packed;

/* AWG: output volts = gain * requested + offset. */
struct persist_cal_awg {
	uint8_t  ver, valid;
	uint16_t gain_q15;                     /* 0x8000 = 1.0 */
	int32_t  offset_uv;
	struct persist_cal_cond cond;
} __packed;

struct persist_cal_dmm {
	uint8_t ver, valid;
	struct { int32_t offset_u; int32_t gain_ppm; } fn[PERSIST_DMM_FN];   /* offset in 1e-6 base units */
} __packed;

/* System menu settings. Zero bytes are the defaults, so an empty blob is valid. */
struct persist_sys {
	uint8_t backlight;       /* 1..10; 0 = 10 */
	uint8_t dim;             /* 0 = never, 1..4 = 30/60/90/120 s */
	uint8_t auto_off;        /* 0 = never, 1..4 = 5/10/20/30 min */
	uint8_t key_sound_off;   /* 1 = key click off */
} __packed;
#define PERSIST_BACKLIGHT_MAX 10

/* Last scope setup, written by the scope screen through persist_scope_set(). */
struct persist_scope_settings {
	uint8_t valid;           /* 0 = never saved: keep the caller's defaults */
	uint8_t tb;              /* a2k_tb_ns index */
	uint8_t trig_level;      /* ADC code */
	uint8_t trig_edge;       /* FPGA_EDGE_* */
	uint8_t trig_mode;       /* caller-defined (auto / normal / single) */
	uint8_t trig_src;        /* caller-defined */
	int16_t hpos;            /* caller-defined horizontal position */
	uint8_t ch_flags[2];     /* bit0 on, bit1 invert; ch 0 bit2: digital mode */
	uint8_t ch_probe[2];     /* enum scope_probe */
	int16_t ch_vpos[2];      /* codes */
	uint8_t dig_family;      /* enum scope_dig_family */
	int16_t dig_lo_mv, dig_hi_mv;   /* Custom digital thresholds */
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
	struct persist_sys sys;
	struct persist_scope_settings scope;
} __packed;

/* boot_to: which screen follows the splash (awto-2000#255). Zero is the default. */
#define PERSIST_BOOT_COMBINED 0
#define PERSIST_BOOT_LAST     1
#define PERSIST_MODE_COMBINED 0
#define PERSIST_MODE_SCOPE    1
#define PERSIST_MODE_AWG      2
#define PERSIST_MODE_DMM      3

/* After fpga_init: read-only scan + load. Never writes. */
int persist_init(void);

/* Apply loaded settings to the drivers. Call once, after all drivers are up and before arming. */
void persist_apply_settings(void);

/* USB mode (0 SCPI + shell, 1 Hantek): own UFM record, written at once, read at boot; applies at the next boot. */
uint8_t persist_usb_mode_get(void);
int persist_usb_mode_set(uint8_t mode);

/* A record owned elsewhere that persist_compact() must carry over: fill *out, false = none. */
void persist_register_blob(bool (*get)(struct ufm_blob *out));

/* Allow writes. Call once boot has finished. */
void persist_arm(void);

/* Setting changed: save ~5 s after the last call. Ignored until armed. */
void persist_settings_touch(void);

/* System settings: the live copy (read often, do not cache); set saves ~5 s later. */
const struct persist_sys *persist_sys_get(void);
void persist_sys_set(const struct persist_sys *s);
/* Backlight level 1..10 with the zero default applied. */
static inline uint8_t persist_sys_backlight(const struct persist_sys *s)
{
	return s->backlight ? s->backlight : PERSIST_BACKLIGHT_MAX;
}
/* Seconds for the dim / auto-off index; 0 = never. */
static inline uint32_t persist_sys_dim_s(const struct persist_sys *s)
{
	return s->dim ? 30u * s->dim : 0;
}
static inline uint32_t persist_sys_off_s(const struct persist_sys *s)
{
	static const uint8_t min[] = { 0, 5, 10, 20, 30 };

	return s->auto_off < sizeof(min) ? 60u * min[s->auto_off] : 0;
}

/* Scope setup (timebase, trigger): false = nothing saved yet. set() marks it valid, saved ~5 s later. */
bool persist_scope_get(struct persist_scope_settings *out);
void persist_scope_set(const struct persist_scope_settings *in);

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

/* Run from a periodic loop (period bound: code-facts-board.md): saves a debounced settings change. */
void persist_poll(void);
/* Result of the last background settings save: 0, or the error (settings not stored). */
int persist_save_error(void);

/* Live cal copies; edit, set .valid = 1, then persist_cal_save(id). */
struct persist_cal_scope *persist_cal_scope(void);
struct persist_cal_awg   *persist_cal_awg(void);
struct persist_cal_dmm   *persist_cal_dmm(void);

/* Valid cal record covering this scope channel / the AWG; false = values run on nominal gain and offsets (uncal). */
#ifdef CONFIG_AW2_UFM
static inline bool persist_cal_scope_ok(unsigned int ch)
{
	const struct persist_cal_scope *c = persist_cal_scope();

	return c->valid && ch < 2 && (c->ch_mask & (1u << ch));
}
static inline bool persist_cal_awg_ok(void) { return persist_cal_awg()->valid && persist_cal_awg()->gain_q15; }
#else
static inline bool persist_cal_scope_ok(unsigned int ch) { (void)ch; return false; }
static inline bool persist_cal_awg_ok(void) { return false; }
#endif

/* Explicit request only: UFM_ID_CAL_SCOPE / _AWG / _DMM. */
int persist_cal_save(uint8_t id);

/* Explicit request only. Erases the whole UFM (see ufm.h). */
int persist_compact(void);

#endif /* A2K_BOARD_PERSIST_H */
