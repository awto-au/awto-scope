/* SCPI AWG subsystem (Rigol DG naming): SOURce:FUNCtion, :FREQuency, :VOLTage, :OFFSet, duty, OUTPut
 * (docs/hantek/scpi.md). All state lives in the board AWG driver (a2k_board/awg.h). */
#include "remote/scpi_awg.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#include "a2k_board/probe_comp.h"

#if defined(CONFIG_AW2_AWG)
#include "a2k_board/awg.h"

#ifndef SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE
#define SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE (-114)
#endif
#ifndef SCPI_ERROR_SETTINGS_CONFLICT
#define SCPI_ERROR_SETTINGS_CONFLICT (-221)
#endif

static const scpi_choice_def_t s_funcs[] = {
	{ "SQUare", A2K_AWG_SQUARE }, { "RAMP", A2K_AWG_RAMP }, { "SINusoid", A2K_AWG_SINE },
	{ "TRAPezoid", A2K_AWG_TRAP }, { "ARB1", A2K_AWG_ARB1 }, { "ARB2", A2K_AWG_ARB2 },
	{ "ARB3", A2K_AWG_ARB3 }, { "ARB4", A2K_AWG_ARB4 }, SCPI_CHOICE_LIST_END
};
static const char *const s_short[A2K_AWG_TYPES] = { "SQU", "RAMP", "SIN", "TRAP", "ARB1", "ARB2", "ARB3", "ARB4" };

#ifndef SCPI_ERROR_ARB_UPLOAD
#define SCPI_ERROR_ARB_UPLOAD (-300)   /* text in a2k_scpi_errors.h */
#endif

#ifndef SCPI_ERROR_DATA_CORRUPT
#define SCPI_ERROR_DATA_CORRUPT (-230)   /* not in the reduced error list */
#endif

static scpi_result_t res(scpi_t *ctx, int rc)
{
	if (rc == 0) {
		return SCPI_RES_OK;
	}
	SCPI_ErrorPush(ctx, rc == -ENODATA ? SCPI_ERROR_ARB_UPLOAD : rc == -ERANGE ? SCPI_ERROR_DATA_OUT_OF_RANGE :
			    rc == -ENOTSUP ? SCPI_ERROR_SETTINGS_CONFLICT :
			    rc == -ENOENT ? SCPI_ERROR_DATA_CORRUPT : SCPI_ERROR_HARDWARE_ERROR);
	return SCPI_RES_ERR;
}

static scpi_result_t num_set(scpi_t *ctx, int (*set)(float v))
{
	float v;

	return SCPI_ParamFloat(ctx, &v, TRUE) ? res(ctx, set(v)) : SCPI_RES_ERR;
}

static scpi_result_t num_q(scpi_t *ctx, float v)
{
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

/* NaN and values outside [lo, hi] are out of range. */
static bool in_range(float v, float lo, float hi) { return v >= lo && v <= hi; }

static int set_peak(float vpp) { return in_range(vpp, 0, 100) ? awg_set_peak_mv((int32_t)(vpp * 500.0f + 0.5f)) : -ERANGE; }

static int set_off(float v)
{
	return in_range(v, -100, 100) ? awg_set_offset_mv((int32_t)(v * 1000.0f + (v < 0 ? -0.5f : 0.5f))) : -ERANGE;
}

static int set_freq(float hz) { return in_range(hz, 0, 4e9f) ? awg_set_freq((uint32_t)(hz + 0.5f)) : -ERANGE; }
static int set_sq(float p) { return in_range(p, 0, 100) ? awg_set_square_duty((unsigned)(p + 0.5f)) : -ERANGE; }
static int set_ramp(float p) { return in_range(p, 0, 100) ? awg_set_ramp_sym((unsigned)(p + 0.5f)) : -ERANGE; }

static int set_trap_field(float p, int which)
{
	const struct awg_cfg *c = awg_cfg();
	unsigned f[3] = { c->trap_rise, c->trap_high, c->trap_fall };

	if (!in_range(p, 0, 100)) {
		return -ERANGE;
	}
	f[which] = (unsigned)(p + 0.5f);
	return awg_set_trap(f[0], f[1], f[2]);
}

static int set_rise(float p) { return set_trap_field(p, 0); }
static int set_high(float p) { return set_trap_field(p, 1); }
static int set_fall(float p) { return set_trap_field(p, 2); }

/* SOURce:VOLTage <Vpp>: Rigol DG amplitude is peak-to-peak; peak + |offset| <= 2.5 V. */
scpi_result_t scpi_awg_volt(scpi_t *ctx) { return num_set(ctx, set_peak); }
scpi_result_t scpi_awg_offs(scpi_t *ctx) { return num_set(ctx, set_off); }
scpi_result_t scpi_awg_volt_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->peak_mv / 500.0f); }
scpi_result_t scpi_awg_offs_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->off_mv / 1000.0f); }

scpi_result_t scpi_awg_freq(scpi_t *ctx) { return num_set(ctx, set_freq); }
scpi_result_t scpi_awg_freq_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->freq_hz); }
scpi_result_t scpi_awg_dcycle(scpi_t *ctx) { return num_set(ctx, set_sq); }
scpi_result_t scpi_awg_dcycle_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->sq_duty); }
scpi_result_t scpi_awg_symm(scpi_t *ctx) { return num_set(ctx, set_ramp); }
scpi_result_t scpi_awg_symm_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->ramp_sym); }
scpi_result_t scpi_awg_trap_rise(scpi_t *ctx) { return num_set(ctx, set_rise); }
scpi_result_t scpi_awg_trap_rise_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->trap_rise); }
scpi_result_t scpi_awg_trap_high(scpi_t *ctx) { return num_set(ctx, set_high); }
scpi_result_t scpi_awg_trap_high_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->trap_high); }
scpi_result_t scpi_awg_trap_fall(scpi_t *ctx) { return num_set(ctx, set_fall); }
scpi_result_t scpi_awg_trap_fall_q(scpi_t *ctx) { return num_q(ctx, (float)awg_cfg()->trap_fall); }

scpi_result_t scpi_awg_func(scpi_t *ctx)
{
	int32_t t;

	return SCPI_ParamChoice(ctx, s_funcs, &t, TRUE) ? res(ctx, awg_set_type(t)) : SCPI_RES_ERR;
}

scpi_result_t scpi_awg_func_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, s_short[awg_cfg()->type]);
	return SCPI_RES_OK;
}

/* SOURce:ARB<n>:DATA <#nLLL block of int16 LE>: 1..A2K_AWG_PTS points, held to the table length.
 * Scaled with the current amplitude/offset and streamed into the FPGA table; selects ARB<n> (awto-2000#403). */
struct arb_src {
	const char *blk;
	size_t n;   /* samples in blk */
};

static int16_t arb_get(void *c, unsigned i)
{
	const struct arb_src *b = c;
	int16_t v;

	memcpy(&v, b->blk + 2 * (i * b->n / A2K_AWG_PTS), sizeof(v));
	return v;
}

scpi_result_t scpi_awg_arb_data(scpi_t *ctx)
{
	const char *blk;
	size_t len;
	int32_t slot;

	SCPI_CommandNumbers(ctx, &slot, 1, 1);
	if (slot < 1 || slot > A2K_AWG_SLOTS) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE);
		return SCPI_RES_ERR;
	}
	if (!SCPI_ParamArbitraryBlock(ctx, &blk, &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	const size_t n = len / 2;

	if (len % 2 || n == 0 || n > A2K_AWG_PTS) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	const struct arb_src b = { blk, n };
	int rc = awg_arb_load(slot - 1, 0, A2K_AWG_PTS, arb_get, (void *)&b);

	return res(ctx, rc ?: awg_arb_commit(slot - 1));
}

scpi_result_t scpi_awg_output(scpi_t *ctx)
{
	scpi_bool_t on;

	return SCPI_ParamBool(ctx, &on, TRUE) ? res(ctx, awg_enable(on)) : SCPI_RES_ERR;
}

scpi_result_t scpi_awg_output_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, awg_cfg()->on);
	return SCPI_RES_OK;
}

/* SOURce:PCOMp[:STATe] <bool>: probe-comp signal = AWG square, 2 V peak (awto-2000#385). Query = live state. */
scpi_result_t scpi_pcomp(scpi_t *ctx)
{
	scpi_bool_t on;

	return SCPI_ParamBool(ctx, &on, TRUE) ? res(ctx, on ? probe_comp_start() : probe_comp_stop()) : SCPI_RES_ERR;
}

scpi_result_t scpi_pcomp_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, probe_comp_active());
	return SCPI_RES_OK;
}

#else   /* no AWG driver: every command is a hardware error */

#define NOAWG(name) scpi_result_t name(scpi_t *ctx) { SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR); return SCPI_RES_ERR; }
NOAWG(scpi_awg_volt) NOAWG(scpi_awg_volt_q) NOAWG(scpi_awg_offs) NOAWG(scpi_awg_offs_q)
NOAWG(scpi_awg_output) NOAWG(scpi_awg_output_q) NOAWG(scpi_awg_freq) NOAWG(scpi_awg_freq_q)
NOAWG(scpi_awg_dcycle) NOAWG(scpi_awg_dcycle_q) NOAWG(scpi_awg_symm) NOAWG(scpi_awg_symm_q)
NOAWG(scpi_awg_trap_rise) NOAWG(scpi_awg_trap_rise_q) NOAWG(scpi_awg_trap_high) NOAWG(scpi_awg_trap_high_q)
NOAWG(scpi_awg_trap_fall) NOAWG(scpi_awg_trap_fall_q) NOAWG(scpi_awg_arb_data) NOAWG(scpi_awg_func) NOAWG(scpi_awg_func_q) NOAWG(scpi_pcomp) NOAWG(scpi_pcomp_q)

#endif
