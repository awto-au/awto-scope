/* SCPI AWG subsystem (Rigol DG naming): SOURce:VOLTage, :OFFSet, OUTPut (docs/hantek/scpi.md). */
#include "remote/scpi_awg.h"

#include "a2k_board/fpga.h"
#if defined(CONFIG_AW2_STOCK_FPGA)
#include "a2k_board/stock_fpga.h"
#endif

#define AWG_HZ       1000u  /* fixed sine frequency */
#define AWG_MAX_PEAK 10.0   /* V; the cal formula saturates the 16-bit word beyond this */

static struct {
	int32_t  peak_mv;
	int32_t  off_mv;
	bool     on;
} s_awg;

/* Sine out through whichever FPGA design answers; amp/off words come from fpga_awg_volts (stored cal). */
static int awg_apply(void)
{
	uint16_t amp, off;
	bool cal_ok;
	const uint32_t hz = s_awg.on ? AWG_HZ : 0;

	fpga_awg_volts(s_awg.peak_mv, s_awg.off_mv, &amp, &off, &cal_ok);
#if defined(CONFIG_AW2_STOCK_FPGA)
	if (!fpga_status()->ok && stock_fpga_v07()) {
		return stock_fpga_awg(amp, off, hz);
	}
#endif
	return fpga_awg_set(0, hz, amp, off, true, 0);
}

static scpi_result_t awg_set(scpi_t *ctx, void (*store)(double v), double lo, double hi)
{
	double v;

	if (!SCPI_ParamDouble(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (!(v >= lo && v <= hi)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	store(v);
	if (awg_apply()) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

static void st_peak(double v) { s_awg.peak_mv = (int32_t)(v * 500.0 + 0.5); }   /* Vpp -> peak mV */
static void st_off(double v) { s_awg.off_mv = (int32_t)(v * 1000.0 + (v < 0 ? -0.5 : 0.5)); }

/* SOURce:VOLTage <Vpp>: Rigol DG amplitude is peak-to-peak. */
scpi_result_t scpi_awg_volt(scpi_t *ctx) { return awg_set(ctx, st_peak, 0.0, 2 * AWG_MAX_PEAK); }
scpi_result_t scpi_awg_offs(scpi_t *ctx) { return awg_set(ctx, st_off, -AWG_MAX_PEAK, AWG_MAX_PEAK); }

scpi_result_t scpi_awg_volt_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, s_awg.peak_mv / 500.0f);
	return SCPI_RES_OK;
}

scpi_result_t scpi_awg_offs_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, s_awg.off_mv / 1000.0f);
	return SCPI_RES_OK;
}

scpi_result_t scpi_awg_output(scpi_t *ctx)
{
	scpi_bool_t on;

	if (!SCPI_ParamBool(ctx, &on, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_awg.on = on;
	if (awg_apply()) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_awg_output_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, s_awg.on);
	return SCPI_RES_OK;
}
