#ifndef SCOPE_CFG_H
#define SCOPE_CFG_H

/* Scope settings that are not trigger level / edge / timebase (those stay in scope_acq.h).
 * Setters are thread safe and take effect from the next capture or redraw; getters copy. */
#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/fpga.h"

#define SCOPE_CHANNELS   2
#define SCOPE_VDIV_STEPS 10   /* 10 mV .. 10 V, the OEM steps */
#define SCOPE_VPOS_MAX   100  /* codes: +-4 div */
#define SCOPE_HPOS_MAX   250  /* 1/50 div: +-5 div */
#define SCOPE_HPOS_UNIT  50

enum scope_coupling { SCOPE_CPL_AC, SCOPE_CPL_DC, SCOPE_CPL_GND, SCOPE_CPL_COUNT };
enum scope_sweep { SCOPE_SWEEP_AUTO, SCOPE_SWEEP_NORMAL, SCOPE_SWEEP_SINGLE, SCOPE_SWEEP_COUNT };
enum scope_disp { SCOPE_DISP_YT, SCOPE_DISP_XY };
/* Digital-mode thresholds: logic family presets (low / high input volts), CUSTOM = dig_lo_mv / dig_hi_mv. */
enum scope_dig_family { SCOPE_DIG_1V8, SCOPE_DIG_3V3, SCOPE_DIG_5V, SCOPE_DIG_12V, SCOPE_DIG_CUSTOM, SCOPE_DIG_COUNT };
enum scope_probe { SCOPE_PROBE_1X, SCOPE_PROBE_10X, SCOPE_PROBE_100X, SCOPE_PROBE_1000X, SCOPE_PROBE_COUNT };

struct scope_ch_cfg {
	bool    on;
	bool    bw_limit;
	bool    invert;       /* applied to the captured data: measurements follow */
	uint8_t vdiv;         /* 0..SCOPE_VDIV_STEPS-1 */
	uint8_t coupling;     /* enum scope_coupling */
	uint8_t probe;        /* enum scope_probe: display scaling only */
	int16_t vpos;         /* codes, + = up; display shift only */
};

struct scope_cfg {
	struct scope_ch_cfg ch[SCOPE_CHANNELS];
	uint8_t trig_src;     /* 0 CH1, 1 CH2 */
	uint8_t sweep;        /* enum scope_sweep */
	uint8_t disp;         /* enum scope_disp */
	uint8_t dig_family;   /* enum scope_dig_family */
	int16_t dig_lo_mv, dig_hi_mv;   /* CUSTOM thresholds, volts at the input in mV */
	bool    digital;      /* acquire as 2-level run-length words (fpga_digital_wanted); the getter reads the live flag */
	int16_t hpos;         /* trigger point delay, 1/SCOPE_HPOS_UNIT div, + = trigger moves left */
};

/* Whole scope state, for save / recall and presets. */
struct scope_setup {
	struct scope_cfg cfg;
	uint8_t level;        /* trigger level, raw ADC code */
	uint8_t edge;         /* FPGA_EDGE_* */
	uint8_t tb;           /* a2k_tb_ns index */
};

uint16_t scope_vdiv_mv(unsigned int step);
/* Smallest step whose mv >= mv (largest if above all). */
unsigned int scope_vdiv_step_ceil(uint32_t mv);
unsigned int scope_probe_x(unsigned int probe);   /* 1, 10, 100, 1000 */
const char *scope_coupling_name(unsigned int c);
const char *scope_sweep_name(unsigned int s);

void scope_cfg_get(struct scope_cfg *out);
void scope_cfg_set(const struct scope_cfg *in);
void scope_cfg_defaults(struct scope_cfg *out);
/* Bumped by every change; lets a screen redraw while stopped. */
uint32_t scope_cfg_gen(void);
/* Re-apply the front end and positions at the next capture (after an FPGA reload). */
void scope_cfg_touch(void);

void scope_ch_set_on(unsigned int ch, bool on);
void scope_ch_set_vdiv(unsigned int ch, unsigned int step);
void scope_ch_set_coupling(unsigned int ch, unsigned int cpl);
void scope_ch_set_bw_limit(unsigned int ch, bool on);
void scope_ch_set_probe(unsigned int ch, unsigned int probe);
void scope_ch_set_invert(unsigned int ch, bool on);
void scope_ch_set_vpos(unsigned int ch, int vpos);
/* Front end the capture thread applies for ch. */
void scope_cfg_afe(unsigned int ch, struct fpga_afe *afe);

void scope_set_trig_src(unsigned int ch);
void scope_set_sweep(unsigned int sweep);
void scope_set_disp(unsigned int disp);
void scope_set_hpos(int hpos);
void scope_set_digital(bool on);
/* Digital thresholds of the setting (low, high mV). */
void scope_dig_mv(const struct scope_cfg *c, int *lo_mv, int *hi_mv);
const char *scope_dig_family_name(unsigned int fam);
/* A family also sets both channels' V/div so the family's supply level fits the +-4 div window. */
void scope_set_dig_family(unsigned int fam);
void scope_set_dig_custom(int lo_mv, int hi_mv);

/* Whole setup in one go: this module plus scope_acq trigger level / edge / timebase. */
void scope_setup_get(struct scope_setup *out);
void scope_setup_apply(const struct scope_setup *in);
void scope_setup_default(struct scope_setup *out);

/* Timebase and trigger across power cycles: touch after any change (saved ~5 s later), restore once at boot. */
void scope_persist_touch(void);
void scope_persist_restore(void);

#endif /* SCOPE_CFG_H */
