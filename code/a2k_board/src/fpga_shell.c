/* `fpga` shell: ping, ident, read, write, capture, afe, bench. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <a2k_board/spi1.h>
#include <zephyr/shell/shell.h>
#include "fpga_priv.h"
#include "a2k/util/hexarg.h"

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

	k_mutex_lock(&fpga_lock, K_FOREVER);
	int rc = aw2_spi1_transceive(&fpga_spi, &txs, &rxs);

	k_mutex_unlock(&fpga_lock);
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

/* fpga capture [level hex] [n]: rising edge, hysteresis 8, 30 post-trigger samples. */
static int cmd_capture(const struct shell *sh, size_t argc, char **argv)
{
	struct fpga_trigger trig = { .edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8, .post = 30 };
	uint32_t n = 16, level;
	static uint8_t win[FPGA_CAPTURE_DEPTH];
	uint8_t wp = 0;

	if ((argc > 1 && !a2k_parse_hex(argv[1], 0xFF, &level)) ||
	    (argc > 2 && !a2k_parse_num(argv[2], FPGA_CAPTURE_DEPTH, &n))) {
		shell_error(sh, "fpga capture: [level hex 0..ff] [n 0..%u]", FPGA_CAPTURE_DEPTH);
		return -EINVAL;
	}
	if (argc > 1) {
		trig.level = level;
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

	if (strcmp(argv[1], "spi") || len < HDR_LEN + 1 || len > sizeof(fpga_tx) || !iters) {
		shell_error(sh, "usage: fpga bench spi <%u..%u bytes> [iters]", HDR_LEN + 1,
			    (unsigned int)sizeof(fpga_tx));
		return -EINVAL;
	}
	k_mutex_lock(&fpga_lock, K_FOREVER);
	memset(fpga_tx, 0, len);
	fpga_tx[0] = CMD_READ;
	const struct spi_buf tb = { .buf = fpga_tx, .len = len };
	const struct spi_buf rb = { .buf = fpga_rx, .len = len };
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
			rc = aw2_spi1_xfer(&fpga_spi, &txs, &rxs, dma);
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
	k_mutex_unlock(&fpga_lock);
	return 0;
}
#endif

/* Dynamic set: machxo2_load.c adds status/refresh/load/probe to the same root. */
SHELL_SUBCMD_SET_CREATE(sub_fpga, (fpga));
SHELL_SUBCMD_ADD((fpga), ping, NULL, "Check aw2_gateware responds on SPI1", cmd_probe, 0, 0);
SHELL_SUBCMD_ADD((fpga), ident, NULL, "Stock design ident register (REG 0x05)", cmd_ident, 0, 0);
SHELL_SUBCMD_ADD((fpga), read, NULL, "read <addr hex> [n dec]", cmd_read, 2, 1);
SHELL_SUBCMD_ADD((fpga), write, NULL, "write <addr hex> <byte hex>...", cmd_write, 3, 15);
SHELL_SUBCMD_ADD((fpga), capture, NULL, "capture [level hex] [n dec]: arm, wait, print window", cmd_capture, 1, 2);
SHELL_SUBCMD_ADD((fpga), afe, NULL, "afe <1|2> <mV/div> [ac|dc|gnd] [bw]: set front end", cmd_afe, 3, 2);
#if defined(CONFIG_AW2_BENCH_LOAD)
SHELL_SUBCMD_ADD((fpga), bench, NULL, "bench spi <bytes> [iters]: polled vs DMA, CPU free", cmd_bench, 3, 1);
#endif
SHELL_CMD_REGISTER(fpga, &sub_fpga, "aw2_gateware SPI-v2 access", NULL);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_FPGA */
