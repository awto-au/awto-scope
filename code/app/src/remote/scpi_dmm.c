/* SCPI DMM subsystem: DMM:FUNCtion, DMM:FUNCtion?, DMM:MEASure? (docs/hantek/scpi.md). */
#include "remote/scpi_dmm.h"

#if defined(CONFIG_AW2_DMM)
#include <math.h>
#include "a2k_board/dmm.h"
#include "a2k/dsp/scale.h"

#define DMM_INVALID_VALUE 9.9e37f   /* Rigol "not available"; also sent for OL */

static const scpi_choice_def_t s_funcs[] = {
	{ "DCV", DMM_FN_DCV }, { "ACV", DMM_FN_ACV }, { "MV", DMM_FN_MV },
	{ "OHM", DMM_FN_OHM }, { "CONTinuity", DMM_FN_CONT }, { "DIODe", DMM_FN_DIODE },
	{ "CAPacitance", DMM_FN_CAP }, { "DCA", DMM_FN_DCA }, { "ACA", DMM_FN_ACA },
	{ "DCMA", DMM_FN_DCMA }, { "ACMA", DMM_FN_ACMA }, SCPI_CHOICE_LIST_END
};

/* DMM:FUNCtion <name>: same path as the DMM screen; current modes pass the voltage guard. */
scpi_result_t scpi_dmm_func(scpi_t *ctx)
{
	int32_t f;

	if (!SCPI_ParamChoice(ctx, s_funcs, &f, TRUE)) {
		return SCPI_RES_ERR;
	}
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

/* *OPC?: 1 once pending operations end; a DMM function switch (with its guard) is one. -200 on expiry. */
scpi_result_t scpi_opc_q(scpi_t *ctx)
{
	if (dmm_switch_wait()) {
		SCPI_ErrorPush(ctx, SCPI_ERROR_EXECUTION_ERROR);
	}
	return SCPI_CoreOpcQ(ctx);
}

/* DMM:MEASure?: latest reading in base units (V, A, Ohm, F, Hz); 9.9e37 if none or OL. */
scpi_result_t scpi_dmm_meas_q(scpi_t *ctx)
{
	struct dmm_reading r;
	float v = DMM_INVALID_VALUE;

	if (dmm_reading_get(&r, NULL) == 0 && r.status == DMM_OK) {
		v = (float)r.count * a2k_pow10f(r.exp10);
	} else {
		SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_CORRUPT);
	}
	SCPI_ResultFloat(ctx, v);
	return SCPI_RES_OK;
}

#endif /* CONFIG_AW2_DMM */
