/* `stock` shell: drive the Hantek V07 design still in the FPGA, before aw2_gateware replaces it.
 * Wire protocol per the stock decompile (awto-2000#237): one CS (PA4) per transaction,
 * multi-byte values little-endian, reads clock a dummy byte (stock 0xFF). Diag builds only. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/diag_log.h"
#include "a2k_board/stock_fpga.h"

/* Shell output, mirrored to the LCD diag screen */
#define OUT(sh, ...)  do { shell_print(sh, __VA_ARGS__); diag_logf(__VA_ARGS__); } while (0)
#define OUTE(sh, ...) do { shell_error(sh, __VA_ARGS__); diag_logf(__VA_ARGS__); } while (0)

#define ST_WRITE   0xa8
#define ST_CTRL    0xc8
#define ST_READ    0xa0
#define ST_BURST   0xa4
#define ST_AWG     0x50

#define RING_LEN   0x1800   /* stock capture ring, bytes */
#define MAX_RX     1024     /* one burst read per shell command */
#define AWG_PTS    512      /* stock fw_awg_build_table: 512 x BE int16, negated */

#define ST_DONE    BIT(1)   /* REG 00: 1 = capture done / data ready; 0xFF = no answer */

/* Stock fw_fpga_ch1_frontend: coil write, 50 ms, held write, 50 ms (fw_delay_ms(0x32)). */
#define RELAY_MS   50

static const struct spi_dt_spec s_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

static uint8_t s_dummy[MAX_RX];
static uint8_t s_rx[MAX_RX];
static uint8_t s_dummy_val = 0xff;
static K_MUTEX_DEFINE(s_lock);

/* One CS window: send hdr, then clock n dummy bytes into s_rx. */
static int xfer(const uint8_t *hdr, size_t hlen, size_t n)
{
	if (n > MAX_RX) {
		return -EINVAL;
	}
	memset(s_dummy, s_dummy_val, n);
	struct spi_buf tb[2] = { { .buf = (void *)hdr, .len = hlen }, { .buf = s_dummy, .len = n } };
	struct spi_buf rb[2] = { { .buf = NULL, .len = hlen }, { .buf = s_rx, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_spi, &txs, &rxs);
}

/* Last value written per register (LE), for the diag text page; the FPGA has no write readback. */
static const uint8_t s_track[] = { 0x00, 0x01, 0x02, 0x03, 0x06, 0x08, 0x0a,
				   0x0c, 0x0e, 0x0f, 0x17, 0x18, 0x1c, 0x1e };
static uint32_t s_shadow[ARRAY_SIZE(s_track)];
static uint16_t s_shadow_valid;
static int16_t s_arm = -1;        /* last CTRL 07 byte */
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

static int st_write(uint8_t reg, const uint8_t *d, size_t n)
{
	uint8_t hdr[2 + 8] = { ST_WRITE, reg };

	if (n > 8) {
		return -EINVAL;
	}
	memcpy(&hdr[2], d, n);
	int rc = xfer(hdr, 2 + n, 0);

	if (rc == 0) {
		note_write(reg, d, n);
	}
	return rc;
}

/* V07 drops ~1 in 200 transactions (reply all 0xFF); reads are idempotent, so retry. Writes have
 * no readback on V07 and cannot be verified, so they are not retried. */
#define READ_TRIES 3
static uint32_t s_reads, s_retries, s_noanswer;

static bool all_ff_buf(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (b[i] != 0xff) {
			return false;
		}
	}
	return true;
}

static bool all_ff(size_t n)
{
	return all_ff_buf(s_rx, n);
}

static int st_read(uint8_t reg, size_t n)
{
	const uint8_t hdr[3] = { ST_READ, reg, ST_READ };
	int rc = 0;

	s_reads++;
	for (int t = 0; t < READ_TRIES; t++) {
		rc = xfer(hdr, sizeof(hdr), n);
		if (rc || !all_ff(n)) {
			return rc;
		}
		if (t + 1 < READ_TRIES) {
			s_retries++;
		}
	}
	s_noanswer++;   /* genuine 0xFF replies land here too; caller still sees the data */
	return rc;
}

static size_t read_len(uint8_t reg)
{
	switch (reg) {
	case 0x00: return 1;
	case 0x05: return 8;
	case 0x0c: return 4;
	default:   return 2;   /* 01, 03 */
	}
}

static int st_status(uint8_t *st)
{
	int rc = st_read(0x00, 1);

	*st = s_rx[0];
	if (rc == 0) {
		diag_fpga_status_set(*st);
	}
	return rc;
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
	s_dummy_val = strtoul(argv[1], NULL, 16);
	OUT(sh, "read dummy byte 0x%02x", s_dummy_val);
	return 0;
}

/* stock rd <reg> [n] */
static int cmd_rd(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint8_t reg = strtoul(argv[1], NULL, 0);
	size_t n = argc > 2 ? strtoul(argv[2], NULL, 0) : read_len(reg);

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_read(reg, n);

	if (rc == 0) {
		OUT(sh, "[a0][%02x][a0] dummy 0x%02x:", reg, s_dummy_val);
		hexdump(sh, s_rx, n, 0);
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

/* stock wr <reg> <byte>... */
static int cmd_wr(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint8_t reg = strtoul(argv[1], NULL, 0);
	uint8_t d[8];
	size_t n = MIN(argc - 2, sizeof(d));

	for (size_t i = 0; i < n; i++) {
		d[i] = strtoul(argv[2 + i], NULL, 0);
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_write(reg, d, n);

	k_mutex_unlock(&s_lock);
	OUT(sh, "[a8][%02x] + %zu bytes rc=%d", reg, n, rc);
	return rc;
}

/* stock ctl <b1> <b2>: stock arm is [c8][07][g_timebase_fpga_arm_table[tb]] */
static int cmd_ctl(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	const uint8_t hdr[3] = { ST_CTRL, strtoul(argv[1], NULL, 0), strtoul(argv[2], NULL, 0) };

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = xfer(hdr, sizeof(hdr), 0);

	if (rc == 0 && hdr[1] == 0x07) {
		s_arm = hdr[2];
	}
	k_mutex_unlock(&s_lock);
	OUT(sh, "[c8][%02x][%02x] rc=%d", hdr[1], hdr[2], rc);
	return rc;
}

/* Coil write cfg, RELAY_MS, held write cfg & 0xf6, RELAY_MS (stock relay double-write); ch 0-based. */
int stock_fpga_afe_set(unsigned int ch, uint8_t cfg)
{
	const uint8_t held = cfg & 0xf6;

	if (ch > 1) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_write(ch, &cfg, 1);

	k_msleep(RELAY_MS);
	rc = rc ?: st_write(ch, &held, 1);
	k_msleep(RELAY_MS);
	k_mutex_unlock(&s_lock);
	return rc;
}

/* 1-based channel wrapper (relay test screen). */
int stock_fpga_afe_write(unsigned int ch, uint8_t cfg)
{
	return (ch < 1 || ch > 2) ? -EINVAL : stock_fpga_afe_set(ch - 1, cfg);
}

/* stock afe <1|2> <cfg>: stock relay double-write */
static int cmd_afe(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	unsigned int ch = strtoul(argv[1], NULL, 0);
	uint8_t cfg = strtoul(argv[2], NULL, 0);

	if (ch < 1 || ch > 2) {
		return -EINVAL;
	}
	int rc = stock_fpga_afe_set(ch - 1, cfg);

	OUT(sh, "CH%u cfg 0x%02x then 0x%02x rc=%d", ch, cfg, cfg & 0xf6, rc);
	return rc;
}

/* stock status [count] [ms]: status byte over time (bits 0, [4:2] unknown; #237 q9) */
static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	int count = argc > 1 ? strtol(argv[1], NULL, 0) : 1;
	int ms = argc > 2 ? strtol(argv[2], NULL, 0) : 10;

	for (int i = 0; i < count; i++) {
		uint8_t st;

		k_mutex_lock(&s_lock, K_FOREVER);
		int rc = st_status(&st);

		k_mutex_unlock(&s_lock);
		if (rc) {
			return rc;
		}
		OUT(sh, "%4d: 0x%02x done=%u ph=%u b0=%u awg=%u", i, st, !!(st & ST_DONE),
			    (st >> 2) & 7, st & 1, !!(st & BIT(6)));
		if (i + 1 < count) {
			k_msleep(ms);
		}
	}
	return 0;
}

static int burst(uint16_t addr, size_t n, bool hdr8)
{
	const uint8_t hdr[8] = { ST_BURST, 0x01, addr & 0xff, addr >> 8,
				 ST_BURST, 0x01, ST_BURST, 0x01 };

	return xfer(hdr, hdr8 ? 8 : 6, n);
}

/* stock burst <addr> <n> [8] [x]: ring read, 6-byte header (read_samples_full) or 8 (live view);
 * x = print all n bytes (host parsers), not just the first 64 */
static int cmd_burst(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint16_t addr = strtoul(argv[1], NULL, 0);
	size_t n = MIN(strtoul(argv[2], NULL, 0), MAX_RX);
	bool hdr8 = false, all = false;

	for (size_t i = 3; i < argc; i++) {
		hdr8 |= !strcmp(argv[i], "8");
		all |= !strcmp(argv[i], "x");
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = burst(addr, n, hdr8);

	if (rc == 0) {
		stats(sh, s_rx, n);
		if (all) {
			for (size_t i = 0; i < n; i += 32) {
				char line[32 * 2 + 1];

				for (size_t j = 0; j < 32 && i + j < n; j++) {
					snprintf(&line[2 * j], 3, "%02x", s_rx[i + j]);
				}
				shell_print(sh, "X %04zx %s", addr + i, line);
			}
		} else {
			hexdump(sh, s_rx, MIN(n, 64), addr);
		}
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

/* stock cap [div] [tbl] [n]: REG 0f = div, arm [c8][07][tbl], wait done, read the last n.
 * Wait limit = 1.25 x ring fill time at 500 MHz / (tbl+1) / (div+1); a trigger that never fires
 * (no signal in normal sweep) shows as a timeout with the last status byte. */
static int cmd_cap(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint32_t div = argc > 1 ? strtoul(argv[1], NULL, 0) : 49;   /* stock boot: 49 = 5 MS/s */
	uint8_t tbl = argc > 2 ? strtoul(argv[2], NULL, 0) : 0x31;  /* stock tb 10+; 0x81 never refills */
	size_t n = argc > 3 ? MIN(strtoul(argv[3], NULL, 0), MAX_RX) : 256;
	uint32_t fill_us = (uint32_t)((uint64_t)RING_LEN * (div + 1) * (tbl + 1) / 500);
	uint32_t limit_ms = MAX(1, fill_us * 5 / 4 / 1000);
	const uint8_t d4[4] = { div, div >> 8, div >> 16, div >> 24 };
	const uint8_t arm[3] = { ST_CTRL, 0x07, tbl };
	uint8_t st = 0;
	int64_t t0;
	int rc;

	k_mutex_lock(&s_lock, K_FOREVER);
	rc = st_write(0x0f, d4, 4);
	rc = rc ?: xfer(arm, sizeof(arm), 0);
	if (rc == 0) {
		s_arm = tbl;
	}
	t0 = k_uptime_get();
	while (rc == 0) {
		rc = st_status(&st);
		if (rc || (st != 0xff && (st & ST_DONE)) || k_uptime_get() - t0 > limit_ms) {
			break;
		}
		k_msleep(1);
	}
	int64_t took = k_uptime_get() - t0;

	if (rc || st == 0xff || !(st & ST_DONE)) {
		k_mutex_unlock(&s_lock);
		OUTE(sh, "cap: not done after %lld ms (limit %u ms, status 0x%02x, rc %d)",
			    took, limit_ms, st, rc);
		return rc ? rc : -ETIMEDOUT;
	}
	rc = st_read(0x03, 2);
	uint16_t e = s_rx[0] | (s_rx[1] << 8);

	rc = rc ?: st_read(0x01, 2);
	uint16_t wp = s_rx[0] | (s_rx[1] << 8);
	int32_t start = (int32_t)e * 2 - (int32_t)n;   /* stock single-channel read start */

	if (start < 0) {
		start += RING_LEN;
	}
	OUT(sh, "cap: done in %lld ms, status 0x%02x, REG03 0x%04x REG01 0x%04x, start 0x%04x",
		    took, st, e, wp, start);
	rc = rc ?: burst(start, n, false);
	if (rc == 0) {
		stats(sh, s_rx, n);
		hexdump(sh, s_rx, MIN(n, 64), start);
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

/* stock awgsine [amp]: stock fw_awg_mode_enable order: REG1c amplitude (LE, 0x6665 = 2 V),
 * REG1e DC offset (0x7fff = 0 V; unset it wraps the sine into a square), full-scale table
 * (BE int16, negated), REG02 bit6 set on top of the last REG02 write. */
static int cmd_awgsine(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	uint16_t amp = argc > 1 ? strtoul(argv[1], NULL, 0) : 0x6665;
	static uint8_t buf[2 + 2 * AWG_PTS];
	const uint8_t amp_le[2] = { amp & 0xff, amp >> 8 };
	const uint8_t off_le[2] = { 0xff, 0x7f };
	uint32_t r02 = 0;

	stock_fpga_shadow(0x02, &r02);
	const uint8_t en = r02 | 0x40;

	buf[0] = ST_AWG;
	buf[1] = 0x00;
	for (int i = 0; i < AWG_PTS; i++) {
		int16_t v = -(int16_t)(32767.0f * sinf(2.0f * 3.14159265f * i / AWG_PTS));

		buf[2 + 2 * i] = (uint16_t)v >> 8;
		buf[3 + 2 * i] = v & 0xff;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_write(0x1c, amp_le, 2);

	rc = rc ?: st_write(0x1e, off_le, 2);
	rc = rc ?: xfer(buf, sizeof(buf), 0);
	rc = rc ?: st_write(0x02, &en, 1);
	k_mutex_unlock(&s_lock);
	OUT(sh, "awg sine: REG1c=0x%04x REG1e=0x7fff table %d pts, REG02=0x%02x rc=%d (freq: stock wr 0x18)",
		    amp, AWG_PTS, en, rc);
	return rc;
}

/* stock stats [clear]: register-read retry counters */
static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	diag_log_show();
	k_mutex_lock(&s_lock, K_FOREVER);
	OUT(sh, "reads %u retries %u no-answer %u", s_reads, s_retries, s_noanswer);
	if (argc > 1) {
		s_reads = s_retries = s_noanswer = 0;
	}
	k_mutex_unlock(&s_lock);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_stock,
	SHELL_CMD_ARG(stats, NULL, "stats [clear]: read retry counters", cmd_stats, 1, 1),
	SHELL_CMD_ARG(rd, NULL, "rd <reg> [n]: [a0][reg][a0] + n", cmd_rd, 2, 1),
	SHELL_CMD_ARG(wr, NULL, "wr <reg> <byte>...: [a8][reg][bytes]", cmd_wr, 3, 7),
	SHELL_CMD_ARG(ctl, NULL, "ctl <b1> <b2>: [c8][b1][b2] (arm = 07 <tbl>)", cmd_ctl, 3, 0),
	SHELL_CMD_ARG(afe, NULL, "afe <1|2> <cfg>: relay double-write", cmd_afe, 3, 0),
	SHELL_CMD_ARG(status, NULL, "status [count] [ms]", cmd_status, 1, 2),
	SHELL_CMD_ARG(burst, NULL, "burst <addr> <n> [8] [x]: ring read; x = all bytes", cmd_burst, 3, 2),
	SHELL_CMD_ARG(cap, NULL, "cap [div] [tbl] [n]: set rate, arm, wait, read", cmd_cap, 1, 3),
	SHELL_CMD_ARG(awgsine, NULL, "awgsine [amp]: REG1c amp (0x6665=2 V), REG1e 0 V, sine table, AWG on", cmd_awgsine, 1, 1),
	SHELL_CMD_ARG(dummy, NULL, "dummy <ff|00>: read dummy byte", cmd_dummy, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(stock, &sub_stock, "Hantek V07 FPGA design, stock SPI protocol (awto-2000#237)", NULL);

int stock_fpga_ident(uint8_t id[8])
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_read(0x05, 8);

	memcpy(id, s_rx, 8);
	k_mutex_unlock(&s_lock);
	return rc;
}

int stock_fpga_awg_present(void)
{
	uint8_t st = 0xFF;

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_status(&st);

	k_mutex_unlock(&s_lock);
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

int stock_fpga_arm(void) { return s_arm; }

int stock_fpga_afe_coil(unsigned int ch) { return ch < 2 ? s_afe_coil[ch] : 0; }

/* Three short reads; a shell command holding the lock (cap waits) must not stall the UI. */
#define LIVE_LOCK_MS 5

int stock_fpga_live(struct stock_live *l)
{
	if (k_mutex_lock(&s_lock, K_MSEC(LIVE_LOCK_MS)) != 0) {
		return -EBUSY;
	}
	int rc = st_status(&l->status);

	rc = rc ?: st_read(0x01, 2);
	l->reg01 = s_rx[0] | (s_rx[1] << 8);
	rc = rc ?: st_read(0x03, 2);
	l->reg03 = s_rx[0] | (s_rx[1] << 8);
	k_mutex_unlock(&s_lock);
	return rc;
}

bool stock_fpga_v07(void)
{
	static bool s_known;
	uint8_t id[8];

	if (!s_known && stock_fpga_ident(id) == 0 && id[6] == 7 && !all_ff_buf(id, 8)) {
		s_known = true;
	}
	return s_known;
}

/* Stock fw_apply_capture_mode: delay after the arm byte, before REG 0f. */
#define ARM_SETTLE_MS 50
#define REG0E_BOTH    0x0c   /* bit2 CH1 on, bit3 CH2 on: ring is CH1/CH2 byte pairs */
#define REG02_TRIG_CH1 0x01

int stock_fpga_cap_config(const struct stock_cap *c)
{
	const uint8_t div4[4] = { c->div, c->div >> 8, c->div >> 16, c->div >> 24 };
	const uint8_t post[2] = { c->post, c->post >> 8 };
	const uint8_t arm[3] = { ST_CTRL, 0x07, c->arm };
	const uint8_t both = REG0E_BOTH;
	const uint8_t off0[2] = { c->off[0], c->off[0] >> 8 };
	const uint8_t off1[2] = { c->off[1], c->off[1] >> 8 };
	uint32_t r02 = 0;

	k_mutex_lock(&s_lock, K_FOREVER);
	stock_fpga_shadow(0x02, &r02);
	const uint8_t trig = r02 | REG02_TRIG_CH1;
	int rc = st_write(0x0a, off0, 2);

	rc = rc ?: st_write(0x0c, off1, 2);
	rc = rc ?: st_write(0x02, &trig, 1);
	rc = rc ?: st_write(0x03, c->band, 3);
	rc = rc ?: xfer(arm, sizeof(arm), 0);
	if (rc == 0) {
		s_arm = c->arm;
		k_msleep(ARM_SETTLE_MS);
	}
	rc = rc ?: st_write(0x0f, div4, 4);
	rc = rc ?: st_write(0x0e, &both, 1);
	rc = rc ?: st_write(0x06, post, 2);
	rc = rc ?: st_write(0x08, post, 2);
	k_mutex_unlock(&s_lock);
	return rc;
}

static bool shadow_is(uint8_t reg, uint32_t want)
{
	uint32_t v;

	return stock_fpga_shadow(reg, &v) && v == want;
}

bool stock_fpga_cap_is(const struct stock_cap *c)
{
	uint32_t r02 = 0;

	stock_fpga_shadow(0x02, &r02);
	return s_arm == c->arm && (r02 & REG02_TRIG_CH1) && shadow_is(0x0f, c->div) &&
	       shadow_is(0x03, c->band[0] | c->band[1] << 8 | c->band[2] << 16) &&
	       shadow_is(0x0e, REG0E_BOTH) && shadow_is(0x0a, c->off[0]) &&
	       shadow_is(0x0c, c->off[1]) && shadow_is(0x06, c->post) && shadow_is(0x08, c->post);
}

int stock_fpga_cap_arm(void)
{
	const uint8_t edge = 0x01;   /* bit0 has no visible effect on V07 */

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_write(0x17, &edge, 1);

	k_mutex_unlock(&s_lock);
	return rc;
}

int stock_fpga_cap_poll(uint16_t *trig, uint16_t *end)
{
	uint8_t st;

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = st_status(&st);

	if (rc == 0 && st == 0xff) {
		rc = -EIO;
	} else if (rc == 0 && !(st & ST_DONE)) {
		rc = -EAGAIN;
	}
	rc = rc ?: st_read(0x01, 2);
	*trig = (s_rx[0] | (s_rx[1] << 8)) * 2;
	rc = rc ?: st_read(0x03, 2);
	*end = (s_rx[0] | (s_rx[1] << 8)) * 2;
	k_mutex_unlock(&s_lock);
	return rc;
}

/* One burst of n bytes at 'addr' into ch1/ch2 from pair index 'at'; retries an all-0xFF reply. */
static int read_part(uint16_t addr, size_t n, uint8_t *ch1, uint8_t *ch2, size_t at)
{
	int rc = 0;

	for (int t = 0; t < READ_TRIES; t++) {
		rc = burst(addr, n, false);
		if (rc || !all_ff(n)) {
			break;
		}
	}
	for (size_t i = 0; rc == 0 && i < n / 2; i++) {
		ch1[at + i] = s_rx[2 * i];
		ch2[at + i] = s_rx[2 * i + 1];
	}
	return rc;
}

int stock_fpga_cap_read(uint16_t start, uint8_t *ch1, uint8_t *ch2, size_t pairs)
{
	size_t n = pairs * 2;
	size_t head = MIN(n, STOCK_RING - start);

	if (n > MAX_RX || start >= STOCK_RING || (start | head) & 1) {
		return -EINVAL;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = read_part(start, head, ch1, ch2, 0);

	if (rc == 0 && head < n) {
		rc = read_part(0, n - head, ch1, ch2, head / 2);
	}
	k_mutex_unlock(&s_lock);
	return rc;
}
