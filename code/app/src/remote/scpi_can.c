/* SCPI CAN subsystem (awto-2000#391, docs/hantek/scpi.md): the `can` shell's functions. */
#include <zephyr/kernel.h>

#ifdef CONFIG_AW2_CAN_MODE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "a2k_board/supervisor.h"
#include "a2k_board/fpga_image.h"
#include "can_mode.h"
#include "screens/keys.h"
#include "remote/scpi_can.h"

static const scpi_choice_def_t s_in[] = { { "DIFF", CAN_IN_DIFF }, { "CH1", CAN_IN_CH1 }, { "CH2", CAN_IN_CH2 }, SCPI_CHOICE_LIST_END };
static const scpi_choice_def_t s_rate[] = { { "R1M", 0 }, { "R500K", 1 }, { "R250K", 2 }, { "R125K", 3 }, { "AUTO", 4 }, SCPI_CHOICE_LIST_END };

static scpi_result_t res(scpi_t *ctx, int rc)
{
	if (rc) {
		SCPI_ErrorPush(ctx, rc == -EINVAL ? A2K_ERR_DATA_OUT_OF_RANGE : A2K_ERR_HARDWARE_ERROR);
	}
	return rc ? SCPI_RES_ERR : SCPI_RES_OK;
}

/* Same entry as Menu > CAN: the UI thread opens the screen, which loads the image (image load + 2 relay pulses + offset settle < 1 s, x3). */
static scpi_result_t post_wait(scpi_t *ctx, uint8_t key, bool want)
{
	int n = 0;

	supervisor_post(MSG_KEYPAD, key);
	while (can_is_open() != want && n++ < 300) {
		k_msleep(10);
	}
	return res(ctx, can_is_open() == want ? 0 : -EIO);
}

scpi_result_t scpi_can_open(scpi_t *ctx)
{
	if (!can_is_open() && !fpga_img_info(FPGA_IMG_CAN, NULL, NULL)) {   /* no image: fail now, not after the 3 s wait */
		SCPI_ErrorPush(ctx, A2K_ERR_HARDWARE_MISSING);
		return SCPI_RES_ERR;
	}
	return post_wait(ctx, UI_CAN_OPEN, true);
}
scpi_result_t scpi_can_close(scpi_t *ctx) { return post_wait(ctx, UI_CAN_CLOSE, false); }

/* Result: open, frames, ok, err, fpga_drop, ring_lost, rate index, locked. */
scpi_result_t scpi_can_stat_q(scpi_t *ctx)
{
	struct can_stats s;

	can_stats(&s);
	const uint32_t v[] = { s.open, s.frames, s.ok, s.err, s.fpga_drop, s.ring_lost, s.rate, s.locked };

	for (unsigned int i = 0; i < ARRAY_SIZE(v); i++) {
		SCPI_ResultInt32(ctx, v[i]);
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_can_rate(scpi_t *ctx)
{
	int32_t v;

	return SCPI_ParamChoice(ctx, s_rate, &v, TRUE) ? res(ctx, can_set_rate(v)) : SCPI_RES_ERR;
}

scpi_result_t scpi_can_input(scpi_t *ctx)
{
	int32_t v;

	return SCPI_ParamChoice(ctx, s_in, &v, TRUE) ? res(ctx, can_set_input(v)) : SCPI_RES_ERR;
}

scpi_result_t scpi_can_frame_q(scpi_t *ctx)
{
	struct a2k_can_frame f;
	char b[96] = "";

	if (can_frame_next(&f)) {
		can_frame_line(b, sizeof(b), &f);
	}
	SCPI_ResultText(ctx, b);
	return SCPI_RES_OK;
}

/* Result: rc, input, bit ns, Vdiff rec/dom, CM rec/dom, rise, fall, skew ns, overshoot H, undershoot L mV, then value, result (1 pass 2 fail) per check. */
scpi_result_t scpi_can_health_q(scpi_t *ctx)
{
	static struct can_health h;
	const int rc = can_health(&h);
	const int32_t v[] = { rc, h.input, h.bit_ns, h.vd_rec, h.vd_dom, h.cm_rec, h.cm_dom, h.rise_ns, h.fall_ns, h.skew_ns, h.over_h_mv,
			      h.under_l_mv };

	for (unsigned int i = 0; i < ARRAY_SIZE(v); i++) {
		SCPI_ResultInt32(ctx, v[i]);
	}
	for (unsigned int i = 0; !rc && i < h.nchk; i++) {
		SCPI_ResultInt32(ctx, h.chk[i].val);
		SCPI_ResultInt32(ctx, h.chk[i].res);
	}
	return SCPI_RES_OK;
}

scpi_result_t scpi_can_find_q(scpi_t *ctx)
{
	char m[160];
	const int rc = can_find(m, sizeof(m));

	SCPI_ResultInt32(ctx, rc);
	SCPI_ResultText(ctx, m);
	return SCPI_RES_OK;
}
#endif
