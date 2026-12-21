/* SCPI command tree: IEEE 488.2 common commands + a Rigol DS1000Z subset.
 * Command list and units: docs/hantek/scpi.md. */
#include "remote/scpi_port.h"
#include "remote/scpi_dmm.h"
#include "remote/scpi_awg.h"
#include "remote/scpi_scope.h"
#include "remote/scpi_misc.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include "meter.h"
#include "a2k/dsp/cal.h"
#include "a2k/dsp/measure.h"
#include "a2k/dsp/scale.h"
#include "a2k_board/dmm.h"
#include "a2k_board/fpga.h"
#include "a2k_board/persist.h"
#include "a2k_board/ufm.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/stock_dfu.h"
#include "a2k_board/boot_recovery.h"
#include "scope_cfg.h"

#if !USE_FULL_ERROR_LIST
/* codes the app pushes that the library's minimal list omits (values from scpi/error.h) */
#define SCPI_ERROR_DATA_OUT_OF_RANGE         (-222)
#define SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE  (-114)
#define SCPI_ERROR_HARDWARE_ERROR            (-240)
#define SCPI_ERROR_DATA_CORRUPT              (-230)
#endif

#define RIGOL_INVALID 9.9e37f  /* Rigol's "measurement not available" value */

static struct scpi_port *port(scpi_t *ctx)
{
	return ctx->user_context;
}

/* Query failed, error already queued: reply 9.9e37 so the client's read returns. The parser
 * ends the line only after a successful callback, so mark the output started by hand. */
scpi_result_t scpi_qfail(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, RIGOL_INVALID);
	ctx->first_output = FALSE;
	return SCPI_RES_ERR;
}

/* ── common ──────────────────────────────────────────────────────────── */

/* *TST?: 0 = all checks pass, else a bit mask of the failed ones (IEEE 488.2). The AWG cannot be tested
 * (no readable AWG-present bit yet): it is not part of the result. */
#define TST_FPGA   BIT(0)   /* gateware ident + version read back over SPI */
#define TST_UFM    BIT(1)   /* UFM page 0 reads */
#define TST_DMM    BIT(2)   /* DMM link came up at boot */
#define TST_CAL    BIT(3)   /* a valid scope cal record is loaded */
#define TST_AWG    BIT(4)   /* AWG determined absent */

static scpi_result_t core_tst_q(scpi_t *ctx)
{
	char id[FPGA_IDENT_LEN + 1];
	uint8_t ver, page[UFM_PAGE_BYTES];
	int32_t bad = 0;

	bad |= fpga_ident(id, &ver) ? TST_FPGA : 0;
	bad |= ufm_read(0, 1, page) ? TST_UFM : 0;
	bad |= dmm_status()->ok ? 0 : TST_DMM;
	bad |= persist_cal_scope()->valid == 1 ? 0 : TST_CAL;
	bad |= unit_id_awg_present() == 0 ? TST_AWG : 0;
	SCPI_ResultInt32(ctx, bad);
	return SCPI_RES_OK;
}

/* *RST: trigger and timebase to defaults, acquisition running. Front-end relays are left alone. */
static scpi_result_t core_rst(scpi_t *ctx)
{
	struct scope_setup d;

	scope_setup_default(&d);
	scope_setup_apply(&d);
	scope_acq_start();
	return SCPI_CoreRst(ctx);
}

#if defined(CONFIG_AW2_STOCK_DFU) || defined(CONFIG_AW2_BOOT_RECOVERY)
/* SYST:DFU: hand over to the bootloader's USB update mode; returns only on failure */
static scpi_result_t syst_dfu(scpi_t *ctx)
{
#if defined(CONFIG_AW2_BOOT_RECOVERY)
	a2k_recovery_enter();
#else
	a2k_stock_dfu_enter();
#endif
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

/* Volts per ADC code of the trigger source at its V/div and probe. */
static float trig_v_per_code(void)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	const unsigned int src = scope_acq_trig_src();

	return a2k_volts_per_code(scope_vdiv_mv(c.ch[src].vdiv)) * (float)scope_probe_x(c.ch[src].probe);
}

static uint16_t trig_gain(void)
{
	return scope_acq_gain_ch(scope_acq_trig_src());
}

/* Position codes the offset DAC adds to the trigger source's data: the level is in those codes. */
static int trig_pos(void)
{
	return scope_acq_vpos_dac(scope_acq_trig_src());
}

/* :TRIGger:EDGe:LEVel <V>: stored as an ADC code, so it rescales if V/div changes. */
static scpi_result_t trig_level(scpi_t *ctx)
{
	float v;
	uint8_t level, edge;

	if (!SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	float code = roundf(A2K_ZERO_CODE + trig_pos() + v / trig_v_per_code());   /* corrected code */

	if (code >= 0 && code <= 255) {
		code = a2k_cal_inv(trig_gain(), (int)code);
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
	SCPI_ResultFloat(ctx, (a2k_cal_fwd(trig_gain(), level) - A2K_ZERO_CODE - trig_pos()) * trig_v_per_code());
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

	if (tb < 0 || tb >= A2K_TB_AW2_COUNT) {   /* above 500 s/div */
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

/* ── waveform + measurements (CH1 only: the capture ring holds one channel) ── */

/* Latest capture into port scratch, at once: settled or not is STAT:OPER:COND? bit 1 (awto-2000#303).
 * -230 only if no capture exists yet. */
bool scpi_frame(scpi_t *ctx)
{
	uint32_t seen = 0;

	if (!scope_acq_latest(&port(ctx)->frame, &seen)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
		return false;
	}
	return true;
}

/* Source parameter: CHAN1 / CHANNEL1, or 2 (V07 backend only). Choice lists can't match these:
 * the parser's short form of "CHANnel1" is "CHAN", without the digit. *ch is left alone if absent. */
bool scpi_source(scpi_t *ctx, scpi_bool_t mandatory, uint8_t *ch)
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
	return scpi_source(ctx, TRUE, &port(ctx)->src) ? SCPI_RES_OK : SCPI_RES_ERR;
}

static scpi_result_t wav_source_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, port(ctx)->src ? "CHAN2" : "CHAN1");
	return SCPI_RES_OK;
}

/* Samples and V/div of channel ch in the port's frame; false (-240) if that channel was not captured. */
bool scpi_chan_data(scpi_t *ctx, uint8_t ch, const uint8_t **s, uint16_t *mv)
{
	const struct scope_frame *f = &port(ctx)->frame;

	if (!scope_frame_has(f, ch)) {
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

static const scpi_choice_def_t s_wav_mode[] = { { "NORMal", 0 }, { "RAW", 1 }, SCPI_CHOICE_LIST_END };

/* :WAVeform:MODE NORMal | RAW. RAW = the aw2 ring (:WAV:DATA?, :WAV:POINts?, :WAV:PREamble?); the V07 backend stays on the frame. */
static scpi_result_t wav_mode(scpi_t *ctx)
{
	int32_t m;

	if (!SCPI_ParamChoice(ctx, s_wav_mode, &m, TRUE)) {
		return SCPI_RES_ERR;
	}
	port(ctx)->raw = m == 1;
	return SCPI_RES_OK;
}

static scpi_result_t wav_mode_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, port(ctx)->raw ? "RAW" : "NORM");
	return SCPI_RES_OK;
}

/* RAW applies when the frame came from the aw2 ring. */
static bool wav_raw(scpi_t *ctx)
{
	return port(ctx)->raw && port(ctx)->frame.ring_ts > 0.0f && fpga_ring_depth() > FPGA_CAPTURE_DEPTH;
}

static scpi_result_t wav_points_q(scpi_t *ctx)
{
	uint32_t n = FPGA_CAPTURE_DEPTH;
	uint32_t seen = 0;

	if (scope_acq_latest(&port(ctx)->frame, &seen)) {
		n = wav_raw(ctx) ? fpga_ring_depth() : FPGA_CAPTURE_DEPTH - port(ctx)->frame.valid_from;   /* roll: real points only */
	}
	SCPI_ResultUInt32(ctx, n);
	return SCPI_RES_OK;
}

/* :WAVeform:PREamble?: format, type, points, count, xinc, xorigin, xref, yinc, yorigin, yref.
 * Rigol: t = (i - xref) * xinc + xorigin; V = (code - yorigin - yref) * yinc. */
static scpi_result_t wav_preamble_q(scpi_t *ctx)
{
	if (!scpi_frame(ctx)) {
		return scpi_qfail(ctx);
	}
	const struct scope_frame *f = &port(ctx)->frame;
	const uint8_t *s;
	uint16_t mv;
	const bool raw = wav_raw(ctx);
	const float xinc = raw ? f->ring_ts : f->ts;
	const uint32_t points = raw ? fpga_ring_depth() : FPGA_CAPTURE_DEPTH - f->valid_from;

	if (!scpi_chan_data(ctx, port(ctx)->src, &s, &mv)) {
		return scpi_qfail(ctx);
	}

	SCPI_ResultInt32(ctx, 0);                      /* BYTE */
	SCPI_ResultInt32(ctx, raw ? 2 : 0);            /* NORMal / RAW */
	SCPI_ResultInt32(ctx, (int32_t)points);
	SCPI_ResultInt32(ctx, 1);
	SCPI_ResultFloat(ctx, xinc);
	SCPI_ResultFloat(ctx, -(float)(raw ? points / 2 : f->trig_idx - f->valid_from) * xinc);   /* time of point 0 from the trigger */
	SCPI_ResultInt32(ctx, 0);
	SCPI_ResultFloat(ctx, a2k_volts_per_code(mv));
	SCPI_ResultInt32(ctx, raw ? 0 : f->vpos[port(ctx)->src]);
	SCPI_ResultInt32(ctx, A2K_ZERO_CODE);
	return SCPI_RES_OK;
}

/* RAW: block header, then each ring chunk as it arrives (no copy of the ring); a short stream is zero padded. */
struct ring_out {
	scpi_t *ctx;
	size_t sent, total;
};

static void ring_emit(const uint8_t *d, size_t n, void *arg)
{
	struct ring_out *o = arg;

	n = MIN(n, o->total - o->sent);
	SCPI_ResultArbitraryBlockData(o->ctx, d, n);
	o->sent += n;
}

static scpi_result_t wav_data_ring(scpi_t *ctx)
{
	static const uint8_t zeros[16];
	struct ring_out o = { .ctx = ctx, .total = fpga_ring_depth() };

	SCPI_ResultArbitraryBlockHeader(ctx, o.total);
	int rc = scope_acq_ring(ring_emit, &o);

	while (o.sent < o.total) {
		const size_t n = MIN(sizeof(zeros), o.total - o.sent);

		SCPI_ResultArbitraryBlockData(ctx, zeros, n);
		o.sent += n;
	}
	if (rc < 0) {
		SCPI_ErrorPush(ctx, rc == -ETIMEDOUT ? SCPI_ERROR_EXECUTION_ERROR : SCPI_ERROR_HARDWARE_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

/* Raw ADC codes, oldest first, trigger at sample FPGA_CAPTURE_DEPTH / 2 (:WAV:MODE RAW: the ring, trigger at depth / 2). */
static scpi_result_t wav_data_q(scpi_t *ctx)
{
	const uint8_t *s;
	uint16_t mv;

	if (!scpi_frame(ctx) || !scpi_chan_data(ctx, port(ctx)->src, &s, &mv)) {
		/* a binary-block client can't parse 9.9e37: empty block, error queued */
		SCPI_ResultArbitraryBlock(ctx, "", 0);
		ctx->first_output = FALSE;
		return SCPI_RES_ERR;
	}
	if (wav_raw(ctx)) {
		return wav_data_ring(ctx);
	}
	SCPI_ResultArbitraryBlock(ctx, s + port(ctx)->frame.valid_from, FPGA_CAPTURE_DEPTH - port(ctx)->frame.valid_from);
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
	{ .pattern = "*OPC?", .callback = scpi_opc_q },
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
#if defined(CONFIG_AW2_STOCK_DFU) || defined(CONFIG_AW2_BOOT_RECOVERY)
	{ .pattern = "SYSTem:DFU", .callback = syst_dfu },
#endif
	{ .pattern = "STATus:QUEStionable[:EVENt]?", .callback = SCPI_StatusQuestionableEventQ },
	{ .pattern = "STATus:QUEStionable:ENABle", .callback = SCPI_StatusQuestionableEnable },
	{ .pattern = "STATus:QUEStionable:ENABle?", .callback = SCPI_StatusQuestionableEnableQ },
	{ .pattern = "STATus:PRESet", .callback = SCPI_StatusPreset },
	{ .pattern = "STATus:OPERation:CONDition?", .callback = scpi_oper_cond_q },
	/* Rigol DS1000Z subset */
	{ .pattern = "RUN", .callback = run },
	{ .pattern = "STOP", .callback = stop },
	{ .pattern = "TRIGger:EDGe:SLOPe", .callback = trig_slope },
	{ .pattern = "TRIGger:EDGe:SLOPe?", .callback = trig_slope_q },
	{ .pattern = "TRIGger:EDGe:LEVel", .callback = trig_level },
	{ .pattern = "TRIGger:EDGe:LEVel?", .callback = trig_level_q },
	{ .pattern = "TIMebase[:MAIN]:SCALe", .callback = tim_scale },
	{ .pattern = "TIMebase[:MAIN]:SCALe?", .callback = tim_scale_q },
	{ .pattern = "WAVeform:SOURce", .callback = wav_source },
	{ .pattern = "WAVeform:SOURce?", .callback = wav_source_q },
	{ .pattern = "WAVeform:FORMat", .callback = wav_format },
	{ .pattern = "WAVeform:FORMat?", .callback = wav_format_q },
	{ .pattern = "WAVeform:MODE", .callback = wav_mode },
	{ .pattern = "WAVeform:MODE?", .callback = wav_mode_q },
	{ .pattern = "WAVeform:POINts?", .callback = wav_points_q },
	{ .pattern = "WAVeform:PREamble?", .callback = wav_preamble_q },
	{ .pattern = "WAVeform:DATA?", .callback = wav_data_q },
	SCPI_SCOPE_COMMANDS
	SCPI_MISC_COMMANDS
#if defined(CONFIG_AW2_DMM)
	{ .pattern = "DMM:FUNCtion", .callback = scpi_dmm_func },
	{ .pattern = "DMM:FUNCtion?", .callback = scpi_dmm_func_q },
	{ .pattern = "DMM:MEASure?", .callback = scpi_dmm_meas_q },
	{ .pattern = "DMM:HOLD", .callback = scpi_dmm_hold },
	{ .pattern = "DMM:HOLD?", .callback = scpi_dmm_hold_q },
#endif
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate][:AMPLitude]", .callback = scpi_awg_volt },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate][:AMPLitude]?", .callback = scpi_awg_volt_q },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate]:OFFSet", .callback = scpi_awg_offs },
	{ .pattern = "SOURce:VOLTage[:LEVel][:IMMediate]:OFFSet?", .callback = scpi_awg_offs_q },
	{ .pattern = "OUTPut[:STATe]", .callback = scpi_awg_output },
	{ .pattern = "OUTPut[:STATe]?", .callback = scpi_awg_output_q },
	{ .pattern = "SOURce:ARB#:DATA", .callback = scpi_awg_arb_data },
	{ .pattern = "SOURce:PCOMp[:STATe]", .callback = scpi_pcomp },
	{ .pattern = "SOURce:PCOMp[:STATe]?", .callback = scpi_pcomp_q },
	{ .pattern = "SOURce:FUNCtion[:SHAPe]", .callback = scpi_awg_func },
	{ .pattern = "SOURce:FUNCtion[:SHAPe]?", .callback = scpi_awg_func_q },
	{ .pattern = "SOURce:FREQuency[:FIXed]", .callback = scpi_awg_freq },
	{ .pattern = "SOURce:FREQuency[:FIXed]?", .callback = scpi_awg_freq_q },
	{ .pattern = "SOURce:FUNCtion:SQUare:DCYCle", .callback = scpi_awg_dcycle },
	{ .pattern = "SOURce:FUNCtion:SQUare:DCYCle?", .callback = scpi_awg_dcycle_q },
	{ .pattern = "SOURce:FUNCtion:RAMP:SYMMetry", .callback = scpi_awg_symm },
	{ .pattern = "SOURce:FUNCtion:RAMP:SYMMetry?", .callback = scpi_awg_symm_q },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:RISE", .callback = scpi_awg_trap_rise },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:RISE?", .callback = scpi_awg_trap_rise_q },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:HIGH", .callback = scpi_awg_trap_high },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:HIGH?", .callback = scpi_awg_trap_high_q },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:FALL", .callback = scpi_awg_trap_fall },
	{ .pattern = "SOURce:FUNCtion:TRAPezoid:FALL?", .callback = scpi_awg_trap_fall_q },
	SCPI_CMD_LIST_END
};
