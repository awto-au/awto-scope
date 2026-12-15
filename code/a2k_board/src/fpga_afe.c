/* aw2_gateware AFE: V/div table, latching-relay set, last-applied state per channel. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include "fpga_priv.h"
#include "a2k/util/hexarg.h"
#ifdef CONFIG_AW2_STOCK_FPGA
#include "a2k_board/stock_fpga.h"
#endif
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

/* Latching AFE relay: coil on for PULSE, off, then SETTLE before the next change. OEM
 * fw_fpga_ch1_frontend values; relay part unidentified. Shorter timing: awto-2000#225. */
#define AFE_PULSE_MS  50
#define AFE_SETTLE_MS 50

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
			       (a->bw_limit ? FPGA_AFE_BW_LIMIT : 0) | (a->gnd ? FPGA_AFE_RANGE_GND : 0);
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
#ifdef CONFIG_AW2_STOCK_FPGA
	if (!fpga_status()->ok && stock_fpga_v07()) {
		return stock_fpga_afe_set(ch, cfg);   /* V07 front end: REG 00/01, not SPI-v2 */
	}
#endif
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

/* Last applied settings per channel; relays latch, so the power-up state is unknown. */
static struct fpga_afe s_afe[2];
static bool s_afe_known[2];
static K_MUTEX_DEFINE(s_afe_lock);

int fpga_afe_apply(unsigned int ch, const struct fpga_afe *a)
{
	uint8_t cfg;
	int rc = ch > 1 ? -EINVAL : fpga_afe_cfg(a, &cfg);

	if (rc) {
		return rc;
	}
	k_mutex_lock(&s_afe_lock, K_FOREVER);
	s_afe_known[ch] = false;   /* a failed write leaves the relays unknown */
	rc = fpga_afe_set(ch, cfg);
	if (rc == 0) {
		s_afe[ch] = *a;
		s_afe_known[ch] = true;
#ifdef CONFIG_AW2_UFM
		persist_settings_touch();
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
