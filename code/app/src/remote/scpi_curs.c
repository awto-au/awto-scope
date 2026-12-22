/* :CURSor:* SCPI commands (manual cursors, scope_view). */
#include "remote/scpi_misc.h"
#include "remote/scpi_port.h"
#include "remote/scpi_scope.h"

#include <math.h>
#include <string.h>
#include "scope_cfg.h"
#include "scope_view.h"

#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif
#ifndef SCPI_ERROR_HARDWARE_ERROR
#define SCPI_ERROR_HARDWARE_ERROR (-240)
#endif

static scpi_result_t range_err(scpi_t *ctx)
{
	SCPI_ErrorPush(ctx, SCPI_ERROR_DATA_OUT_OF_RANGE);
	return SCPI_RES_ERR;
}

static bool s_type_time;   /* :CURS:MAN:TYPE while the cursors are off */

static bool cur_time(void)
{
	uint8_t m = scope_view()->cur_mode;

	return m == SCOPE_CUR_OFF ? s_type_time : m == SCOPE_CUR_TIME;
}

static const scpi_choice_def_t s_curs_mode[] = {
	{ "OFF", 0 }, { "MANual", 1 }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_curs_mode(scpi_t *ctx)
{
	int32_t m;

	if (!SCPI_ParamChoice(ctx, s_curs_mode, &m, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_type_time = cur_time();
	scope_view()->cur_mode = !m ? SCOPE_CUR_OFF : s_type_time ? SCOPE_CUR_TIME : SCOPE_CUR_VOLT;
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_mode_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, scope_view()->cur_mode == SCOPE_CUR_OFF ? "OFF" : "MAN");
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_source(scpi_t *ctx)
{
	return scpi_source(ctx, TRUE, &scope_view()->cur_src) ? SCPI_RES_OK : SCPI_RES_ERR;
}

scpi_result_t scpi_curs_source_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, scope_view()->cur_src ? "CHAN2" : "CHAN1");
	return SCPI_RES_OK;
}

static const scpi_choice_def_t s_curs_type[] = {
	{ "VOLTage", 0 }, { "TIME", 1 }, SCPI_CHOICE_LIST_END
};

scpi_result_t scpi_curs_type(scpi_t *ctx)
{
	int32_t t;

	if (!SCPI_ParamChoice(ctx, s_curs_type, &t, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_type_time = t;
	if (scope_view()->cur_mode != SCOPE_CUR_OFF) {
		scope_view()->cur_mode = t ? SCOPE_CUR_TIME : SCOPE_CUR_VOLT;
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_type_q(scpi_t *ctx)
{
	SCPI_ResultMnemonic(ctx, cur_time() ? "TIME" : "VOLT");
	return SCPI_RES_OK;
}

/* One cursor: time / volt axis, A (0) or B (1). Positions are 0..255 across the graticule. */
static scpi_result_t cur_set(scpi_t *ctx, bool time, unsigned int k)
{
	float v;
	struct scope_cfg c;

	if (!SCPI_ParamFloat(ctx, &v, TRUE)) {
		return SCPI_RES_ERR;
	}
	scope_cfg_get(&c);
	int pos = scope_view_cur_pos(&c, time, scope_view()->cur_src, v);

	if (pos < 0) {
		return range_err(ctx);
	}
	scope_view()->cur_pos[time][k] = (uint8_t)pos;
	return SCPI_RES_OK;
}

static float cur_get(bool time, unsigned int k)
{
	struct scope_cfg c;
	const struct scope_view *sv = scope_view();

	scope_cfg_get(&c);
	return scope_view_cur_value(&c, time, sv->cur_src, sv->cur_pos[time][k]);
}

static scpi_result_t cur_q(scpi_t *ctx, bool time, unsigned int k)
{
	SCPI_ResultFloat(ctx, cur_get(time, k));
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_cax(scpi_t *ctx) { return cur_set(ctx, true, 0); }
scpi_result_t scpi_curs_cbx(scpi_t *ctx) { return cur_set(ctx, true, 1); }
scpi_result_t scpi_curs_cay(scpi_t *ctx) { return cur_set(ctx, false, 0); }
scpi_result_t scpi_curs_cby(scpi_t *ctx) { return cur_set(ctx, false, 1); }
scpi_result_t scpi_curs_cax_q(scpi_t *ctx) { return cur_q(ctx, true, 0); }
scpi_result_t scpi_curs_cbx_q(scpi_t *ctx) { return cur_q(ctx, true, 1); }
scpi_result_t scpi_curs_cay_q(scpi_t *ctx) { return cur_q(ctx, false, 0); }
scpi_result_t scpi_curs_cby_q(scpi_t *ctx) { return cur_q(ctx, false, 1); }

scpi_result_t scpi_curs_xdel_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, cur_get(true, 1) - cur_get(true, 0));
	return SCPI_RES_OK;
}

scpi_result_t scpi_curs_ydel_q(scpi_t *ctx)
{
	SCPI_ResultFloat(ctx, cur_get(false, 1) - cur_get(false, 0));
	return SCPI_RES_OK;
}

/* 1 / XDELta; 9.9e37 (Rigol "not available") when the cursors coincide. */
scpi_result_t scpi_curs_ixdel_q(scpi_t *ctx)
{
	float d = cur_get(true, 1) - cur_get(true, 0);

	SCPI_ResultFloat(ctx, d != 0.0f ? 1.0f / d : 9.9e37f);
	return SCPI_RES_OK;
}
