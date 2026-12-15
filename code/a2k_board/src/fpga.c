/* aw2_gateware SPI-v2 link: capture and init/status. Transport: fpga_frame.c. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <zephyr/logging/log.h>
#include "a2k_board/drv.h"
#include "fpga_priv.h"

LOG_MODULE_REGISTER(a2k_fpga, LOG_LEVEL_INF);

/* STATUS polls before giving up on a freeze. The socket co-sim test freezes within this
 * bound; on hardware the wait depends on the input signal (trigger modes come later). */
#define CAPTURE_POLLS 16

static a2k_drv_t s_status = { .name = "fpga" };

int fpga_capture(const struct fpga_trigger *trig, uint8_t *wp_trig)
{
	const uint8_t tcfg[] = { trig->edge, trig->level, trig->hyst };
	const uint8_t arm = 1;
	uint8_t st = 0;
	int rc;

	rc = fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));
	rc = rc ?: fpga_write(FPGA_REG_DECIM, &trig->decim, 1);
	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, &trig->post, 1);
	rc = rc ?: fpga_write(FPGA_REG_CTRL, &arm, 1);
	for (int i = 0; rc == 0 && i < CAPTURE_POLLS; i++) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			return fpga_read(FPGA_REG_WPTRIG, wp_trig, 1);
		}
	}
	if (rc == 0) {
		LOG_DBG("fpga: capture not frozen after %d status polls (status=0x%02x)",
			CAPTURE_POLLS, st);
		rc = -ETIMEDOUT;
	}
	return rc;
}

int fpga_init(void)
{
	uint8_t alive = 0;
	uint8_t st = 0;

	s_status.enabled = true;
	if (!spi_is_ready_dt(&fpga_spi)) {
		LOG_ERR("fpga: SPI1 not ready");
		return -ENODEV;
	}
	int rc = fpga_read(FPGA_REG_UNMAPPED, &alive, 1);

	rc = rc ?: fpga_read(FPGA_REG_STATUS, &st, 1);
	if (rc || alive != FPGA_UNMAPPED_VALUE) {
		LOG_WRN("fpga: no aw2_gateware on SPI1 (rc=%d probe=0x%02x, want 0x%02x)",
			rc, alive, FPGA_UNMAPPED_VALUE);
		return rc ? rc : -ENODEV;
	}
	s_status.ok = true;
	LOG_INF("fpga: aw2_gateware alive on SPI1 (status=0x%02x)", st);
	return 0;
}

const a2k_drv_t *fpga_status(void) { return &s_status; }

#endif /* CONFIG_AW2_FPGA */
