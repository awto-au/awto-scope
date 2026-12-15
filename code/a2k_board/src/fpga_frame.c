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

int fpga_read(uint16_t addr, uint8_t *buf, size_t n)
{
	return frame(CMD_READ, addr, NULL, buf, n);
}

int fpga_write(uint16_t addr, const uint8_t *buf, size_t n)
{
	return frame(CMD_WRITE, addr, buf, NULL, n);
}

#endif /* CONFIG_AW2_FPGA */
