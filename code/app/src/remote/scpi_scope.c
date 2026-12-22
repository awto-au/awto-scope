/* SCPI scope commands: channel / trigger / timebase setup through scope_cfg, and the 19 stock
 * measurements. Command list and units: docs/hantek/scpi.md. */
#include "remote/scpi_scope.h"
#include "remote/scpi_port.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include "meter.h"
#include "a2k/dsp/meas_all.h"
#include "a2k/dsp/scale.h"
#include "scope_autoset.h"
#include "scope_cfg.h"

#ifndef SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE
#define SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE (-114)
#endif
#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif
#ifndef SCPI_ERROR_HARDWARE_ERROR
#define SCPI_ERROR_HARDWARE_ERROR (-240)
#endif
#ifndef SCPI_ERROR_DATA_CORRUPT
#define SCPI_ERROR_DATA_CORRUPT (-230)
#endif

#define RIGOL_INVALID 9.9e37f   /* Rigol's "measurement not available" value */

/* Channel from the header suffix (CHANnel<n>), 0-based; pushes -114 if not 1 or 2. */
static bool channel(scpi_t *ctx, unsigned int *ch)
{
	int32_t n;

	SCPI_CommandNumbers(ctx, &n, 1, 1);
	if (n < 1 || n > SCOPE_CHANNELS) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_HEADER_SUFFIX_OUTOFRANGE);
		return false;
	}
	*ch = (unsigned int)n - 1u;
	return true;
}

static struct scope_ch_cfg chcfg(unsigned int ch)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	return c.ch[ch];
}

/* :CHANnel<n>:SCALe <V/div>: rounds up to the next OEM step (Rigol rounds too). */
scpi_result_t scpi_chan_scale(scpi_t *ctx)
{
	unsigned int ch;
	scpi_number_t v;

	if (!channel(ctx, &ch) || !SCPI_ParamNumber(ctx, scpi_special_numbers_def, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (v.special || (v.unit != SCPI_UNIT_NONE && v.unit != SCPI_UNIT_VOLT) || !(v.content.value > 0)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	float mvf = v.content.value * 1000.0f * (1.0f - 5e-7f);

	if (mvf > (float)scope_vdiv_mv(SCOPE_VDIV_STEPS - 1)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	scope_ch_set_vdiv(ch, scope_vdiv_step_ceil((uint32_t)ceilf(mvf)));
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_scale_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultFloat(ctx, scope_vdiv_mv(chcfg(ch).vdiv) / 1000.0f);
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_coupling[] = {
	{ "AC", SCOPE_CPL_AC }, { "DC", SCOPE_CPL_DC }, { "GND", SCOPE_CPL_GND }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_chan_coupling(scpi_t *ctx)
{
	unsigned int ch;
	int32_t c;

	if (!channel(ctx, &ch) || !SCPI_ParamChoice(ctx, s_coupling, &c, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_ch_set_coupling(ch, (unsigned int)c);
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_coupling_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultMnemonic(ctx, scope_coupling_name(chcfg(ch).coupling));
	return SCPI_RES_OK;
}

/* :CHANnel<n>:BWLimit 20M|OFF. "20M" is Rigol's token; the 2D82 filter corner is not measured. */
scpi_result_t scpi_chan_bwlimit(scpi_t *ctx)
{
	unsigned int ch;
	const char *s;
	size_t len;

	if (!channel(ctx, &ch) || !SCPI_ParamCharacters(ctx, &s, &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	if (len == 3 && !strncasecmp(s, "20M", 3)) {
		scope_ch_set_bw_limit(ch, true);
	} else if (len == 3 && !strncasecmp(s, "OFF", 3)) {
		scope_ch_set_bw_limit(ch, false);
	} else {
		SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_bwlimit_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultMnemonic(ctx, chcfg(ch).bw_limit ? "20M" : "OFF");
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_display(scpi_t *ctx)
{
	unsigned int ch;
	scpi_bool_t b;

	if (!channel(ctx, &ch) || !SCPI_ParamBool(ctx, &b, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_ch_set_on(ch, b);
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_display_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultBool(ctx, chcfg(ch).on);
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_invert(scpi_t *ctx)
{
	unsigned int ch;
	scpi_bool_t b;

	if (!channel(ctx, &ch) || !SCPI_ParamBool(ctx, &b, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_ch_set_invert(ch, b);
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_invert_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultBool(ctx, chcfg(ch).invert);
	return SCPI_RES_OK;
}

/* :CHANnel<n>:PROBe 1|10|100|1000 (display scaling only) */
scpi_result_t scpi_chan_probe(scpi_t *ctx)
{
	unsigned int ch;
	float x;

	if (!channel(ctx, &ch) || !SCPI_ParamFloat(ctx, &x, TRUE)) {
		return SCPI_RES_ERR;
	}
	for (unsigned int p = 0; p < SCOPE_PROBE_COUNT; p++) {
		if (fabsf(x - (float)scope_probe_x(p)) < 1e-6f) {
			scope_ch_set_probe(ch, p);
			return SCPI_RES_OK;
		}
	}
	SCPI_ErrorPush(ctx, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);
	return SCPI_RES_ERR;
}

scpi_result_t scpi_chan_probe_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultUInt32(ctx, scope_probe_x(chcfg(ch).probe));
	return SCPI_RES_OK;
}

/* Volts per vertical position code of channel ch at its V/div and probe. */
static float vpos_v_per_code(unsigned int ch)
{
	struct scope_ch_cfg h = chcfg(ch);

	return a2k_volts_per_code(scope_vdiv_mv(h.vdiv)) * (float)scope_probe_x(h.probe);
}

/* :CHANnel<n>:OFFSet <V>: trace position, in volts at the current scale. */
scpi_result_t scpi_chan_offset(scpi_t *ctx)
{
	unsigned int ch;
	float v;

	if (!channel(ctx, &ch) || !SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	float codes = roundf(v / vpos_v_per_code(ch));

	if (fabsf(codes) > SCOPE_VPOS_MAX) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	scope_ch_set_vpos(ch, (int)codes);
	return SCPI_RES_OK;
}

scpi_result_t scpi_chan_offset_q(scpi_t *ctx)
{
	unsigned int ch;

	if (!channel(ctx, &ch)) {
		return scpi_qfail(ctx);
	}
	SCPI_ResultFloat(ctx, (float)chcfg(ch).vpos * vpos_v_per_code(ch));
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_sweep[] = {
	{ "AUTO", SCOPE_SWEEP_AUTO }, { "NORMal", SCOPE_SWEEP_NORMAL }, { "SINGle", SCOPE_SWEEP_SINGLE },
	SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_trig_sweep(scpi_t *ctx)
{
	int32_t s;

	if (!SCPI_ParamChoice(ctx, s_sweep, &s, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_set_sweep((unsigned int)s);
	return SCPI_RES_OK;
}

scpi_result_t scpi_trig_sweep_q(scpi_t *ctx)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	SCPI_ResultMnemonic(ctx, c.sweep == SCOPE_SWEEP_AUTO ? "AUTO" : c.sweep == SCOPE_SWEEP_NORMAL ? "NORM" : "SING");
	return SCPI_RES_OK;
}

/* :TRIGger:EDGe:SOURce CHAN1|CHAN2. The V07 design's own source select is not decoded (docs/hantek/trigger.md);
 * this selects which channel the level and the set-to-mid-level key refer to. */
scpi_result_t scpi_trig_source(scpi_t *ctx)
{
	uint8_t ch = 0;

	if (!scpi_source(ctx, TRUE, &ch)) {
		return SCPI_RES_ERR;
	}
	scope_set_trig_src(ch);
	return SCPI_RES_OK;
}

scpi_result_t scpi_trig_source_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, scope_acq_trig_src() ? "CHAN2" : "CHAN1");   /* what the trigger acts on */
	return SCPI_RES_OK;
}

/* Rigol: TD, WAIT, RUN, AUTO, STOP */
scpi_result_t scpi_trig_status_q(scpi_t *ctx)
{
	static const char * const n[] = { "STOP", "AUTO", "WAIT", "TD", "RUN" };

	SCPI_ResultMnemonic(ctx, n[scope_acq_status()]);
	return SCPI_RES_OK;
}

scpi_result_t scpi_trig_force(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	scope_acq_force();
	return SCPI_RES_OK;
}

scpi_result_t scpi_trig_half(scpi_t *ctx)
{
	if (!scpi_frame(ctx)) {
		return SCPI_RES_ERR;
	}
	if (!scope_acq_trigger_50_of(&((struct scpi_port *)ctx->user_context)->frame)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

/* :SINGle: one triggered capture, then stop */
scpi_result_t scpi_single(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	scope_set_sweep(SCOPE_SWEEP_SINGLE);
	scope_acq_start();
	return SCPI_RES_OK;
}

scpi_result_t scpi_autoscale(scpi_t *ctx)
{
	ARG_UNUSED(ctx);
	scope_autoset_start();
	return SCPI_RES_OK;
}

/* Frames only advance while the scope screen feeds autoset, so a plain host sees it complete
 * the next time the screen renders; no SCPI wait. */

/* :TIMebase:OFFSet <s>: trigger point delay, positive = trigger moves left. */
scpi_result_t scpi_tim_offset(scpi_t *ctx)
{
	float t;

	if (!SCPI_ParamFloat(ctx, &t, TRUE)) {
		return SCPI_RES_ERR;
	}
	float tb = (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f;
	float h = roundf(t / tb * SCOPE_HPOS_UNIT);

	int lo, hi;

	scope_acq_hpos_range(&lo, &hi);   /* what the ring can place at this timebase and channel mode */
	if (!(h >= (float)lo && h <= (float)hi)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	scope_set_hpos((int)h);
	return SCPI_RES_OK;
}

scpi_result_t scpi_tim_offset_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, (float)scope_acq_hpos_effective() / SCOPE_HPOS_UNIT * (float)a2k_tb_ns[scope_acq_get_timebase()] * 1e-9f);
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_mode[] = {
	{ "MAIN", SCOPE_DISP_YT }, { "XY", SCOPE_DISP_XY }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_tim_mode(scpi_t *ctx)
{
	int32_t m;

	if (!SCPI_ParamChoice(ctx, s_mode, &m, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_set_disp((unsigned int)m);
	return SCPI_RES_OK;
}

scpi_result_t scpi_tim_mode_q(scpi_t *ctx)
{
	struct scope_cfg c;

	scope_cfg_get(&c);
	SCPI_ResultMnemonic(ctx, c.disp == SCOPE_DISP_XY ? "XY" : scope_acq_get_timebase() >= A2K_TB_ROLL_FIRST ? "ROLL" : "MAIN");
	return SCPI_RES_OK;
}

/* Many-frame meter readings (meter.h), after the 19 single-record items. */
enum { ITEM_VDC = A2K_M_COUNT, ITEM_VACRMS, ITEM_VTRMS, ITEM_MFREQ };

/* Rigol item names; the stock-only items (VMID, PWIDth, NWIDth, NDUTy, OVERshoot, PREShoot) follow the same style. */
static const scpi_choice_def_t s_items[] = {
	{ "VMAX", A2K_M_MAX }, { "VMIN", A2K_M_MIN }, { "VPP", A2K_M_PKPK }, { "VTOP", A2K_M_VTOP },
	{ "VBASe", A2K_M_VBASE }, { "VAMP", A2K_M_VAMP }, { "VAVG", A2K_M_MEAN }, { "VRMS", A2K_M_RMS },
	{ "VMID", A2K_M_VMID }, { "OVERshoot", A2K_M_OVERSHOOT }, { "PREShoot", A2K_M_PRESHOOT },
	{ "PERiod", A2K_M_PERIOD }, { "FREQuency", A2K_M_FREQ }, { "RTIMe", A2K_M_RISE },
	{ "FTIMe", A2K_M_FALL }, { "PWIDth", A2K_M_PWIDTH }, { "NWIDth", A2K_M_NWIDTH },
	{ "PDUTy", A2K_M_PDUTY }, { "NDUTy", A2K_M_NDUTY },
	{ "VDC", ITEM_VDC }, { "VACRMS", ITEM_VACRMS }, { "VTRMS", ITEM_VTRMS }, { "MFREQuency", ITEM_MFREQ },
	SCPI_CHOICE_LIST_END
};


/* VDC VACRMS VTRMS MFREQ: [,CHANn[,frames]] (docs/hantek/scpi.md). */
static scpi_result_t meas_meter(scpi_t *ctx, int32_t item)
{
	uint8_t ch = ((struct scpi_port *)ctx->user_context)->src;
	int32_t frames = METER_FRAMES_DEFAULT;
	struct meter_reading r;

	if (!scpi_source(ctx, FALSE, &ch)) {
		return SCPI_RES_ERR;
	}
	if (!SCPI_ParamInt32(ctx, &frames, FALSE) && SCPI_ParamErrorOccurred(ctx)) {
		return SCPI_RES_ERR;
	}
	if (frames < 1 || frames > (int32_t)A2K_METER_MAX_FRAMES) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
		return SCPI_RES_ERR;
	}
	int rc = meter_read(ch, (unsigned)frames, &r, &((struct scpi_port *)ctx->user_context)->frame);

	if (rc) {
		SCPI_ErrorPush(ctx, rc == -ENODEV ? SCPI_ERROR_HARDWARE_ERROR : SCPI_ERROR_DATA_CORRUPT);
		return SCPI_RES_ERR;
	}
	float v = RIGOL_INVALID;

	switch (item) {
	case ITEM_VDC:    v = (float)r.dc_uv * 1e-6f; break;
	case ITEM_VACRMS: v = (float)r.acrms_uv * 1e-6f; break;
	case ITEM_VTRMS:  v = (float)r.rms_uv * 1e-6f; break;
	default:          v = r.freq_hz > 0.0f ? r.freq_hz : v; break;
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

/* :MEASure:ITEM? <item>[,CHANnel1|2]: volts (probe included), seconds, Hz; shoots and duties as fractions. */
scpi_result_t scpi_meas_item_q(scpi_t *ctx)
{
	int32_t item;
	struct a2k_meas_all m;

	if (!SCPI_ParamChoice(ctx, s_items, &item, TRUE)) {
		return scpi_qfail(ctx);
	}
	uint8_t ch = ((struct scpi_port *)ctx->user_context)->src;
	const uint8_t *s;
	uint16_t mv;

	if (item >= ITEM_VDC) {
		return meas_meter(ctx, item);
	}
	if (!scpi_source(ctx, FALSE, &ch) || !scpi_frame(ctx) || !scpi_chan_data(ctx, ch, &s, &mv)) {
		return scpi_qfail(ctx);
	}
	const struct scope_frame *f = &((struct scpi_port *)ctx->user_context)->frame;
	struct scope_ch_cfg h = chcfg(ch);
	float vpc = a2k_volts_per_code(mv) * (float)scope_probe_x(h.probe);
	float v = RIGOL_INVALID;
	const char *unit;

	if (FPGA_CAPTURE_DEPTH - f->valid_from < 2) {   /* roll history just started */
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
		return scpi_qfail(ctx);
	}
	scope_frame_meas(f, ch, f->valid_from, FPGA_CAPTURE_DEPTH - f->valid_from, &m);
	if (m.ok[item]) {
		v = a2k_meas_scaled((unsigned int)item, m.v[item], vpc, f->ts, &unit);
		if (unit[0] == '%') {
			v /= 100.0f;
		}
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}
