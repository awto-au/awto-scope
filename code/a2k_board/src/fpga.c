#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/drv.h"
#include "a2k_board/fpga.h"
#include "a2k/util/hexarg.h"
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

LOG_MODULE_REGISTER(a2k_fpga, LOG_LEVEL_INF);

/* SPI-v2 frame: CS low, CMD, ADDR_HI, ADDR_LO, payload, CS high (docs/hantek/fpga-spi-v2.md) */
#define CMD_WRITE 0x02u
#define CMD_READ  0x03u
#define HDR_LEN   3u

/* STATUS polls before giving up on a freeze. The socket co-sim test freezes within this
 * bound; on hardware the wait depends on the input signal (trigger modes come later). */
#define CAPTURE_POLLS 16

/* Latching AFE relay: coil on for PULSE, off, then SETTLE before the next change. OEM
 * fw_fpga_ch1_frontend values; relay part unidentified. One 2C72 worked at 1 ms + 1 ms
 * (awto-2000 #225) - measure on this board before shortening. */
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

static const struct spi_dt_spec s_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

static a2k_drv_t s_status = { .name = "fpga" };
static uint8_t s_tx[HDR_LEN + FPGA_MAX_BURST];
static uint8_t s_rx[HDR_LEN + FPGA_MAX_BURST];
static K_MUTEX_DEFINE(s_lock);

static int frame(uint8_t cmd, uint16_t addr, const uint8_t *wr, uint8_t *rd, size_t n)
{
	if (n > FPGA_MAX_BURST) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	s_tx[0] = cmd;
	s_tx[1] = addr >> 8;
	s_tx[2] = addr & 0xFF;
	if (wr) {
		memcpy(&s_tx[HDR_LEN], wr, n);
	} else {
		memset(&s_tx[HDR_LEN], 0xFF, n);
	}
	const struct spi_buf tb = { .buf = s_tx, .len = HDR_LEN + n };
	const struct spi_buf rb = { .buf = s_rx, .len = HDR_LEN + n };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };
	int rc = aw2_spi1_transceive(&s_spi, &txs, &rxs);

	if (rc == 0 && rd) {
		memcpy(rd, &s_rx[HDR_LEN], n);
	}
	k_mutex_unlock(&s_lock);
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

int fpga_init(void)
{
	uint8_t alive = 0;
	uint8_t st = 0;

	s_status.enabled = true;
	if (!spi_is_ready_dt(&s_spi)) {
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

#if defined(CONFIG_SHELL)

static int cmd_probe(const struct shell *sh, size_t argc, char **argv)
{
	int rc = fpga_init();

	shell_print(sh, "fpga: %s (rc=%d)", rc ? "no response" : "alive", rc);
	return rc;
}

/* `fpga ident`: stock design's ident register, as fw_fpga_read_ident:
 * CS low, [0xa0][0x05][0xa0], 8 bytes back; byte 6 = Hantek bitstream version (V0x). */
static int cmd_ident(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	uint8_t tx[11] = { 0xa0, 0x05, 0xa0 }, rx[11];
	const struct spi_buf tb = { .buf = tx, .len = sizeof(tx) };
	const struct spi_buf rb = { .buf = rx, .len = sizeof(rx) };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = aw2_spi1_transceive(&s_spi, &txs, &rxs);

	k_mutex_unlock(&s_lock);
	if (rc) {
		shell_error(sh, "spi rc %d", rc);
		return rc;
	}
	shell_print(sh, "stock ident: %02x %02x %02x %02x %02x %02x %02x %02x  -> V%02u",
		    rx[3], rx[4], rx[5], rx[6], rx[7], rx[8], rx[9], rx[10], rx[9]);
	return 0;
}

static void hexdump(const struct shell *sh, uint16_t addr, const uint8_t *buf, size_t n)
{
	for (size_t i = 0; i < n; i += 16) {
		char line[16 * 3 + 1];
		size_t k = 0;

		for (size_t j = i; j < n && j < i + 16; j++) {
			k += snprintf(&line[k], sizeof(line) - k, "%02x ", buf[j]);
		}
		shell_print(sh, "%04x: %s", (unsigned int)(addr + i), line);
	}
}

static int cmd_read(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t addr, n = 1;
	static uint8_t buf[FPGA_MAX_BURST];

	/* address is hex with or without 0x ("fpga read 1f10"); count is decimal or 0x */
	if (!a2k_parse_hex(argv[1], 0xFFFF, &addr) ||
	    (argc > 2 && !a2k_parse_num(argv[2], FPGA_MAX_BURST, &n)) || n == 0) {
		shell_error(sh, "fpga read: <addr hex> [n 1..%u]", (unsigned int)FPGA_MAX_BURST);
		return -EINVAL;
	}
	int rc = fpga_read(addr, buf, n);

	if (rc) {
		shell_error(sh, "fpga read: rc=%d", rc);
		return rc;
	}
	hexdump(sh, addr, buf, n);
	return 0;
}

static int cmd_write(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t addr, b;
	uint8_t buf[16];
	size_t n = MIN(argc - 2, sizeof(buf));

	if (!a2k_parse_hex(argv[1], 0xFFFF, &addr)) {
		shell_error(sh, "fpga write: <addr hex> <byte hex>...");
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		if (!a2k_parse_hex(argv[2 + i], 0xFF, &b)) {
			shell_error(sh, "fpga write: bad byte '%s' (hex)", argv[2 + i]);
			return -EINVAL;
		}
		buf[i] = b;
	}
	int rc = fpga_write(addr, buf, n);

	if (rc) {
		shell_error(sh, "fpga write: rc=%d", rc);
	}
	return rc;
}

/* fpga capture [level] [n]: rising edge, hysteresis 8, 30 post-trigger samples. */
static int cmd_capture(const struct shell *sh, size_t argc, char **argv)
{
	struct fpga_trigger trig = { .edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8, .post = 30 };
	size_t n = argc > 2 ? MIN(strtoul(argv[2], NULL, 0), FPGA_CAPTURE_DEPTH) : 16;
	static uint8_t win[FPGA_CAPTURE_DEPTH];
	uint8_t wp = 0;

	if (argc > 1) {
		trig.level = strtoul(argv[1], NULL, 0);
	}
	int rc = fpga_capture(&trig, &wp);

	if (rc) {
		shell_error(sh, "fpga capture: rc=%d", rc);
		return rc;
	}
	uint16_t start = (uint16_t)((wp - n / 2) & (FPGA_CAPTURE_DEPTH - 1));

	rc = fpga_read(FPGA_CAPTURE_BASE + start, win, n);
	if (rc) {
		shell_error(sh, "fpga capture: window read rc=%d", rc);
		return rc;
	}
	shell_print(sh, "fpga capture: frozen, level=%u wp_trig=%u, window from %u:",
		    trig.level, wp, start);
	hexdump(sh, start, win, n);
	return 0;
}

/* fpga afe <1|2> <mV/div> [ac|dc|gnd] [bw] */
static int cmd_afe(const struct shell *sh, size_t argc, char **argv)
{
	unsigned int ch = strtoul(argv[1], NULL, 0);
	struct fpga_afe a = { .mv_per_div = strtoul(argv[2], NULL, 0), .dc = true };
	uint8_t cfg;

	for (size_t i = 3; i < argc; i++) {
		a.dc = strcmp(argv[i], "ac") ? a.dc : false;
		a.gnd = a.gnd || !strcmp(argv[i], "gnd");
		a.bw_limit = a.bw_limit || !strcmp(argv[i], "bw");
	}
	if (ch < 1 || ch > 2 || fpga_afe_cfg(&a, &cfg)) {
		shell_error(sh, "fpga afe: want ch 1|2 and mV/div 10,20,50,...,10000");
		return -EINVAL;
	}
	int rc = fpga_afe_apply(ch - 1, &a);

	shell_print(sh, "fpga afe: CH%u %u mV/div cfg=0x%02x rc=%d", ch, a.mv_per_div, cfg, rc);
	return rc;
}

#if defined(CONFIG_AW2_BENCH_LOAD)
/* Counter thread below every other thread (idle level; shell, usb, acq are at <= 14), started
 * only for a run and told to exit after it. Its count rate is the CPU left over. */
static K_THREAD_STACK_DEFINE(s_cnt_stack, 384);
static struct k_thread s_cnt_thr;
static volatile uint32_t s_cnt;
static volatile bool s_cnt_stop;

static void cnt_entry(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	while (!s_cnt_stop) {
		s_cnt++;
	}
}

static void cnt_start(void)
{
	s_cnt_stop = false;
	k_thread_create(&s_cnt_thr, s_cnt_stack, K_THREAD_STACK_SIZEOF(s_cnt_stack), cnt_entry,
			NULL, NULL, NULL, K_IDLE_PRIO, 0, K_NO_WAIT);
}

/* The thread exits on its next pass once scheduled; join 10 ms, expiry: abort */
static void cnt_stop(void)
{
	s_cnt_stop = true;
	if (k_thread_join(&s_cnt_thr, K_MSEC(10)) != 0) {
		k_thread_abort(&s_cnt_thr);
	}
}

/* `fpga bench spi <bytes> [iters]`: SPI-v2 READ frames of <bytes> total, polled vs DMA */
static int cmd_bench(const struct shell *sh, size_t argc, char **argv)
{
	const uint32_t len = strtoul(argv[2], NULL, 0);
	const uint32_t iters = (argc > 3) ? strtoul(argv[3], NULL, 0) : 200;
	const uint32_t idle_ms = 100;

	if (strcmp(argv[1], "spi") || len < HDR_LEN + 1 || len > sizeof(s_tx) || !iters) {
		shell_error(sh, "usage: fpga bench spi <%u..%u bytes> [iters]", HDR_LEN + 1,
			    (unsigned int)sizeof(s_tx));
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	memset(s_tx, 0, len);
	s_tx[0] = CMD_READ;
	const struct spi_buf tb = { .buf = s_tx, .len = len };
	const struct spi_buf rb = { .buf = s_rx, .len = len };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };

	cnt_start();
	uint32_t c0 = s_cnt;

	k_msleep(idle_ms);
	const uint32_t idle = s_cnt - c0;

	for (int dma = 0; dma < 2; dma++) {
		int rc = 0;

		c0 = s_cnt;
		uint32_t t0 = k_cycle_get_32();

		for (uint32_t i = 0; i < iters && !rc; i++) {
			rc = aw2_spi1_xfer(&s_spi, &txs, &rxs, dma);
		}
		uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - t0), busy = s_cnt - c0;
		/* free per mille = busy rate / idle rate; idle rate = idle / (idle_ms * 1000 us) */
		uint32_t pm = us ? (uint32_t)((uint64_t)busy * idle_ms * 1000U * 1000U /
					      ((uint64_t)idle * us)) : 0;

		shell_print(sh, "fpga bench spi %s %u B x %u: %u us (%u ns/B), counter idle %u / %u ms, "
			    "busy %u / %u us, CPU free %u.%u %%, rc %d", dma ? "dma " : "poll", len,
			    iters, us, (uint32_t)((uint64_t)us * 1000U / ((uint64_t)iters * len)),
			    idle, idle_ms, busy, us, pm / 10, pm % 10, rc);
	}
	cnt_stop();
	k_mutex_unlock(&s_lock);
	return 0;
}
#endif

/* Dynamic set: machxo2_load.c adds status/refresh/load/probe to the same root. */
SHELL_SUBCMD_SET_CREATE(sub_fpga, (fpga));
SHELL_SUBCMD_ADD((fpga), ping, NULL, "Check aw2_gateware responds on SPI1", cmd_probe, 0, 0);
SHELL_SUBCMD_ADD((fpga), ident, NULL, "Stock design ident register (REG 0x05)", cmd_ident, 0, 0);
SHELL_SUBCMD_ADD((fpga), read, NULL, "read <addr hex> [n]", cmd_read, 2, 1);
SHELL_SUBCMD_ADD((fpga), write, NULL, "write <addr hex> <byte hex>...", cmd_write, 3, 15);
SHELL_SUBCMD_ADD((fpga), capture, NULL, "capture [level] [n]: arm, wait, print window", cmd_capture, 1, 2);
SHELL_SUBCMD_ADD((fpga), afe, NULL, "afe <1|2> <mV/div> [ac|dc|gnd] [bw]: set front end", cmd_afe, 3, 2);
#if defined(CONFIG_AW2_BENCH_LOAD)
SHELL_SUBCMD_ADD((fpga), bench, NULL, "bench spi <bytes> [iters]: polled vs DMA, CPU free", cmd_bench, 3, 1);
#endif
SHELL_CMD_REGISTER(fpga, &sub_fpga, "aw2_gateware SPI-v2 access", NULL);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_FPGA */
