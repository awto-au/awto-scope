/* `fpga` shell: ping, ident, read, write, capture, afe, bench. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <a2k_board/spi1.h>
#include <zephyr/shell/shell.h>
#include "fpga_priv.h"
#include "a2k/dsp/awg_wave.h"
#include "a2k/dsp/dig_decode.h"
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

/* Digital capture: the last FPGA_CAPTURE_DEPTH / 2 words (up to the newest), with the time of each run's first sample from the trigger sample. */
static int dig_print(const struct shell *sh, const struct fpga_trigger *trig, uint16_t wp)
{
	static uint8_t ring[FPGA_CAPTURE_DEPTH];
	const uint16_t depth = fpga_ring_depth();
	const uint16_t oldest = (uint16_t)((wp + trig->post + 2) % depth);
	const unsigned int tw = (unsigned int)(depth - trig->post - 2) / 2 - (depth - FPGA_CAPTURE_DEPTH) / 2;   /* trigger word in the printed window */
	int rc = fpga_ring_read((uint16_t)((oldest + depth - FPGA_CAPTURE_DEPTH) % depth), ring, sizeof(ring));

	if (rc) {
		shell_error(sh, "fpga capture: ring read rc=%d", rc);
		return rc;
	}
	a2k_dig_set_format(fpga_has_digcap());
	int64_t pos = -(int64_t)a2k_dig_samples(ring, 2 * tw);

	shell_print(sh, "fpga capture dig: wp_trig=%u oldest=%u, %u words, trigger word %u; t = sample index (4 ns) from the trigger",
		    wp, oldest, FPGA_CAPTURE_DEPTH / 2, tw);
	for (unsigned int k = 0; k < FPGA_CAPTURE_DEPTH / 2; k++) {
		const uint32_t clocks = (uint32_t)(a2k_dig_word_samples(&ring[2 * k]) / 2u);
		const unsigned int sym = ring[2 * k + 1] >> 6;

		shell_print(sh, "%3u%s t %8ld  a=%u b=%u  x%u clocks", k, k == tw ? " TRIG" : "     ", (long)pos, sym & 1, sym >> 1,
			    (unsigned int)clocks);
		pos += (int64_t)(2 * clocks);
	}
	return 0;
}

/* fpga dig <on|off>: the scope backend captures in digital mode (needs image version >= 4) */
static int cmd_dig(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	fpga_set_digital(!strcmp(argv[1], "on"));
	shell_print(sh, "fpga dig: %s (image %s digital mode)", fpga_digital_wanted() ? "on" : "off",
		    fpga_has_digital() ? "has" : "has no");
	return 0;
}

/* fpga il <on|off>: MCU even/odd offset correction of the scope backend's aw2 captures */
static int cmd_il(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	fpga_set_il(!strcmp(argv[1], "on"));
	shell_print(sh, "fpga il: %s", fpga_il_enabled() ? "on" : "off");
	return 0;
}

/* fpga capture [level hex] [n dec] [force] [decim dec] [mm|dig]: dig = n words after the trigger word (1..120), run-length words. rising edge, hysteresis 8, n/2 post-trigger
 * samples. decim = log2: sample period (4 << decim) ns; mm = MINMAX pairs (min, max), unordered. */
static int cmd_capture(const struct shell *sh, size_t argc, char **argv)
{
	struct fpga_trigger trig = { .edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8 };
	uint32_t n = 16, level = 128, decim = 0;
	static uint8_t win[FPGA_CAPTURE_DEPTH];
	uint16_t wp = 0;

	if ((argc > 1 && !a2k_parse_hex(argv[1], 0xFF, &level)) ||
	    (argc > 2 && !a2k_parse_num(argv[2], 250, &n)) ||
	    (argc > 4 && !a2k_parse_num(argv[4], 15, &decim))) {
		shell_error(sh, "fpga capture: [level hex 0..ff] [n 0..250] [force] [decim 0..15] [mm|dig]");
		return -EINVAL;
	}
	trig.level = level;
	trig.force = argc > 3 && !strcmp(argv[3], "force");
	trig.decim = decim;
	trig.minmax = argc > 5 && !strcmp(argv[5], "mm");
	trig.digital = argc > 5 && !strcmp(argv[5], "dig");
	trig.post = trig.digital ? 2 * MIN(MAX(n, 1), 120) : MAX(n / 2, 1);
	if (trig.digital && !fpga_has_digital()) {
		shell_error(sh, "fpga capture: this image has no digital mode (version < 4)");
		return -ENOTSUP;
	}
	int rc = fpga_capture(&trig, &wp);

	if (rc) {
		shell_error(sh, "fpga capture: rc=%d%s, STATUS=0x%02x (bit0 armed, bit1 triggered, bit2 frozen)%s", rc,
			    rc == -ETIMEDOUT ? " (timeout)" : "", fpga_last_status(),
			    trig.force ? "" : "; no edge crossed the level: retry with 'force'");
		return rc;
	}
	if (trig.digital) {
		return dig_print(sh, &trig, wp);
	}
	const uint16_t depth = fpga_ring_depth();
	uint16_t start = (uint16_t)((wp + depth - n / 2) % depth);

	rc = fpga_ring_read(start, win, n);
	if (rc) {
		shell_error(sh, "fpga capture: window read rc=%d", rc);
		return rc;
	}
	shell_print(sh, "fpga capture: frozen, level=%u decim=%u (%u ns/sample) wp_trig=%u, window from %u:",
		    trig.level, trig.decim, 4u << trig.decim, wp, start);
	hexdump(sh, start, win, n);
	return 0;
}

/* fpga par <1|2|d> [decim] [mm]: ADC half routing. Forced capture with FAST routed to CH1 / CH2 (single) or neither (dual,
 * the dual bit set on image >= 8); per ring parity (even = slice a) min / mean / max of the newest 256 bytes. */
static int cmd_par(const struct shell *sh, size_t argc, char **argv)
{
	static uint8_t buf[FPGA_MAX_BURST];
	struct fpga_trigger t = { .edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8, .post = 16, .force = true };
	uint32_t decim = 0;
	uint16_t wp;
	const bool dual = argv[1][0] == 'd';

	if ((argv[1][0] != '1' && argv[1][0] != '2' && !dual) || (argc > 2 && !a2k_parse_num(argv[2], 15, &decim))) {
		shell_error(sh, "fpga par: <1|2|d> [decim 0..15] [mm]");
		return -EINVAL;
	}
	t.decim = decim;
	t.minmax = argc > 3 && !strcmp(argv[3], "mm");
	t.dual = dual && fpga_has_dual();
	int rc = fpga_fast_set(dual ? FPGA_FAST_CH1 | FPGA_FAST_CH2 : argv[1][0] == '1' ? FPGA_FAST_CH2 : FPGA_FAST_CH1, false);

	rc = rc ?: dual ? 0 : fpga_fast_set(argv[1][0] == '1' ? FPGA_FAST_CH1 : FPGA_FAST_CH2, true);
	rc = rc ?: fpga_capture(&t, &wp);
	const uint16_t depth = fpga_ring_depth();

	rc = rc ?: fpga_ring_read((uint16_t)((wp + t.post + 2u + depth - sizeof(buf)) % depth), buf, sizeof(buf));
	if (rc) {
		shell_error(sh, "fpga par: rc=%d", rc);
		return rc;
	}
	const uint16_t first = (uint16_t)((wp + t.post + 2u + depth - sizeof(buf)) % depth);

	for (unsigned int p = 0; p < 2; p++) {
		uint32_t sum = 0, n = 0;
		uint8_t lo = 255, hi = 0;

		for (size_t i = 0; i < sizeof(buf); i++) {
			if (((first + i) & 1u) == p) {
				sum += buf[i];
				n++;
				lo = MIN(lo, buf[i]);
				hi = MAX(hi, buf[i]);
			}
		}
		shell_print(sh, "fpga par %s dual=%d decim=%u mm=%d parity %u: min %u mean %u.%03u max %u", argv[1], t.dual, t.decim, t.minmax, p, lo,
			    (unsigned int)(sum / n), (unsigned int)((sum % n) * 1000 / n), hi);
	}
	return 0;
}

static void ring_sum_fn(uint8_t *c, size_t n, void *ctx)
{
	uint32_t *sum = ctx;

	for (size_t i = 0; i < n; i++) {
		*sum += c[i];
	}
}

/* fpga ring [reps]: read the whole ring in page-bounded bursts (frozen or not), print the time per pass */
static int cmd_ring(const struct shell *sh, size_t argc, char **argv)
{
	static uint8_t page[FPGA_MAX_BURST];
	uint32_t reps = 10, sum = 0;
	const uint16_t depth = fpga_ring_depth();

	if (argc > 1 && (!a2k_parse_num(argv[1], 1000, &reps) || reps == 0)) {
		shell_error(sh, "fpga ring: [reps 1..1000]");
		return -EINVAL;
	}
	const uint32_t t0 = k_cycle_get_32();
	int rc = 0;

	for (uint32_t i = 0; i < reps && !rc; i++) {
		rc = fpga_ring_stream(0, depth, page, ring_sum_fn, &sum);
	}
	const uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);

	shell_print(sh, "fpga ring: %u B x %u, %u us per pass (%u pages), byte sum %u, rc %d", depth, reps, us / reps,
		    depth / FPGA_MAX_BURST, sum, rc);
	return rc;
}

/* fpga offset <1|2> <hex word>: front-end offset PWM (pads 3 and 2); high fraction = 1 - word / 65536 */
static int cmd_offset(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t ch, word;

	if (!a2k_parse_num(argv[1], 2, &ch) || ch < 1 || !a2k_parse_hex(argv[2], 0xFFFF, &word)) {
		shell_error(sh, "fpga offset: <1|2> <word hex>");
		return -EINVAL;
	}
	int rc = fpga_offset_set(ch - 1, word);

	shell_print(sh, "fpga offset: CH%u word 0x%04x, rc=%d", ch, word, rc);
	return rc;
}

static int16_t shell_sample(void *ctx, unsigned int i)
{
	return a2k_awg_sample(ctx, i);
}

/* fpga awg <sine|square|ramp|tri|off> [hz] [peak_mV] [offset_mV] [raw] [mute0] [p61=0..3]
 * Volts as stock (stock UFM cal applied); raw: the two values are hex REG1c / REG1e words. */
static int cmd_awg(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const names[] = { "sine", "square", "ramp", "tri" };
	unsigned int wave = 0;
	uint32_t hz = 0;
	bool raw = false, pin60 = true;
	unsigned int p61 = 0;
	uint16_t amp, off;

	if (strcmp(argv[1], "off")) {
		for (wave = 0; wave < ARRAY_SIZE(names) && strcmp(argv[1], names[wave]); wave++) {
		}
		if (wave == ARRAY_SIZE(names)) {
			shell_error(sh, "fpga awg: wave is sine|square|ramp|tri|off");
			return -EINVAL;
		}
		if (argc > 2 && !a2k_parse_num(argv[2], 62500000u, &hz)) {
			shell_error(sh, "fpga awg: hz 0..62500000");
			return -EINVAL;
		}
		hz = argc > 2 ? hz : 1000;
	}
	for (size_t i = 3; i < argc; i++) {
		raw = raw || !strcmp(argv[i], "raw");
		pin60 = pin60 && strcmp(argv[i], "mute0");
		if (!strncmp(argv[i], "p61=", 4) && argv[i][4] >= '0' && argv[i][4] <= '3' && !argv[i][5]) {
			p61 = argv[i][4] - '0';
		}
	}
	uint32_t v1 = raw ? 0x5CAE : 2000, v2 = raw ? 0x7FFF : 0;
	bool neg2 = argc > 4 && argv[4][0] == '-';

	if ((argc > 3 && strcmp(argv[3], "raw") && strcmp(argv[3], "mute0") && strncmp(argv[3], "p61=", 4) &&
	     !(raw ? a2k_parse_hex(argv[3], 0xFFFF, &v1) : a2k_parse_num(argv[3], 10000, &v1))) ||
	    (argc > 4 && strcmp(argv[4], "raw") && strcmp(argv[4], "mute0") && strncmp(argv[4], "p61=", 4) &&
	     !(raw ? a2k_parse_hex(argv[4], 0xFFFF, &v2) : a2k_parse_num(argv[4] + neg2, 10000, &v2)))) {
		shell_error(sh, "fpga awg: <wave|off> [hz] [peak_mV | amp hex] [off_mV | off hex] [raw] [mute0] [p61=0..3]");
		return -EINVAL;
	}
	if (raw) {
		amp = v1;
		off = v2;
	} else {
		fpga_awg_volts(v1, neg2 ? -(int32_t)v2 : (int32_t)v2, &amp, &off);
	}
	static const struct a2k_awg_shape shapes[] = {
		{ .type = A2K_AWG_SINE }, { .type = A2K_AWG_SQUARE, .duty = { 50 } },
		{ .type = A2K_AWG_RAMP, .duty = { 100 } }, { .type = A2K_AWG_RAMP, .duty = { 50 } },
	};
	int rc = hz ? fpga_awg_table(shell_sample, (void *)&shapes[wave], amp, off, true) : 0;

	rc = rc ?: fpga_awg_set(hz, pin60, p61);

	shell_print(sh, "fpga awg: %s %u Hz, REG1c 0x%04x REG1e 0x%04x%s, pin60=%d, p61=%u, rc=%d", hz ? argv[1] : "off", hz, amp,
		    off, raw ? " (raw)" : "", pin60, p61, rc);
	return rc;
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

static int cmd_afe_fail(const struct shell *sh, size_t argc, char **argv)
{
	const unsigned int ch = strtoul(argv[1], NULL, 0);

	if (ch < 1 || ch > 2 || (strcmp(argv[2], "on") && strcmp(argv[2], "off"))) {
		shell_error(sh, "fpga afe_fail <1|2> <on|off>");
		return -EINVAL;
	}
	fpga_afe_test_fail(ch - 1, !strcmp(argv[2], "on"));
	shell_print(sh, "fpga afe_fail: CH%u relay writes %s", ch, argv[2]);
	return 0;
}

static int cmd_afe_pulses(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "fpga afe_pulses: CH1=%u CH2=%u", fpga_afe_pulses(0), fpga_afe_pulses(1));
	return 0;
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

/* The thread exits on its next pass once scheduled; join with a short limit, expiry: abort */
static void cnt_stop(void)
{
	s_cnt_stop = true;
	if (k_thread_join(&s_cnt_thr, K_MSEC(10)) != 0) {
		k_thread_abort(&s_cnt_thr);
	}
}

/* `fpga bench spi <bytes> [iters]`: SPI-v2 READ frames of <bytes> total: fast-poll / zephyr-poll / dma */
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

	static const char *const names[] = { "fast", "zeph", "dma " };
	static const enum aw2_spi1_path paths[] = { AW2_SPI1_FAST, AW2_SPI1_ZEPHYR, AW2_SPI1_DMA };

	/* Zephyr call first: it programs CR1, which the fast path needs to find in place */
	aw2_spi1_xfer(&fpga_spi, &txs, &rxs, AW2_SPI1_ZEPHYR);
	for (int p = 0; p < 3; p++) {
		int rc = 0;

		c0 = s_cnt;
		uint32_t t0 = k_cycle_get_32();

		for (uint32_t i = 0; i < iters && !rc; i++) {
			rc = aw2_spi1_xfer(&fpga_spi, &txs, &rxs, paths[p]);
		}
		uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - t0), busy = s_cnt - c0;
		/* free per mille = busy rate / idle rate; idle rate = idle / idle time */
		uint32_t pm = us ? (uint32_t)((uint64_t)busy * idle_ms * 1000U * 1000U /
					      ((uint64_t)idle * us)) : 0;

		shell_print(sh, "fpga bench spi %s %u B x %u: %u us (%u ns/B), counter idle %u / %u ms, "
			    "busy %u / %u us, CPU free %u.%u %%, rc %d", names[p], len,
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
SHELL_SUBCMD_ADD((fpga), capture, NULL, "capture [level hex] [n dec] [force] [decim dec] [mm|dig]: arm, wait, print window; decim = log2", cmd_capture, 1, 5);
SHELL_SUBCMD_ADD((fpga), par, NULL, "par <1|2|d> [decim] [mm]: per ring parity min/mean/max, FAST routed to CH1 / CH2 or dual", cmd_par, 2, 2);
SHELL_SUBCMD_ADD((fpga), ring, NULL, "ring [reps]: read the whole ring, time per pass", cmd_ring, 1, 1);
SHELL_SUBCMD_ADD((fpga), il, NULL, "il <on|off>: MCU even/odd offset correction of scope captures", cmd_il, 2, 0);
SHELL_SUBCMD_ADD((fpga), dig, NULL, "dig <on|off>: scope backend captures digital run-length words (image >= 4)", cmd_dig, 2, 0);
SHELL_SUBCMD_ADD((fpga), offset, NULL, "offset <1|2> <hex word>: front-end offset PWM, 8000 = 50 %", cmd_offset, 3, 0);
SHELL_SUBCMD_ADD((fpga), awg, NULL, "awg <sine|square|ramp|tri|off> [hz] [peak_mV] [off_mV] [raw] [mute0] [p61=0..3]", cmd_awg, 2, 6);
SHELL_SUBCMD_ADD((fpga), afe, NULL, "afe <1|2> <mV/div> [ac|dc|gnd] [bw]: set front end", cmd_afe, 3, 2);
SHELL_SUBCMD_ADD((fpga), afe_fail, NULL, "afe_fail <1|2> <on|off>: relay writes of that channel fail (test hook)", cmd_afe_fail, 3, 0);
SHELL_SUBCMD_ADD((fpga), afe_pulses, NULL, "afe_pulses: relay coil pulses issued since boot, per channel", cmd_afe_pulses, 1, 0);
#if defined(CONFIG_AW2_BENCH_LOAD)
SHELL_SUBCMD_ADD((fpga), bench, NULL, "bench spi <bytes> [iters]: fast/zephyr poll vs DMA, CPU free", cmd_bench, 3, 1);
#endif
SHELL_CMD_REGISTER(fpga, &sub_fpga, "aw2_gateware SPI-v2 access", NULL);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_FPGA */
