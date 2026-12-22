/* aw2_gateware AFE: V/div table, latching-relay set, last-applied state per channel. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include "fpga_priv.h"
#include "a2k/util/hexarg.h"
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

#define AFE_PULSE_MS  FPGA_AFE_PULSE_MS
#define AFE_SETTLE_MS FPGA_AFE_SETTLE_MS

/* V/div -> RANGE[7:5] + relay coil, OEM table (docs/hantek/fpga-spi.md §3). */
static const struct {
	uint16_t mv;
	uint8_t  cfg;
} s_vdiv[] = {
	{ 10, 0x81 },   { 20, 0xC1 },   { 50, 0x21 },   { 100, 0x01 },  { 200, 0x61 },
	{ 500, 0x88 },  { 1000, 0xC8 }, { 2000, 0x48 }, { 5000, 0x08 }, { 10000, 0x68 },
};

int fpga_afe_cfg(const struct fpga_afe *a, uint8_t *cfg)
{
	for (size_t i = 0; i < ARRAY_SIZE(s_vdiv); i++) {
		if (s_vdiv[i].mv == a->mv_per_div) {
			*cfg = s_vdiv[i].cfg | (a->dc ? FPGA_AFE_DC : 0) |
			       (a->bw_limit ? FPGA_AFE_BW_LIMIT : 0) | (a->gnd ? FPGA_AFE_RANGE_GND : 0) | (a->off ? FPGA_AFE_CH_OFF : 0);
			return 0;
		}
	}
	return -EINVAL;
}

uint16_t fpga_afe_vdiv_ceil(uint32_t mv)
{
	for (size_t i = 0; i < ARRAY_SIZE(s_vdiv); i++) {
		if (s_vdiv[i].mv >= mv) {
			return s_vdiv[i].mv;
		}
	}
	return 0;
}

int fpga_afe_set(unsigned int ch, uint8_t cfg)
{
	if (ch > 1) {
		return -EINVAL;
	}
	const uint16_t reg = FPGA_REG_AFE1 + ch;
	struct a2k_afe_step st[2];
	size_t n = a2k_afe_relay_seq(cfg, st);
	int rc = 0;

	for (size_t i = 0; i < n && rc == 0; i++) {
		rc = fpga_write(reg, &st[i].value, 1);
		if (rc == 0 && st[i].wait_pulse) {
			k_msleep(AFE_PULSE_MS);
		}
		if (rc == 0 && st[i].wait_settle) {
			k_msleep(AFE_SETTLE_MS);
		}
	}
	return rc;
}

/* Coil bits cleared, one write, no waits: the relay stays latched. */
static int afe_hold(unsigned int ch, uint8_t cfg)
{
	const uint8_t held = cfg & (uint8_t)~FPGA_AFE_COILS;

	return fpga_write(FPGA_REG_AFE1 + ch, &held, 1);
}

/* Last applied settings per channel; relays latch, so the power-up state is unknown. */
static struct fpga_afe s_afe[2];
static bool s_afe_known[2];
static K_MUTEX_DEFINE(s_afe_lock);

static uint8_t s_afe_cfg[2];   /* cfg byte of the last applied settings */
static uint32_t s_afe_pulses[2];

uint32_t fpga_afe_pulses(unsigned int ch)
{
	return ch < 2 ? s_afe_pulses[ch] : 0;
}

static bool s_afe_fail[2];   /* test hook: that channel's relay write fails (shell `fpga afe_fail`) */

void fpga_afe_test_fail(unsigned int ch, bool on)
{
	if (ch < 2) {
		s_afe_fail[ch] = on;
	}
}

int fpga_afe_apply(unsigned int ch, const struct fpga_afe *a)
{
	uint8_t cfg;
	int rc = ch > 1 ? -EINVAL : fpga_afe_cfg(a, &cfg);

	if (rc) {
		return rc;
	}
	k_mutex_lock(&s_afe_lock, K_FOREVER);
	const enum a2k_afe_act act = a2k_afe_plan(s_afe_known[ch], s_afe_cfg[ch], cfg);

	s_afe_known[ch] = false;   /* a failed write leaves the relays unknown */
	if (s_afe_fail[ch]) {
		rc = -EIO;
	} else if (act == A2K_AFE_SKIP) {
		rc = 0;
	} else if (act == A2K_AFE_HOLD) {
		rc = afe_hold(ch, cfg);
	} else {
		rc = fpga_afe_set(ch, cfg);
		s_afe_pulses[ch] += rc == 0 && (cfg & FPGA_AFE_COILS);
	}
	if (rc == 0) {
		s_afe[ch] = *a;
		s_afe_cfg[ch] = cfg;
		s_afe_known[ch] = true;
#ifdef CONFIG_AW2_UFM
		persist_settings_touch();
		const struct persist_cal_scope *c = persist_cal_scope();
		const int step = a2k_cal_step(a->mv_per_div);

		if (c->valid && step >= 0 && c->dac[ch][step]) {   /* zero the 0 V code for this range */
			rc = fpga_offset_set(ch, c->dac[ch][step]);
		}
#endif
	}
	k_mutex_unlock(&s_afe_lock);
	return rc;
}

int fpga_afe_get(unsigned int ch, struct fpga_afe *a)
{
	int rc = -ENODATA;

	if (ch > 1) {
		return -EINVAL;
	}
	k_mutex_lock(&s_afe_lock, K_FOREVER);
	if (s_afe_known[ch]) {
		*a = s_afe[ch];
		rc = 0;
	}
	k_mutex_unlock(&s_afe_lock);
	return rc;
}

#endif /* CONFIG_AW2_FPGA */
