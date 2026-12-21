/* `stock` shell: drive the Hantek V07 design still in the FPGA (protocol: stock_fpga.c). */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k/util/hexarg.h"
#include "a2k_board/diag_log.h"
#include "a2k_board/fpga.h"
#include "a2k_board/stock_fpga.h"
#include "stock_fpga_priv.h"

/* Shell output, mirrored to the LCD diag screen */
#define OUT(sh, ...)  do { shell_print(sh, __VA_ARGS__); diag_logf(__VA_ARGS__); } while (0)
#define OUTE(sh, ...) do { shell_error(sh, __VA_ARGS__); diag_logf(__VA_ARGS__); } while (0)

/* Shell args: register/address/data = hex (0x optional), counts/durations = decimal (or 0x). */
static bool arg_hex(const struct shell *sh, const char *s, uint32_t max, uint32_t *v)
{
	if (a2k_parse_hex(s, max, v)) {
		return true;
	}
	shell_error(sh, "bad hex '%s' (max %x)", s, max);
	return false;
}

static bool arg_num(const struct shell *sh, const char *s, uint32_t max, uint32_t *v)
{
	if (a2k_parse_num(s, max, v)) {
		return true;
	}
	shell_error(sh, "bad number '%s' (decimal, max %u)", s, max);
	return false;
}

static void hexdump(const struct shell *sh, const uint8_t *b, size_t n, size_t base)
{
	for (size_t i = 0; i < n; i += 16) {
		char line[16 * 3 + 1];
		size_t k = 0;

		for (size_t j = i; j < n && j < i + 16; j++) {
			k += snprintf(&line[k], sizeof(line) - k, "%02x ", b[j]);
		}
		OUT(sh, "%04zx: %s", base + i, line);
	}
}

static void stats(const struct shell *sh, const uint8_t *b, size_t n)
{
	uint32_t sum[2] = { 0 };
	uint8_t lo = 0xff, hi = 0;

	for (size_t i = 0; i < n; i++) {
		sum[i & 1] += b[i];
		lo = MIN(lo, b[i]);
		hi = MAX(hi, b[i]);
	}
	/* even/odd means separately: dual mode = CH1/CH2, single mode = ADC A/B interleave */
	OUT(sh, "n=%zu min=%u max=%u mean even=%u odd=%u", n, lo, hi,
		    n ? sum[0] / ((n + 1) / 2) : 0, n > 1 ? sum[1] / (n / 2) : 0);
}

/* stock dummy <ff|00>: dummy byte clocked during reads (stock 0xFF; open question #237 q4) */
static int cmd_dummy(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t v;

	if (!arg_hex(sh, argv[1], 0xFF, &v)) {
		return -EINVAL;
	}
	sfpga_dummy_val = v;
	OUT(sh, "read dummy byte 0x%02x", sfpga_dummy_val);
	return 0;
}

/* stock rd <reg hex> [n] */
static int cmd_rd(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t reg, n;

	if (!arg_hex(sh, argv[1], 0xFF, &reg)) {
		return -EINVAL;
	}
	n = sfpga_read_len(reg);
	if (argc > 2 && !arg_num(sh, argv[2], MAX_RX, &n)) {
		return -EINVAL;
	}

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_read(reg, n);

	if (rc == 0) {
		OUT(sh, "[a0][%02x][a0] dummy 0x%02x:", reg, sfpga_dummy_val);
		hexdump(sh, sfpga_rx, n, 0);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* stock wr <reg hex> <byte hex>... */
static int cmd_wr(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t reg, b;
	uint8_t d[8];
	size_t n = MIN(argc - 2, sizeof(d));

	if (!arg_hex(sh, argv[1], 0xFF, &reg)) {
		return -EINVAL;
	}
	for (size_t i = 0; i < n; i++) {
		if (!arg_hex(sh, argv[2 + i], 0xFF, &b)) {
			return -EINVAL;
		}
		d[i] = b;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_write(reg, d, n);

	k_mutex_unlock(&sfpga_lock);
	OUT(sh, "[a8][%02x] + %zu bytes rc=%d", reg, n, rc);
	return rc;
}

/* stock ctl <b1> <b2>: stock arm is [c8][07][g_timebase_fpga_arm_table[tb]] */
static int cmd_ctl(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t b1, b2;

	if (!arg_hex(sh, argv[1], 0xFF, &b1) || !arg_hex(sh, argv[2], 0xFF, &b2)) {
		return -EINVAL;
	}
	const uint8_t hdr[3] = { ST_CTRL, b1, b2 };

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_xfer(hdr, sizeof(hdr), 0);

	if (rc == 0 && hdr[1] == 0x07) {
		sfpga_arm_val = hdr[2];
	}
	k_mutex_unlock(&sfpga_lock);
	OUT(sh, "[c8][%02x][%02x] rc=%d", hdr[1], hdr[2], rc);
	return rc;
}

/* stock afe <1|2> <cfg>: stock relay double-write */
static int cmd_afe(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t ch, cfg_v;

	if (!arg_num(sh, argv[1], 2, &ch) || !arg_hex(sh, argv[2], 0xFF, &cfg_v) || ch < 1) {
		return -EINVAL;
	}
	uint8_t cfg = cfg_v;
	int rc = stock_fpga_afe_set(ch - 1, cfg);

	OUT(sh, "CH%u cfg 0x%02x then 0x%02x rc=%d", ch, cfg, cfg & 0xf6, rc);
	return rc;
}

/* stock status [count] [ms]: status byte over time (bits 0, [4:2] unknown; #237 q9) */
static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t count = 1, ms = 10;

	if ((argc > 1 && !arg_num(sh, argv[1], 100000, &count)) ||
	    (argc > 2 && !arg_num(sh, argv[2], 100000, &ms))) {
		return -EINVAL;
	}

	for (uint32_t i = 0; i < count; i++) {
		uint8_t st;

		k_mutex_lock(&sfpga_lock, K_FOREVER);
		int rc = sfpga_status(&st);

		k_mutex_unlock(&sfpga_lock);
		if (rc) {
			return rc;
		}
		OUT(sh, "%4u: 0x%02x done=%u ph=%u b0=%u awg=%u", i, st, !!(st & ST_DONE),
			    (st >> 2) & 7, st & 1, !!(st & BIT(6)));
		if (i + 1 < count) {
			k_msleep(ms);
		}
	}
	return 0;
}

/* stock autotime <r17> <gap_us> [limit_ms] [arm hex] [settle_us]: [CTRL 07 = arm, wait settle_us,]
 * write REG17 (re-arm), poll status every gap_us until done; times the AUTO timeout, whether it counts
 * polls, and the arm-to-new-clock delay (awto-2000#290, #312). */
static int cmd_autotime(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t r17, gap_us, limit_ms = 2000, arm = 0x100, settle_us = 0;

	if (!arg_hex(sh, argv[1], 0xFF, &r17) || !arg_num(sh, argv[2], 1000000, &gap_us) ||
	    (argc > 3 && !arg_num(sh, argv[3], 60000, &limit_ms)) ||
	    (argc > 4 && !arg_hex(sh, argv[4], 0xFF, &arm)) ||
	    (argc > 5 && !arg_num(sh, argv[5], 1000000, &settle_us))) {
		return -EINVAL;
	}
	const uint8_t v = r17;
	uint32_t polls = 0;
	uint8_t st = 0;
	int rc = 0;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	if (arm <= 0xFF) {
		const uint8_t ctl[3] = { ST_CTRL, 0x07, (uint8_t)arm };

		rc = sfpga_xfer(ctl, sizeof(ctl), 0);
		sfpga_arm_val = rc ? sfpga_arm_val : (int16_t)arm;
		k_busy_wait(settle_us);
	}
	rc = rc ?: sfpga_write(0x17, &v, 1);
	const uint32_t c0 = k_cycle_get_32();

	k_mutex_unlock(&sfpga_lock);
	while (rc == 0) {
		k_mutex_lock(&sfpga_lock, K_FOREVER);
		rc = sfpga_status(&st);
		k_mutex_unlock(&sfpga_lock);
		polls++;
		if (rc || (st != 0xff && (st & ST_DONE)) ||
		    k_cyc_to_us_floor32(k_cycle_get_32() - c0) / 1000 > limit_ms) {
			break;
		}
		if (gap_us) {
			k_busy_wait(gap_us);
		}
	}
	OUT(sh, "autotime: 17=%02x gap %u us: %s after %u us, %u polls, status 0x%02x rc %d", v, gap_us,
	    (st != 0xff && (st & ST_DONE)) ? "done" : "NOT done", k_cyc_to_us_floor32(k_cycle_get_32() - c0),
	    polls, st, rc);
	return rc;
}

/* stock burst <addr> <n> [8] [x]: ring read, 6-byte header (read_samples_full) or 8 (live view);
 * x = print all n bytes (host parsers), not just the first 64 */
static int cmd_burst(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t addr, n;
	bool hdr8 = false, all = false;

	if (!arg_hex(sh, argv[1], 0xFFFF, &addr) || !arg_num(sh, argv[2], MAX_RX, &n)) {
		return -EINVAL;
	}

	for (size_t i = 3; i < argc; i++) {
		hdr8 |= !strcmp(argv[i], "8");
		all |= !strcmp(argv[i], "x");
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_burst(addr, n, hdr8);

	if (rc == 0) {
		stats(sh, sfpga_rx, n);
		if (all) {
			for (size_t i = 0; i < n; i += 32) {
				char line[32 * 2 + 1];

				for (size_t j = 0; j < 32 && i + j < n; j++) {
					snprintf(&line[2 * j], 3, "%02x", sfpga_rx[i + j]);
				}
				shell_print(sh, "X %04zx %s", addr + i, line);
			}
		} else {
			hexdump(sh, sfpga_rx, MIN(n, 64), addr);
		}
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* stock cap [div] [tbl] [n]: REG 0f = div, arm [c8][07][tbl], wait done, read the last n.
 * Wait limit = 1.25 x ring fill time at 500 MHz / (tbl+1) / (div+1); a trigger that never fires
 * (no signal in normal sweep) shows as a timeout with the last status byte. */
static int cmd_cap(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t div = 49;   /* stock boot: 49 = 5 MS/s */
	uint32_t tbl = 0x31; /* stock tb 10+; 0x81 never refills */
	uint32_t n = 256;

	if ((argc > 1 && !arg_num(sh, argv[1], 0xFFFFFFFF, &div)) ||
	    (argc > 2 && !arg_hex(sh, argv[2], 0xFF, &tbl)) ||
	    (argc > 3 && !arg_num(sh, argv[3], MAX_RX, &n))) {
		return -EINVAL;
	}
	uint32_t fill_us = (uint32_t)((uint64_t)RING_LEN * (div + 1) * (tbl + 1) / 500);
	uint32_t limit_ms = MAX(1, fill_us * 5 / 4 / 1000);
	const uint8_t d4[4] = { div, div >> 8, div >> 16, div >> 24 };
	const uint8_t arm[3] = { ST_CTRL, 0x07, tbl };
	uint8_t st = 0;
	int64_t t0;
	int rc;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	rc = sfpga_write(0x0f, d4, 4);
	rc = rc ?: sfpga_xfer(arm, sizeof(arm), 0);
	if (rc == 0) {
		sfpga_arm_val = tbl;
	}
	t0 = k_uptime_get();
	while (rc == 0) {
		rc = sfpga_status(&st);
		if (rc || (st != 0xff && (st & ST_DONE)) || k_uptime_get() - t0 > limit_ms) {
			break;
		}
		k_msleep(1);
	}
	int64_t took = k_uptime_get() - t0;

	if (rc || st == 0xff || !(st & ST_DONE)) {
		k_mutex_unlock(&sfpga_lock);
		OUTE(sh, "cap: not done after %lld ms (limit %u ms, status 0x%02x, rc %d)",
			    took, limit_ms, st, rc);
		return rc ? rc : -ETIMEDOUT;
	}
	rc = sfpga_read(0x03, 2);
	uint16_t e = sfpga_rx[0] | (sfpga_rx[1] << 8);

	rc = rc ?: sfpga_read(0x01, 2);
	uint16_t wp = sfpga_rx[0] | (sfpga_rx[1] << 8);
	int32_t start = (int32_t)e * 2 - (int32_t)n;   /* stock single-channel read start */

	if (start < 0) {
		start += RING_LEN;
	}
	OUT(sh, "cap: done in %lld ms, status 0x%02x, REG03 0x%04x REG01 0x%04x, start 0x%04x",
		    took, st, e, wp, start);
	rc = rc ?: sfpga_burst(start, n, false);
	if (rc == 0) {
		stats(sh, sfpga_rx, n);
		hexdump(sh, sfpga_rx, MIN(n, 64), start);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* stock awgsine [amp hex] [hz dec]: raw REG1c word (0x6665 = 2.0 V peak at cal 1.0), REG1e 0x7fff (0 V).
 * stock awgv <hz dec> <peak mV dec> [off mV dec]: words from the unit's stored cal (fpga_awg_volts). */
static int awg_report(const struct shell *sh, uint16_t amp, uint16_t off, uint32_t hz, const char *src)
{
	uint32_t en = 0;
	int rc = stock_fpga_awg(amp, off, hz);

	stock_fpga_shadow(0x02, &en);
	OUT(sh, "awg sine: REG1c=0x%04x REG1e=0x%04x %u Hz%s, REG02=0x%02x rc=%d", amp, off, hz, src, en, rc);
	return rc;
}

static int cmd_awgsine(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t amp = 0x6665, hz = 1000;

	if ((argc > 1 && !arg_hex(sh, argv[1], 0xFFFF, &amp)) ||
	    (argc > 2 && !arg_num(sh, argv[2], 0xFFFFFFFF, &hz))) {
		return -EINVAL;
	}
	return awg_report(sh, amp, 0x7fff, hz, " (raw)");
}

static int cmd_awgv(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t hz, peak, off = 0;
	const bool neg = argc > 3 && argv[3][0] == '-';
	uint16_t amp, offw;
	bool cal_ok;

	if (!arg_num(sh, argv[1], 0xFFFFFFFF, &hz) || !arg_num(sh, argv[2], 10000, &peak) ||
	    (argc > 3 && !arg_num(sh, argv[3] + neg, 10000, &off))) {
		return -EINVAL;
	}
	fpga_awg_volts(peak, neg ? -(int32_t)off : (int32_t)off, &amp, &offw, &cal_ok);
	return awg_report(sh, amp, offw, hz, cal_ok ? " (stock cal)" : " (no stock cal: 1/0)");
}

/* stock stats [clear]: register-read retry counters */
static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	OUT(sh, "reads %u retries %u no-answer %u", sfpga_reads, sfpga_retries, sfpga_noanswer);
	if (argc > 1) {
		sfpga_reads = sfpga_retries = sfpga_noanswer = 0;
	}
	k_mutex_unlock(&sfpga_lock);
	return 0;
}

/* stock awgtbl <w0 hex> <fill hex>: one [50][00] frame, 512 BE words, word 0 = w0, rest = fill (awto-2000#312) */
static int cmd_awgtbl(const struct shell *sh, size_t argc, char **argv)
{
	static uint8_t buf[2 + 2 * AWG_PTS];
	uint32_t w0, fill;

	if (!arg_hex(sh, argv[1], 0xFFFF, &w0) || !arg_hex(sh, argv[2], 0xFFFF, &fill)) {
		return -EINVAL;
	}
	buf[0] = ST_AWG;
	buf[1] = 0x00;
	for (unsigned int i = 0; i < AWG_PTS; i++) {
		const uint32_t w = i ? fill : w0;

		buf[2 + 2 * i] = w >> 8;
		buf[3 + 2 * i] = w & 0xff;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_xfer(buf, sizeof(buf), 0);

	k_mutex_unlock(&sfpga_lock);
	OUT(sh, "[50][00] table w0=0x%04x fill=0x%04x rc=%d", w0, fill, rc);
	return rc;
}

/* stock raw <byte hex>...: one frame of exactly these bytes, no reply */
static int cmd_raw(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t d[16];
	size_t n = MIN(argc - 1, sizeof(d));

	for (size_t i = 0; i < n; i++) {
		uint32_t b;

		if (!arg_hex(sh, argv[1 + i], 0xFF, &b)) {
			return -EINVAL;
		}
		d[i] = b;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_xfer(d, n, 0);

	k_mutex_unlock(&sfpga_lock);
	OUT(sh, "raw %zu bytes rc=%d", n, rc);
	return rc;
}

/* stock caplog: last cap_config calls (REG02, REG03, REG0e as written) */
static int cmd_caplog(const struct shell *sh, size_t argc, char **argv)
{
	struct caplog_ent e;

	for (unsigned int i = 0; stock_fpga_caplog(i, &e); i++) {
		if (e.kind != 'c') {
			OUT(sh, "%lld %c trig %04x end %04x", e.ms, e.kind, e.trig, e.end);
			continue;
		}
		OUT(sh, "%lld c r02 %02x r03 %02x %02x %02x r0e %02x wr %x%s", e.ms, e.r02, e.band & 0xff, (e.band >> 8) & 0xff,
		    e.band >> 16, e.mode, e.wrote, e.full ? " full" : "");
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_stock,
	SHELL_CMD_ARG(caplog, NULL, "caplog: last capture configs", cmd_caplog, 1, 0),
	SHELL_CMD_ARG(stats, NULL, "stats [clear]: read retry counters", cmd_stats, 1, 1),
	SHELL_CMD_ARG(rd, NULL, "rd <reg hex> [n dec]: [a0][reg][a0] + n", cmd_rd, 2, 1),
	SHELL_CMD_ARG(wr, NULL, "wr <reg hex> <byte hex>...: [a8][reg][bytes]", cmd_wr, 3, 7),
	SHELL_CMD_ARG(ctl, NULL, "ctl <b1 hex> <b2 hex>: [c8][b1][b2] (arm = 07 <tbl>)", cmd_ctl, 3, 0),
	SHELL_CMD_ARG(afe, NULL, "afe <1|2> <cfg hex>: relay double-write", cmd_afe, 3, 0),
	SHELL_CMD_ARG(status, NULL, "status [count dec] [ms dec]", cmd_status, 1, 2),
	SHELL_CMD_ARG(autotime, NULL, "autotime <r17 hex> <gap us> [limit ms] [arm hex] [settle us]: re-arm, time to done", cmd_autotime, 3, 3),
	SHELL_CMD_ARG(burst, NULL, "burst <addr hex> <n dec> [8] [x]: ring read; x = all bytes", cmd_burst, 3, 2),
	SHELL_CMD_ARG(cap, NULL, "cap [div dec] [tbl hex] [n dec]: set rate, arm, wait, read", cmd_cap, 1, 3),
	SHELL_CMD_ARG(awgsine, NULL, "awgsine [amp hex] [hz dec]: REG1c amp (6665 = 2.0 V peak x 1/cal; ~2.21 V on a unit with cal 0.905), REG1e 0 V, REG18 freq (1000), sine, on", cmd_awgsine, 1, 2),
	SHELL_CMD_ARG(awgv, NULL, "awgv <hz dec> <peak mV dec> [off mV dec, may be -]: sine, words from the unit's stored cal", cmd_awgv, 3, 1),
	SHELL_CMD_ARG(awgtbl, NULL, "awgtbl <w0 hex> <fill hex>: AWG table, word 0 = w0, rest = fill", cmd_awgtbl, 3, 0),
	SHELL_CMD_ARG(raw, NULL, "raw <byte hex>...: one SPI frame of these bytes", cmd_raw, 2, 15),
	SHELL_CMD_ARG(dummy, NULL, "dummy <ff|00>: read dummy byte", cmd_dummy, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(stock, &sub_stock, "Hantek V07 FPGA design, stock SPI protocol (awto-2000#237)", NULL);
