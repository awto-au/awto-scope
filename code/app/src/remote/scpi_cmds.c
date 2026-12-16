/* SCPI command tree: IEEE 488.2 common commands + a Rigol DS1000Z subset.
 * Command list and units: docs/hantek/scpi.md. */
#include "remote/scpi_port.h"
#include "remote/scpi_dmm.h"
#include "remote/scpi_awg.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include "meter.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/fpga.h"
#include "a2k_board/stock_dfu.h"

#if !USE_FULL_ERROR_LIST
/* codes the app pushes that the library's minimal list omits (values from scpi/error.h) */
#define SCPI_ERROR_DATA_OUT_OF_RANGE         (-222)
#define SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE  (-114)
#define SCPI_ERROR_HARDWARE_ERROR            (-240)
#define SCPI_ERROR_DATA_CORRUPT              (-230)
#endif

#define RIGOL_INVALID 9.9e37f  /* Rigol's "measurement not available" value */
#define TRIG_LEVEL_DEFAULT 128u

static struct scpi_port *port(scpi_t *ctx)
{
	return ctx->user_context;
}

/* Query failed, error already queued: reply 9.9e37 so the client's read returns. The parser
 * ends the line only after a successful callback, so mark the output started by hand. */
static scpi_result_t qfail(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, RIGOL_INVALID);
	ctx->first_output = FALSE;
	return SCPI_RES_ERR;
}

/* ── common ──────────────────────────────────────────────────────────── */

static scpi_result_t core_tst_q(scpi_t *ctx)
{
	SCPI_ResultInt32(ctx, fpga_status()->ok ? 0 : 1);   /* 0 = pass */
	return SCPI_RES_OK;
}

/* *RST: trigger and timebase to defaults, acquisition running. Front-end relays are left alone. */
static scpi_result_t core_rst(scpi_t *ctx)
{
	scope_acq_set_trigger(TRIG_LEVEL_DEFAULT, FPGA_EDGE_RISING);
	scope_acq_set_timebase(SCOPE_ACQ_TB_DEFAULT);
	scope_acq_start();
	return SCPI_CoreRst(ctx);
}

#if defined(CONFIG_AW2_STOCK_DFU)
/* SYST:DFU: hand over to the stock bootloader's USB DFU; returns only on failure */
static scpi_result_t syst_dfu(scpi_t *ctx)
{
	a2k_stock_dfu_enter();
	SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
	return SCPI_RES_ERR;
}
#endif

/* ── acquisition ─────────────────────────────────────────────────────── */

static scpi_result_t run(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	scope_acq_start();
	return SCPI_RES_OK;
}

static scpi_result_t stop(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	scope_acq_stop();
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_slope[] = {
	{ "POSitive", FPGA_EDGE_RISING },
	{ "NEGative", FPGA_EDGE_FALLING },
	{ "RFALl", FPGA_EDGE_ANY },
	SCPI_CHOICE_LIST_END
};

static scpi_result_t trig_slope(scpi_t *ctx)
{
	int32_t edge;
	uint8_t level, old;

	if (!SCPI_ParamChoice(ctx, s_slope, &edge, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_acq_get_trigger(&level, &old);
	scope_acq_set_trigger(level, (uint8_t)edge);
	return SCPI_RES_OK;
}

/* CH1 volts per ADC code at the current V/div (the trigger source is CH1). */
static float trig_v_per_code(void)
{
	struct fpga_afe a;

	if (fpga_afe_get(0, &a)) {
		a = FPGA_AFE_DEFAULT;
	}
	return a2k_volts_per_code(a.mv_per_div);
}

/* :TRIGger:EDGe:LEVel <V>: stored as an ADC code, so it rescales if V/div changes. */
static scpi_result_t trig_level(scpi_t *ctx)
{
	float v;
	uint8_t level, edge;

	if (!SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	float code = roundf(A2K_ZERO_CODE + v / trig_v_per_code());   /* corrected code */

	if (code >= 0 && code <= 255) {
		code = a2k_cal_inv(scope_acq_gain(), (int)code);
	}

	if (code < SCOPE_ACQ_LEVEL_MIN || code > SCOPE_ACQ_LEVEL_MAX) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	scope_acq_get_trigger(&level, &edge);
	scope_acq_set_trigger((uint8_t)code, edge);
	return SCPI_RES_OK;
}

static scpi_result_t trig_level_q(scpi_t *ctx)
{
	uint8_t level, edge;

	scope_acq_get_trigger(&level, &edge);
	SCPI_ResultFloat(ctx, (a2k_cal_fwd(scope_acq_gain(), level) - A2K_ZERO_CODE) * trig_v_per_code());
	return SCPI_RES_OK;
}

/* :TIMebase[:MAIN]:SCALe <s/div>: rounds up to the next 1-2-5 step. */
static scpi_result_t tim_scale(scpi_t *ctx)
{
	scpi_number_t v;

	if (!SCPI_ParamNumber(ctx, scpi_special_numbers_def, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (v.special || (v.unit != SCPI_UNIT_NONE && v.unit != SCPI_UNIT_SECOND) || !(v.content.value > 0)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	int tb = a2k_tb_ceil(v.content.value * 1e9f);

	if (tb < 0) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	scope_acq_set_timebase((uint8_t)tb);
	return SCPI_RES_OK;
}

static scpi_result_t tim_scale_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f);
	return SCPI_RES_OK;
}

static scpi_result_t trig_slope_q(scpi_t *ctx)
{
	static const char *const name[] = {
		[FPGA_EDGE_RISING] = "POS", [FPGA_EDGE_FALLING] = "NEG", [FPGA_EDGE_ANY] = "RFAL",
	};
	uint8_t level, edge;

	scope_acq_get_trigger(&level, &edge);
	SCPI_ResultMnemonic(ctx, edge < ARRAY_SIZE(name) ? name[edge] : "POS");
	return SCPI_RES_OK;
}

/* ── channel front end ───────────────────────────────────────────────── */

/* Channel from the header suffix (CHANnel<n>), 0-based; pushes -114 if not 1 or 2. */
static bool channel(scpi_t *ctx, unsigned int *ch)
{
	int32_t n;

	SCPI_CommandNumbers(ctx, &n, 1, 1);
	if (n < 1 || n > 2) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE);
		return false;
	}
	*ch = (unsigned int)n - 1u;
	return true;
}

/* Current settings, or 1 V/div DC if none applied since boot. */
static void afe_current(unsigned int ch, struct fpga_afe *a)
{
	if (fpga_afe_get(ch, a)) {
		*a = FPGA_AFE_DEFAULT;
	}
}

static scpi_result_t afe_apply(scpi_t *ctx, unsigned int ch, const struct fpga_afe *a)
{
	if (fpga_afe_apply(ch, a)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

/* Query: last applied settings; -230 if none since boot (latching relays, state unknown). */
static bool afe_known(scpi_t *ctx, unsigned int ch, struct fpga_afe *a)
{
	if (fpga_afe_get(ch, a)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
		return false;
	}
	return true;
}

/* :CHANnel<n>:SCALe <V/div>: rounds up to the next OEM step (Rigol rounds too). */
static scpi_result_t chan_scale(scpi_t *ctx)
{
	unsigned int ch;
	scpi_number_t v;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !SCPI_ParamNumber(ctx, scpi_special_numbers_def, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (v.special || (v.unit != SCPI_UNIT_NONE && v.unit != SCPI_UNIT_VOLT) || !(v.content.value > 0)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	uint16_t mv = fpga_afe_vdiv_ceil((uint32_t)ceilf(v.content.value * 1000.0f * (1.0f - 5e-7f)));

	if (mv == 0) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	afe_current(ch, &a);
	a.mv_per_div = mv;
	return afe_apply(ctx, ch, &a);
}

static scpi_result_t chan_scale_q(scpi_t *ctx)
{
	unsigned int ch;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !afe_known(ctx, ch, &a)) {
		return qfail(ctx);
	}
	SCPI_ResultFloat(ctx, a.mv_per_div / 1000.0f);
	return SCPI_RES_OK;
}

enum { COUP_AC, COUP_DC, COUP_GND };
static const scpi_choice_def_t s_coupling[] = {
	{ "AC", COUP_AC }, { "DC", COUP_DC }, { "GND", COUP_GND }, SCPI_CHOICE_LIST_END
};

static scpi_result_t chan_coupling(scpi_t *ctx)
{
	unsigned int ch;
	int32_t c;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !SCPI_ParamChoice(ctx, s_coupling, &c, TRUE)) {
		return SCPI_RES_ERR;
	}
	afe_current(ch, &a);
	a.gnd = c == COUP_GND;
	a.dc = a.gnd ? a.dc : c == COUP_DC;   /* GND keeps the AC/DC relay as it was */
	return afe_apply(ctx, ch, &a);
}

static scpi_result_t chan_coupling_q(scpi_t *ctx)
{
	unsigned int ch;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !afe_known(ctx, ch, &a)) {
		return qfail(ctx);
	}
	SCPI_ResultMnemonic(ctx, a.gnd ? "GND" : a.dc ? "DC" : "AC");
	return SCPI_RES_OK;
}

/* :CHANnel<n>:BWLimit 20M|OFF. "20M" is Rigol's token; the 2D82 filter corner is not measured. */
static scpi_result_t chan_bwlimit(scpi_t *ctx)
{
	unsigned int ch;
	const char *s;
	size_t len;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !SCPI_ParamCharacters(ctx, &s, &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	afe_current(ch, &a);
	if (len == 3 && !strncasecmp(s, "20M", 3)) {
		a.bw_limit = true;
	} else if (len == 3 && !strncasecmp(s, "OFF", 3)) {
		a.bw_limit = false;
	} else {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	return afe_apply(ctx, ch, &a);
}

static scpi_result_t chan_bwlimit_q(scpi_t *ctx)
{
	unsigned int ch;
	struct fpga_afe a;

	if (!channel(ctx, &ch) || !afe_known(ctx, ch, &a)) {
		return qfail(ctx);
	}
	SCPI_ResultMnemonic(ctx, a.bw_limit ? "20M" : "OFF");
	return SCPI_RES_OK;
}

/* ── waveform + measurements (CH1 only: the capture ring holds one channel) ── */

/* A capture taken with the current settings into port scratch; -230 if none yet. */
static bool frame(scpi_t *ctx)
{
	if (!scope_acq_fresh(&port(ctx)->frame)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
		return false;
	}
	return true;
}

/* Source parameter: CHAN1 / CHANNEL1, or 2 (V07 backend only). Choice lists can't match these:
 * the parser's short form of "CHANnel1" is "CHAN", without the digit. *ch is left alone if absent. */
static bool source(scpi_t *ctx, scpi_bool_t mandatory, uint8_t *ch)
{
	const char *s;
	size_t len;

	if (!SCPI_ParamCharacters(ctx, &s, &len, mandatory)) {
		return !SCPI_ParamErrorOccurred(ctx);   /* absent optional parameter is fine */
	}
	if ((len == 5 && !strncasecmp(s, "CHAN1", 5)) || (len == 8 && !strncasecmp(s, "CHANNEL1", 8))) {
		*ch = 0;
		return true;
	}
	if ((len == 5 && !strncasecmp(s, "CHAN2", 5)) || (len == 8 && !strncasecmp(s, "CHANNEL2", 8))) {
		*ch = 1;
		return true;
	}
	SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
	return false;
}

static scpi_result_t wav_source(scpi_t *ctx)
{
	return source(ctx, TRUE, &port(ctx)->src) ? SCPI_RES_OK : SCPI_RES_ERR;
}

static scpi_result_t wav_source_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, port(ctx)->src ? "CHAN2" : "CHAN1");
	return SCPI_RES_OK;
}

/* Samples and V/div of channel ch in the port's frame; false (-240) if CH2 was not captured. */
static bool chan_data(scpi_t *ctx, uint8_t ch, const uint8_t **s, uint16_t *mv)
{
	const struct scope_frame *f = &port(ctx)->frame;

	if (ch && !f->mv_per_div2) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HARDWARE_ERROR);
		return false;
	}
	*s = ch ? f->s2 : f->s;
	*mv = ch ? f->mv_per_div2 : f->mv_per_div;
	return true;
}

static const scpi_choice_def_t s_format[] = { { "BYTE", 0 }, SCPI_CHOICE_LIST_END };

static scpi_result_t wav_format(scpi_t *ctx)
{
	int32_t f;

	return SCPI_ParamChoice(ctx, s_format, &f, TRUE) ? SCPI_RES_OK : SCPI_RES_ERR;
}

static scpi_result_t wav_format_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, "BYTE");
	return SCPI_RES_OK;
}

static scpi_result_t wav_points_q(scpi_t *ctx)
{
	SCPI_ResultUInt32(ctx, FPGA_CAPTURE_DEPTH);
	return SCPI_RES_OK;
}

/* :WAVeform:PREamble?: format, type, points, count, xinc, xorigin, xref, yinc, yorigin, yref.
 * Rigol: t = (i - xref) * xinc + xorigin; V = (code - yorigin - yref) * yinc. */
static scpi_result_t wav_preamble_q(scpi_t *ctx)
{
	if (!frame(ctx)) {
		return qfail(ctx);
	}
	const struct scope_frame *f = &port(ctx)->frame;
	const uint8_t *s;
	uint16_t mv;
	float xinc = f->ts;

	if (!chan_data(ctx, port(ctx)->src, &s, &mv)) {
		return qfail(ctx);
	}

	SCPI_ResultInt32(ctx, 0);                      /* BYTE */
	SCPI_ResultInt32(ctx, 0);                      /* NORMal */
	SCPI_ResultInt32(ctx, FPGA_CAPTURE_DEPTH);
	SCPI_ResultInt32(ctx, 1);
	SCPI_ResultFloat(ctx, xinc);
	SCPI_ResultFloat(ctx, -(float)SCOPE_ACQ_TRIG_INDEX * xinc);
	SCPI_ResultInt32(ctx, 0);
	SCPI_ResultFloat(ctx, a2k_volts_per_code(mv));
	SCPI_ResultInt32(ctx, 0);
	SCPI_ResultInt32(ctx, A2K_ZERO_CODE);
	return SCPI_RES_OK;
}

/* Raw ADC codes, oldest first, trigger at sample FPGA_CAPTURE_DEPTH / 2. */
static scpi_result_t wav_data_q(scpi_t *ctx)
{
	const uint8_t *s;
	uint16_t mv;

	if (!frame(ctx) || !chan_data(ctx, port(ctx)->src, &s, &mv)) {
		/* a binary-block client can't parse 9.9e37: empty block, error queued */
		SCPI_ResultArbitraryBlock(ctx, "", 0);
		ctx->first_output = FALSE;
		return SCPI_RES_ERR;
	}
	SCPI_ResultArbitraryBlock(ctx, s, FPGA_CAPTURE_DEPTH);
	return SCPI_RES_OK;
}

enum item { VMAX, VMIN, VPP, VAVG, VRMS, PER, FREQ, PDUT, RTIM, FTIM, VDC, VACRMS, VTRMS, MFREQ };
static const scpi_choice_def_t s_items[] = {
	{ "VMAX", VMAX }, { "VMIN", VMIN }, { "VPP", VPP }, { "VAVG", VAVG }, { "VRMS", VRMS },
	{ "PERiod", PER }, { "FREQuency", FREQ }, { "PDUTy", PDUT }, { "RTIMe", RTIM },
	{ "FTIMe", FTIM },
	{ "VDC", VDC }, { "VACRMS", VACRMS }, { "VTRMS", VTRMS }, { "MFREQuency", MFREQ }, SCPI_CHOICE_LIST_END
};

/* VDC VACRMS VTRMS MFREQ: many-frame meter readings, [,CHANn[,frames]] (docs/hantek/scpi.md). */
static scpi_result_t meas_meter(scpi_t *ctx, int32_t item)
{
	uint8_t ch = port(ctx)->src;
	int32_t frames = METER_FRAMES_DEFAULT;
	struct meter_reading r;

	if (!source(ctx, FALSE, &ch)) {
		return SCPI_RES_ERR;
	}
	if (!SCPI_ParamInt32(ctx, &frames, FALSE) && SCPI_ParamErrorOccurred(ctx)) {
		return SCPI_RES_ERR;
	}
	if (frames < 1 || frames > (int32_t)A2K_METER_MAX_FRAMES) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	int rc = meter_read(ch, (unsigned)frames, &r);

	if (rc) {
		SCPI_ErrorPush(ctx, rc == -ENODEV ? SCPI_ERROR_HARDWARE_ERROR : SCPI_ERROR_DATA_CORRUPT);
		return SCPI_RES_ERR;
	}
	float v = RIGOL_INVALID;

	switch (item) {
	case VDC:    v = (float)r.dc_uv * 1e-6f; break;
	case VACRMS: v = (float)r.acrms_uv * 1e-6f; break;
	case VTRMS:  v = (float)r.rms_uv * 1e-6f; break;
	default:     v = r.freq_hz > 0.0f ? r.freq_hz : v; break;
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

/* :MEASure:ITEM? <item>[,CHANnel1|2]. Volts (nominal scale), seconds, Hz (docs/hantek/scpi.md). */
static scpi_result_t meas_item_q(scpi_t *ctx)
{
	int32_t item;
	a2k_measure_t m;

	if (!SCPI_ParamChoice(ctx, s_items, &item, TRUE)) {
		return qfail(ctx);
	}
	uint8_t ch = port(ctx)->src;
	const uint8_t *s;
	uint16_t mv;

	if (item >= VDC) {
		return meas_meter(ctx, item);
	}
	if (!source(ctx, FALSE, &ch) || !frame(ctx) || !chan_data(ctx, ch, &s, &mv)) {
		return qfail(ctx);
	}
	a2k_measure(s, FPGA_CAPTURE_DEPTH, &m);

	float vpc = a2k_volts_per_code(mv);
	float ts = port(ctx)->frame.ts;
	float v = RIGOL_INVALID;

	switch (item) {
	case VMAX: v = ((int)m.max - A2K_ZERO_CODE) * vpc; break;
	case VMIN: v = ((int)m.min - A2K_ZERO_CODE) * vpc; break;
	case VPP:  v = m.pp * vpc; break;
	case VAVG: v = (m.mean - A2K_ZERO_CODE) * vpc; break;
	case VRMS: v = m.ac_rms * vpc; break;
	case PER:  v = m.period_valid ? m.period_samples * ts : v; break;
	case FREQ: v = m.period_valid ? 1.0f / (m.period_samples * ts) : v; break;
	case PDUT: v = m.level_valid ? m.duty_pct / 100.0f : v; break;
	case RTIM: v = m.rise_valid ? m.rise_samples * ts : v; break;
	case FTIM: v = m.fall_valid ? m.fall_samples * ts : v; break;
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

const scpi_command_t scpi_cmds[] = {
	/* IEEE 488.2 mandated */
	{ .pattern = "*CLS", .callback = SCPI_CoreCls },
	{ .pattern = "*ESE", .callback = SCPI_CoreEse },
	{ .pattern = "*ESE?", .callback = SCPI_CoreEseQ },
	{ .pattern = "*ESR?", .callback = SCPI_CoreEsrQ },
	{ .pattern = "*IDN?", .callback = SCPI_CoreIdnQ },
	{ .pattern = "*OPC", .callback = SCPI_CoreOpc },
	{ .pattern = "*OPC?", .callback = SCPI_CoreOpcQ },
	{ .pattern = "*RST", .callback = core_rst },
	{ .pattern = "*SRE", .callback = SCPI_CoreSre },
	{ .pattern = "*SRE?", .callback = SCPI_CoreSreQ },
	{ .pattern = "*STB?", .callback = SCPI_CoreStbQ },
	{ .pattern = "*TST?", .callback = core_tst_q },
	{ .pattern = "*WAI", .callback = SCPI_CoreWai },
	/* SCPI-99 mandated */
	{ .pattern = "SYSTem:ERRor[:NEXT]?", .callback = SCPI_SystemErrorNextQ },
	{ .pattern = "SYSTem:ERRor:COUNt?", .callback = SCPI_SystemErrorCountQ },
	{ .pattern = "SYSTem:VERSion?", .callback = SCPI_SystemVersionQ },
#if defined(CONFIG_AW2_STOCK_DFU)
	{ .pattern = "SYSTem:DFU", .callback = syst_dfu },
#endif
	{ .pattern = "STATus:QUEStionable[:EVENt]?", .callback = SCPI_StatusQuestionableEventQ },
	{ .pattern = "STATus:QUEStionable:ENABle", .callback = SCPI_StatusQuestionableEnable },
	{ .pattern = "STATus:QUEStionable:ENABle?", .callback = SCPI_StatusQuestionableEnableQ },
	{ .pattern = "STATus:PRESet", .callback = SCPI_StatusPreset },
	/* Rigol DS1000Z subset */
	{ .pattern = "RUN", .callback = run },
	{ .pattern = "STOP", .callback = stop },
	{ .pattern = "TRIGger:EDGe:SLOPe", .callback = trig_slope },
	{ .pattern = "TRIGger:EDGe:SLOPe?", .callback = trig_slope_q },
	{ .pattern = "TRIGger:EDGe:LEVel", .callback = trig_level },
	{ .pattern = "TRIGger:EDGe:LEVel?", .callback = trig_level_q },
	{ .pattern = "TIMebase[:MAIN]:SCALe", .callback = tim_scale },
	{ .pattern = "TIMebase[:MAIN]:SCALe?", .callback = tim_scale_q },
	{ .pattern = "CHANnel#:SCALe", .callback = chan_scale },
	{ .pattern = "CHANnel#:SCALe?", .callback = chan_scale_q },
	{ .pattern = "CHANnel#:COUPling", .callback = chan_coupling },
	{ .pattern = "CHANnel#:COUPling?", .callback = chan_coupling_q },
	{ .pattern = "CHANnel#:BWLimit", .callback = chan_bwlimit },
	{ .pattern = "CHANnel#:BWLimit?", .callback = chan_bwlimit_q },
	{ .pattern = "WAVeform:SOURce", .callback = wav_source },
	{ .pattern = "WAVeform:SOURce?", .callback = wav_source_q },
	{ .pattern = "WAVeform:FORMat", .callback = wav_format },
	{ .pattern = "WAVeform:FORMat?", .callback = wav_format_q },
	{ .pattern = "WAVeform:POINts?", .callback = wav_points_q },
	{ .pattern = "WAVeform:PREamble?", .callback = wav_preamble_q },
	{ .pattern = "WAVeform:DATA?", .callback = wav_data_q },
	{ .pattern = "MEASure:ITEM?", .callback = meas_item_q },
#if defined(CONFIG_AW2_DMM)
	{ .pattern = "DMM:FUNCtion", .callback = scpi_dmm_func },
	{ .pattern = "DMM:FUNCtion?", .callback = scpi_dmm_func_q },
	{ .pattern = "DMM:MEASure?", .callback = scpi_dmm_meas_q },
#endif
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate][:AMPLitude]", .callback = scpi_awg_volt },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate][:AMPLitude]?", .callback = scpi_awg_volt_q },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate]:OFFSet", .callback = scpi_awg_offs },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate]:OFFSet?", .callback = scpi_awg_offs_q },
	{ .pattern = "OUTPut[:STATe]", .callback = scpi_awg_output },
	{ .pattern = "OUTPut[:STATe]?", .callback = scpi_awg_output_q },
	SCPI_CMD_LIST_END
};
