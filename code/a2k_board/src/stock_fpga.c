/* Hantek V07 design still in the FPGA, before aw2_gateware replaces it: stock-protocol transport,
 * register shadow, live API. Shell commands: stock_fpga_shell.c.
 * Wire protocol per the stock decompile (awto-2000#237): one CS (PA4) per transaction,
 * multi-byte values little-endian, reads clock a dummy byte (stock 0xFF). Diag builds only. */
#include <errno.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/kernel.h>
#include "a2k_board/diag_log.h"
#include "a2k_board/stock_fpga.h"
#include "stock_fpga_priv.h"

static const struct spi_dt_spec s_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

static uint8_t s_dummy[MAX_RX];
uint8_t sfpga_rx[MAX_RX];
uint8_t sfpga_dummy_val = 0xff;
K_MUTEX_DEFINE(sfpga_lock);

/* One CS window: send hdr, then clock n dummy bytes into sfpga_rx. */
int sfpga_xfer(const uint8_t *hdr, size_t hlen, size_t n)
{
	if (n > MAX_RX) {
		return -EINVAL;
	}
	memset(s_dummy, sfpga_dummy_val, n);
	struct spi_buf tb[2] = { { .buf = (void *)hdr, .len = hlen }, { .buf = s_dummy, .len = n } };
	struct spi_buf rb[2] = { { .buf = NULL, .len = hlen }, { .buf = sfpga_rx, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_spi, &txs, &rxs);
}

/* Last value written per register (LE), for the diag text page; the FPGA has no write readback. */
static const uint8_t s_track[] = { 0x00, 0x01, 0x02, 0x03, 0x06, 0x08, 0x0a,
				   0x0c, 0x0e, 0x0f, 0x17, 0x18, 0x1c, 0x1e };
static uint32_t s_shadow[ARRAY_SIZE(s_track)];
static uint16_t s_shadow_valid;
int16_t sfpga_arm_val = -1;
static uint8_t s_afe_coil[2];     /* last front-end write that carried a relay coil bit */

static void note_write(uint8_t reg, const uint8_t *d, size_t n)
{
	for (size_t i = 0; i < ARRAY_SIZE(s_track); i++) {
		if (s_track[i] == reg) {
			uint32_t v = 0;

			for (size_t k = 0; k < MIN(n, 4); k++) {
				v |= (uint32_t)d[k] << (8 * k);
			}
			s_shadow[i] = v;
			s_shadow_valid |= BIT(i);
		}
	}
	if (reg < 2 && n && (d[0] & 0x09)) {
		s_afe_coil[reg] = d[0];
	}
}

int sfpga_write(uint8_t reg, const uint8_t *d, size_t n)
{
	uint8_t hdr[2 + 8] = { ST_WRITE, reg };

	if (n > 8) {
		return -EINVAL;
	}
	memcpy(&hdr[2], d, n);
	int rc = sfpga_xfer(hdr, 2 + n, 0);

	if (rc == 0) {
		note_write(reg, d, n);
	}
	return rc;
}

/* V07 drops ~1 in 200 transactions (reply all 0xFF); reads are idempotent, so retry. Writes have
 * no readback on V07 and cannot be verified, so they are not retried. */
#define READ_TRIES 3
uint32_t sfpga_reads, sfpga_retries, sfpga_noanswer;

static bool all_ff(size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (sfpga_rx[i] != 0xff) {
			return false;
		}
	}
	return true;
}

int sfpga_read(uint8_t reg, size_t n)
{
	const uint8_t hdr[3] = { ST_READ, reg, ST_READ };
	int rc = 0;

	sfpga_reads++;
	for (int t = 0; t < READ_TRIES; t++) {
		rc = sfpga_xfer(hdr, sizeof(hdr), n);
		if (rc || !all_ff(n)) {
			return rc;
		}
		if (t + 1 < READ_TRIES) {
			sfpga_retries++;
		}
	}
	sfpga_noanswer++;   /* genuine 0xFF replies land here too; caller still sees the data */
	return rc;
}

size_t sfpga_read_len(uint8_t reg)
{
	switch (reg) {
	case 0x00: return 1;
	case 0x05: return 8;
	case 0x0c: return 4;
	default:   return 2;   /* 01, 03 */
	}
}

int sfpga_status(uint8_t *st)
{
	int rc = sfpga_read(0x00, 1);

	*st = sfpga_rx[0];
	if (rc == 0) {
		diag_fpga_status_set(*st);
	}
	return rc;
}

/* Coil write cfg, RELAY_MS, held write cfg & 0xf6, RELAY_MS (stock relay double-write). */
int stock_fpga_afe_write(unsigned int ch, uint8_t cfg)
{
	uint8_t held = cfg & 0xf6;

	if (ch < 1 || ch > 2) {
		return -EINVAL;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_write(ch - 1, &cfg, 1);

	k_msleep(RELAY_MS);
	rc = rc ?: sfpga_write(ch - 1, &held, 1);
	k_msleep(RELAY_MS);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

int stock_fpga_ident(uint8_t id[8])
{
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_read(0x05, 8);

	memcpy(id, sfpga_rx, 8);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

int stock_fpga_awg_present(void)
{
	uint8_t st = 0xFF;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_status(&st);

	k_mutex_unlock(&sfpga_lock);
	return (rc || st == 0xFF) ? -1 : !!(st & BIT(6));
}

bool stock_fpga_shadow(uint8_t reg, uint32_t *v)
{
	for (size_t i = 0; i < ARRAY_SIZE(s_track); i++) {
		if (s_track[i] == reg) {
			*v = s_shadow[i];
			return s_shadow_valid & BIT(i);
		}
	}
	return false;
}

int stock_fpga_arm(void) { return sfpga_arm_val; }

int stock_fpga_afe_coil(unsigned int ch) { return ch < 2 ? s_afe_coil[ch] : 0; }

/* Three short reads; a shell command holding the lock (cap waits) must not stall the UI. */
#define LIVE_LOCK_MS 5

int stock_fpga_live(struct stock_live *l)
{
	if (k_mutex_lock(&sfpga_lock, K_MSEC(LIVE_LOCK_MS)) != 0) {
		return -EBUSY;
	}
	int rc = sfpga_status(&l->status);

	rc = rc ?: sfpga_read(0x01, 2);
	l->reg01 = sfpga_rx[0] | (sfpga_rx[1] << 8);
	rc = rc ?: sfpga_read(0x03, 2);
	l->reg03 = sfpga_rx[0] | (sfpga_rx[1] << 8);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}
