/* aw2_gateware SPI-v2 frame transport: fpga_read / fpga_write. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <string.h>
#include <a2k_board/spi1.h>
#include "fpga_priv.h"

const struct spi_dt_spec fpga_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

uint8_t fpga_tx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
uint8_t fpga_rx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
K_MUTEX_DEFINE(fpga_lock);
bool fpga_efb;   /* marker framing for reads, set after loading the AW2G image */

static int frame(uint8_t cmd, uint16_t addr, const uint8_t *wr, uint8_t *rd, size_t n)
{
	if (n > FPGA_MAX_BURST) {
		return -EINVAL;
	}
	k_mutex_lock(&fpga_lock, K_FOREVER);
	fpga_tx[0] = cmd;
	fpga_tx[1] = addr >> 8;
	fpga_tx[2] = addr & 0xFF;
	if (wr) {
		memcpy(&fpga_tx[HDR_LEN], wr, n);
	} else {
		memset(&fpga_tx[HDR_LEN], 0xFF, n);
	}
	size_t lead = (fpga_efb && cmd == CMD_READ) ? EFB_MAX_DUMMY : 0;

	memset(&fpga_tx[HDR_LEN + n], 0xFF, lead);
	const struct spi_buf tb = { .buf = fpga_tx, .len = HDR_LEN + lead + n };
	const struct spi_buf rb = { .buf = fpga_rx, .len = HDR_LEN + lead + n };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };
	int rc = aw2_spi1_transceive(&fpga_spi, &txs, &rxs);

	if (rc == 0 && rd && lead) {
		size_t m = HDR_LEN;

		while (m < HDR_LEN + lead && fpga_rx[m] != 0x00) {
			m++;
		}
		if (m == HDR_LEN + lead) {
			rc = -ENODEV;   /* no 00 marker within EFB_MAX_DUMMY bytes */
		} else {
			memcpy(rd, &fpga_rx[m + 1], n);
		}
	} else if (rc == 0 && rd) {
		memcpy(rd, &fpga_rx[HDR_LEN], n);
	}
	k_mutex_unlock(&fpga_lock);
	return rc;
}

/* Config registers (pages 1C..1E) are write-only in the gateware: reads come from this copy (awto-2000#316).
 * STATUS 1C00 and WPTRIG 1C04 are live. */
#define CFG_PAGE0 0x1Cu
#define CFG_PAGES 3u
#define CFG_BYTES 0x40u
static uint8_t s_cfg[CFG_PAGES][CFG_BYTES];

static bool cfg_range(uint16_t addr, size_t n)
{
	const unsigned int pg = (addr >> 8) - CFG_PAGE0;

	return fpga_efb && pg < CFG_PAGES && (addr & 0xFFu) + n <= CFG_BYTES;
}

void fpga_cfg_reset(void)
{
	k_mutex_lock(&fpga_lock, K_FOREVER);
	memset(s_cfg, 0, sizeof(s_cfg));
	s_cfg[0][0x11] = 128;                  /* trigger level */
	s_cfg[0][0x12] = 4;                    /* hysteresis */
	s_cfg[0][0x18] = 30;                   /* post-trigger samples */
	s_cfg[1][0x02] = 31;                   /* AFE shift divider */
	s_cfg[1][0x11] = s_cfg[1][0x13] = 0x80; /* offset PWM words 0x8000 */
	s_cfg[2][0x29] = 0x78;                 /* AWG gain 15/16 */
	s_cfg[2][0x2A] = 0xF0;                 /* AWG offset 0x7FFF */
	s_cfg[2][0x2B] = 0x7F;
	k_mutex_unlock(&fpga_lock);
}

int fpga_read(uint16_t addr, uint8_t *buf, size_t n)
{
	const bool hw = addr < 0x1C08u + n && addr + n > 0x1C00u;   /* STATUS / WPTRIG neighbourhood */

	if (!hw && cfg_range(addr, n)) {
		k_mutex_lock(&fpga_lock, K_FOREVER);
		memcpy(buf, &s_cfg[(addr >> 8) - CFG_PAGE0][addr & 0xFFu], n);
		k_mutex_unlock(&fpga_lock);
		return 0;
	}
	return frame(CMD_READ, addr, NULL, buf, n);
}

int fpga_write(uint16_t addr, const uint8_t *buf, size_t n)
{
	int rc = frame(CMD_WRITE, addr, buf, NULL, n);

	if (rc == 0 && cfg_range(addr, n)) {
		k_mutex_lock(&fpga_lock, K_FOREVER);
		memcpy(&s_cfg[(addr >> 8) - CFG_PAGE0][addr & 0xFFu], buf, n);
		k_mutex_unlock(&fpga_lock);
	}
	return rc;
}

#endif /* CONFIG_AW2_FPGA */
