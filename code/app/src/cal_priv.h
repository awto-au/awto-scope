#ifndef CAL_PRIV_H
#define CAL_PRIV_H

/* Calibration units shared by cal_run.c, cal_stage.c, cal_verify.c, cal_text.c and cal_shell.c. */
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include "a2k/dsp/cal.h"
#include "a2k/dsp/meter.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/awg.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "scope_acq.h"
#include "scope_cfg.h"

/* ---- timing constants (what is waited for, where the value comes from, multiplier, expiry) ---- */

/* DMM frame period ~4 frames/s (dmm.c FRAME_MS). Frame 1 after an input change may straddle it, frame 2 is whole. */
#define DMM_FRAME_MS      250
#define DMM_POLL_MS       50      /* poll step, not a timeout */
#define DMM_SKIP_FRAMES   1       /* frames dropped after an AWG change; the next one is read */
/* Frame 1 skipped, frame 2 read, a few autorange / OL frames may follow: 5 frames x 1.25. Expiry: the step fails. */
#define DMM_READ_MAX_MS   (5 * DMM_FRAME_MS * 5 / 4)
#define PWM_SETTLE_MS     FPGA_OFFSET_SETTLE_MS
/* AWG DC step settle; see docs/hantek/code-facts-app-lib.md (cal_run.c). */
#define AWG_SETTLE_MS     2
/* Capture: forced, newest 512 ring bytes per frame; frames span two mains periods so hum averages out. */
#define CAP_FRAMES        20
#define CAP_BYTES         512
#define CAP_GAP_MS        1
/* Wall-clock limits: measured stage times x 1.25 (#246 comment). Expiry: the run fails, the log names the stage. */
#define CAL_LIMIT_MS      17400   /* 1.25 x the two-channel cal stages incl. the signal probe (awto-2000#386) */

/* ---- design constants ---- */

#define NSTEP             PERSIST_STEPS
#define GROUP_LO_LAST     4       /* steps 0..4 = 10..200 mV: no input attenuator; 5..9 = 500 mV..10 V: attenuator in */
#define ZERO_TOL_MCODE    1000    /* word accepted inside +-1 code: the trim stores the exact residual; run-to-run drift is ~0.3 code */
#define ZERO_AVG_CAPS     3       /* captures averaged at the final word for the trim (drift ~0.3 code at 10 V/div) */
#define ZERO_STEPS        4       /* nominal capture, one change, one confirm; more only if the slope was off (CH2 1 V/div moves 0.04 then 0.13 code/word) */
#define LEVEL_MAX_MV      2000    /* AWG output compresses beyond about -2.2 V (DMM: +40 mV deviation at a -2.4 V request, #246 comment) */
#define LEVEL_DIV_X2      6       /* test level +-3 div (75 codes) */
/* Per-sample noise is ~0.3 mV rms at every range, i.e. 32 codes at 10 mV/div and 16 at 20 mV/div (#246 comment): +-3 div clips
 * there. Those ranges use +-1 div / +-1.5 div and give no gain point (their group gain comes from the quieter ranges). */
#define NOISY_MV          50
#define GAIN_MIN_CODES    25      /* a range gives a gain point when +-level covers at least this many codes */
#define VER_POINTS        9
#define AWG_VER_POINTS    7


#define CAL_NOM_WORD_N PERSIST_STEPS
#define MILLI(x) ((int)lroundf((x) * 1000.0f))

struct vrow {
	uint16_t mv;
	int32_t gain_ppm;       /* fitted slope - 1 */
	int32_t off_mcode;      /* fitted reading at 0 V, milli-codes */
	int32_t inl_mcode;      /* max |reading - fit|, milli-codes */
	int32_t inl_ppm_span;   /* the same as ppm of the tested span */
	int32_t worst_mv;       /* AWG level of the worst point */
	int32_t span_mcode;     /* tested span, milli-codes */
	int32_t lim_inl_mcode, lim_off_mcode, lim_gain_ppm, se_mcode;
	int32_t ab_mcode;       /* max |ADC B trimmed - ADC A| over the points, milli-codes (#340) */
	bool gain_checked, pass;
};

struct cal_vawg {
	int32_t max_dev_uv, worst_mv, gain_ppm, lim_uv;
	bool pass, ran;
	int32_t pt_mv[AWG_VER_POINTS], dev_uv[AWG_VER_POINTS];
};
enum cal_vstate { VER_NONE, VER_RUNNING, VER_PASS, VER_FAIL };

/* cal_run.c */
extern uint32_t cal_total_ms, cal_run_ms;
extern unsigned int cal_cur_ch;   /* channel of the running scope stage */
void cal_msg(const char *fmt, ...) __printf_like(1, 2);
void cal_stage_begin(const char *name);
void cal_stage_end(void);
int cal_chk(void);   /* abort request or wall-clock limit */
int cal_save_records(bool awg_too);

/* cal_stage.c */
struct fit { int n; float x[16], y[16], w[16]; };
extern float cal_cap_se, cal_cap_odd;   /* standard error of the last cap() mean; odd-byte (slice B) mean */
void cal_blind_set(int ch);   /* that channel's stage plays 0 V while the model assumes the level; -1 off */
int cal_dmm_select(enum dmm_func f);
int cal_awg_dc(int mv, float *true_uv, float *eq_uv);
int cal_ref_uv(float *uv, float *lsb_uv);
void cal_fit_add(struct fit *f, float x, float y, float w);
int cal_fit_solve(const struct fit *f, float *a, float *b);
int cal_cap(unsigned int ch, float *mean);
int cal_level_mv(unsigned int step);
float cal_uv_per_code(unsigned int step);
void cal_conditions(struct persist_cal_cond *c, uint32_t unix_s, uint32_t seq);
int cal_stage_awg(struct persist_cal_awg *out);
int cal_stage_scope(unsigned int ch, struct persist_cal_scope *sc);

/* cal_verify.c */
extern struct vrow cal_v[2][PERSIST_STEPS];
extern struct cal_vawg cal_va;
extern bool cal_vscope_ran[2];
extern char cal_vmsg[96];
extern enum cal_vstate cal_vstate;
int cal_verify_all(void);   /* AWG vs DMM, then every calibrated channel and range */

/* cal_text.c */
void cal_base_set(const struct persist_cal_scope *o, const struct persist_cal_awg *a);

#endif /* CAL_PRIV_H */
