/* `fpga` shell commands for the MachXO2 loader and the probe image runtime SPI link. */
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/sys_io.h>
#include <stdlib.h>
#include <string.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/fpga.h"
#include "machxo2_priv.h"

#ifdef MX2_LOAD_ACTIVE

/* Runtime link (CS = PA4, pin 27 of the FPGA), same device as fpga.c */
static const struct spi_dt_spec s_rt = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

#define s_lock mx2_sspi_lock   /* one SSPI owner for UFM, cfg and load */

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	struct mx2_ids i;

	if (mx2_sspi_read_ids(&i)) {
		shell_error(sh, "fpga: spi error");
		return -EIO;
	}
	mx2_sspi_print_ids(sh, &i);
	shell_print(sh, "  DONE=%d ISC=%d BUSY=%d FAIL=%d", !!(i.st & ST_DONE), !!(i.st & ST_ISC_EN),
		    !!(i.st & ST_BUSY), !!(i.st & ST_FAIL));
	return 0;
}

static int cmd_refresh(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_refresh_locked(sh);

	if (rc) {
		shell_error(sh, "fpga: refresh failed (%d)", rc);
	} else {
		mx2_afe_resend(sh);
	}
	mx2_report_ids(sh);
	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	return rc;
}

static int cmd_load_sram(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2 || strcmp(argv[argc - 1], "--yes")) {
		shell_error(sh, "refused: this reconfigures the FPGA SRAM (V07 is lost until refresh); add --yes");
		return -EPERM;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_load_sram(sh);

	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	return rc;
}

static int cmd_load_v07(const struct shell *sh, size_t argc, char **argv)
{
	return cmd_refresh(sh, argc, argv);
}

/* Probe image runtime frames on PA4 (docs: awto-2000#257 B3 comment).
 * read [A0][reg], FF until the 00 marker, then data; write [A8][reg][d...]. */
#define PROBE_MAX_DUMMY 16
#define PROBE_MAX_N     32

static int cmd_probe_rd(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t reg = strtoul(argv[1], NULL, 16);
	size_t n = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
	uint8_t tx[2 + PROBE_MAX_DUMMY + PROBE_MAX_N], rx[sizeof(tx)];

	if (n < 1 || n > PROBE_MAX_N) {
		shell_error(sh, "fpga probe rd: n is 1..%d", PROBE_MAX_N);
		return -EINVAL;
	}
	size_t total = 2 + PROBE_MAX_DUMMY + n;

	memset(tx, 0xFF, total);
	tx[0] = 0xA0;
	tx[1] = reg;
	const struct spi_buf tb = { .buf = tx, .len = total }, rb = { .buf = rx, .len = total };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = aw2_spi1_transceive(&s_rt, &txs, &rxs);

	k_mutex_unlock(&s_lock);
	if (rc) {
		shell_error(sh, "fpga probe rd: spi error %d", rc);
		return rc;
	}
	int mi = a2k_probe_marker(rx, PROBE_MAX_DUMMY);
	size_t m = (size_t)mi;

	if (mi < 0) {
		shell_error(sh, "fpga probe rd: no 00 marker in %d bytes (no probe image?)", PROBE_MAX_DUMMY);
		shell_hexdump(sh, rx + 2, PROBE_MAX_DUMMY);
		return -ENODEV;
	}
	shell_print(sh, "reg 0x%02x, marker after %u dummy bytes:", reg, (unsigned)(m - 2));
	shell_hexdump(sh, &rx[m + 1], n);
	return 0;
}

static int cmd_probe_wr(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t tx[2 + PROBE_MAX_N];

	if (argc - 2 > PROBE_MAX_N) {
		return -EINVAL;
	}
	tx[0] = 0xA8;
	tx[1] = strtoul(argv[1], NULL, 16);
	for (size_t i = 2; i < argc; i++) {
		tx[i] = strtoul(argv[i], NULL, 16);
	}
	const struct spi_buf tb = { .buf = tx, .len = argc };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = aw2_spi1_write(&s_rt, &txs);

	k_mutex_unlock(&s_lock);
	shell_print(sh, "fpga probe wr: reg 0x%02x, %u bytes, rc %d", tx[1], (unsigned)(argc - 2), rc);
	return rc;
}

/* Heartbeat image: PA4 low enables its MISO-pad square wave; PA6 is read as plain GPIO meanwhile. */
#define HB_MAX_MS 1000

PINCTRL_DT_DEFINE(DT_NODELABEL(spi1));
static const struct gpio_dt_spec s_hb_cs = GPIO_DT_SPEC_GET_BY_IDX(DT_NODELABEL(spi1), cs_gpios, 0);

static int cmd_probe_hb(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *gpioa = DEVICE_DT_GET(DT_NODELABEL(gpioa));
	uint32_t ms = argc > 1 ? strtoul(argv[1], NULL, 0) : 100;

	if (ms < 1 || ms > HB_MAX_MS) {
		shell_error(sh, "fpga probe hb: ms is 1..%d", HB_MAX_MS);
		return -EINVAL;
	}
	uint32_t span = (uint32_t)((uint64_t)sys_clock_hw_cycles_per_sec() * ms / 1000);
	uint32_t edges = 0;

	k_mutex_lock(&s_lock, K_FOREVER);
	gpio_pin_set_dt(&s_hb_cs, 1);
	gpio_pin_configure(gpioa, 6, GPIO_INPUT);
	k_busy_wait(100);
	int prev = gpio_pin_get_raw(gpioa, 6);
	int lvl0 = prev;
	uint32_t crl = sys_read32(DT_REG_ADDR(DT_NODELABEL(gpioa)));
	uint32_t t0 = k_cycle_get_32();

	while (k_cycle_get_32() - t0 < span) {
		int v = gpio_pin_get_raw(gpioa, 6);

		edges += (v != prev);
		prev = v;
	}
	uint32_t dt = k_cycle_get_32() - t0;

	int lvl1 = gpio_pin_get_raw(gpioa, 6);

	pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(DT_NODELABEL(spi1)), PINCTRL_STATE_DEFAULT);
	gpio_pin_set_dt(&s_hb_cs, 0);
	k_mutex_unlock(&s_lock);

	uint64_t us = (uint64_t)dt * 1000000U / sys_clock_hw_cycles_per_sec();

	shell_print(sh, "fpga probe hb: %u edges in %u us = %u Hz", edges, (unsigned)us,
		    (unsigned)((uint64_t)edges * 500000U / (us ? us : 1)));
	shell_print(sh, "PA6 level start %d end %d, GPIOA CRL 0x%08x (PA6 nibble %x)", lvl0, lvl1,
		    (unsigned)crl, (unsigned)((crl >> 24) & 0xf));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_load,
	SHELL_CMD_ARG(v07-refresh, NULL, "REFRESH: reload V07 from CF", cmd_load_v07, 1, 0),
	SHELL_CMD_ARG(sram, NULL, "sram --yes: load the linked image into config SRAM", cmd_load_sram, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_probe,
	SHELL_CMD_ARG(rd, NULL, "rd <reg hex> [n]: probe image read", cmd_probe_rd, 2, 1),
	SHELL_CMD_ARG(wr, NULL, "wr <reg hex> <byte hex>...: probe image write", cmd_probe_wr, 3, 31),
	SHELL_CMD_ARG(hb, NULL, "hb [ms]: count heartbeat edges on PA6 with PA4 low", cmd_probe_hb, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), status, NULL, "SSPI: IDCODE, USERCODE, TraceID, status", cmd_status, 1, 0);
SHELL_SUBCMD_ADD((fpga), refresh, NULL, "REFRESH (reload from CF), then IDs", cmd_refresh, 1, 0);
SHELL_SUBCMD_ADD((fpga), load, &sub_fpga_load, "SRAM load: v07-refresh | sram --yes", NULL, 1, 0);
SHELL_SUBCMD_ADD((fpga), probe, &sub_fpga_probe, "probe image runtime SPI: rd | wr | hb", NULL, 1, 0);

#endif
