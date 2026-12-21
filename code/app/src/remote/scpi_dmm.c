/* SCPI DMM subsystem: DMM:FUNCtion, DMM:FUNCtion?, DMM:MEASure? (docs/hantek/scpi.md). */
#include "remote/scpi_dmm.h"

#if defined(CONFIG_AW2_DMM)
#include <errno.h>
#include <math.h>
#include "a2k_board/dmm.h"
#include "a2k/dsp/scale.h"
#include "screens/screen_dmm.h"
#include "scope_acq.h"

#define DMM_INVALID_VALUE 9.9e37f   /* Rigol "not available"; also sent for OL */

static const scpi_choice_def_t s_funcs[] = {
	{ "DCV", DMM_FN_DCV }, { "ACV", DMM_FN_ACV }, { "MV", DMM_FN_MV },
	{ "OHM", DMM_FN_OHM }, { "CONTinuity", DMM_FN_CONT }, { "DIODe", DMM_FN_DIODE },
	{ "CAPacitance", DMM_FN_CAP }, { "DCA", DMM_FN_DCA }, { "ACA", DMM_FN_ACA },
	{ "DCMA", DMM_FN_DCMA }, { "ACMA", DMM_FN_ACMA }, SCPI_CHOICE_LIST_END
};

/* HOLD latch: the reading frozen when hold turned on (the HOLD key may set it first: latched on the next query). */
static struct dmm_reading s_held;
static bool s_held_ok;

/* DMM:FUNCtion <name>: same path as the DMM screen; current modes pass the voltage guard. */
scpi_result_t scpi_dmm_func(scpi_t *ctx)
{
	int32_t f;

	if (!SCPI_ParamChoice(ctx, s_funcs, &f, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_held_ok = false;
	if (dmm_func_set((enum dmm_func)f)) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
		return SCPI_RES_ERR;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_dmm_func_q(scpi_t *ctx)
{
	const char *name = NULL;

	SCPI_ChoiceToName(s_funcs, dmm_func_get(), &name);
	SCPI_ResultMnemonic(ctx, name ? name : "NONE");
	return SCPI_RES_OK;
}

/* *OPC?: 1 once everything has settled: a DMM function switch (guard, sequence, readings agree) and
 * the scope's pending change (awto-2000#303). -200 on expiry of either. */
scpi_result_t scpi_opc_q(scpi_t *ctx)
{
	if (dmm_switch_wait() || scope_acq_settle_wait()) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
		/* libscpi omits the reply terminator when an error is set, so the host waits out its own timeout (#337) */
		ctx->first_output = FALSE;
		SCPI_ResultInt32(ctx, 0);
		return SCPI_RES_OK;
	}
	return SCPI_CoreOpcQ(ctx);
}

/* STATus:OPERation:CONDition?: bit 1 SETTling (SCPI-99) while the scope or DMM is settling after a change.
 * Queries never wait for it; the caller polls this or sends *OPC? (awto-2000#303). */
scpi_result_t scpi_oper_cond_q(scpi_t *ctx)
{
	SCPI_ResultInt32(ctx, (scope_acq_settling() || dmm_settling()) ? SCPI_OPER_SETTLING : 0);
	return SCPI_RES_OK;
}

/* DMM:MEASure?: latest reading at once, settled or not (STAT:OPER:COND? bit 1, awto-2000#303), in base units (V, A, Ohm, F, Hz); 9.9e37 if none or OL (-230 only if none). */
scpi_result_t scpi_dmm_meas_q(scpi_t *ctx)
{
	struct dmm_reading r;
	float v = DMM_INVALID_VALUE;
	bool ok;

	if (!screen_dmm_hold()) {
		s_held_ok = false;
	} else if (!s_held_ok) {
		int hrc = dmm_reading_get(&s_held, NULL);

		s_held_ok = hrc == 0 || hrc == -EOVERFLOW;   /* OL decodes as -EOVERFLOW */
	}
	if (s_held_ok) {
		r = s_held;
		ok = true;
	} else {
		int rc = dmm_reading_get(&r, NULL);

		ok = rc == 0 || rc == -EOVERFLOW;
	}
	if (ok && r.status == DMM_OK) {
		v = (float)r.count * a2k_pow10f(r.exp10);
	} else if (!(ok && r.status == DMM_OVERLOAD)) {   /* OL is a valid reading: 9.9e37, no error */
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

/* DMM:HOLD ON|OFF: same state as the HOLD key; MEAS? returns the frozen reading. */
scpi_result_t scpi_dmm_hold(scpi_t *ctx)
{
	scpi_bool_t on;

	if (!SCPI_ParamBool(ctx, &on, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_held_ok = false;
	screen_dmm_hold_set(on);
	if (on) {
		int hrc = dmm_reading_get(&s_held, NULL);

		s_held_ok = hrc == 0 || hrc == -EOVERFLOW;   /* OL decodes as -EOVERFLOW */
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_dmm_hold_q(scpi_t *ctx)
{
	SCPI_ResultBool(ctx, screen_dmm_hold());
	return SCPI_RES_OK;
}

#endif /* CONFIG_AW2_DMM */
