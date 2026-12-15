#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/drv.h"
#include "a2k_board/fpga.h"
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

LOG_MODULE_REGISTER(a2k_fpga, LOG_LEVEL_INF);

/* SPI-v2 frame: CS low, CMD, ADDR_HI, ADDR_LO, payload, CS high (docs/hantek/fpga-spi-v2.md) */
#define CMD_WRITE 0x02u
#define CMD_READ  0x03u
#define HDR_LEN   3u

/* EFB runtime link (USERCODE 0x41573247, spi_frontend_efb.v): SDBRE inserts FF dummies and a 00
 * marker before the first read byte. Read = header, then clock FF until 00, then data. Dummy bound:
 * 12 bytes (benched marker lag 1..2 bytes, headroom for a slower WB clock). */
#define EFB_MAX_DUMMY 12u

/* Minimum STATUS polls before giving up on a freeze; fpga_capture() also waits the window time. */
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
static uint8_t s_tx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
static uint8_t s_rx[HDR_LEN + EFB_MAX_DUMMY + FPGA_MAX_BURST];
static bool s_efb;   /* marker framing for reads, set after loading the AW2G image */

void fpga_set_efb_framing(bool efb)
{
	s_efb = efb;
}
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
	size_t lead = (s_efb && cmd == CMD_READ) ? EFB_MAX_DUMMY : 0;

	memset(&s_tx[HDR_LEN + n], 0xFF, lead);
	const struct spi_buf tb = { .buf = s_tx, .len = HDR_LEN + lead + n };
	const struct spi_buf rb = { .buf = s_rx, .len = HDR_LEN + lead + n };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };
	const struct spi_buf_set rxs = { .buffers = &rb, .count = 1 };
	int rc = spi_transceive_dt(&s_spi, &txs, &rxs);

	if (rc == 0 && rd && lead) {
		size_t m = HDR_LEN;

		while (m < HDR_LEN + lead && s_rx[m] != 0x00) {
			m++;
		}
		if (m == HDR_LEN + lead) {
			LOG_ERR("fpga: no 00 marker in %u bytes after the header (%u)", (unsigned)lead, HDR_LEN);
			rc = -ENODEV;
		} else {
			memcpy(rd, &s_rx[m + 1], n);
		}
	} else if (rc == 0 && rd) {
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

static uint8_t s_last_status;

int fpga_capture(const struct fpga_trigger *trig, uint8_t *wp_trig)
{
	const uint8_t tcfg[] = { trig->edge, trig->level, trig->hyst };
	const uint8_t arm = 1;
	const uint8_t force = trig->force;
	uint8_t st = 0;
	int rc;
	/* Fill + post at 250 MSa/s >> decim, x1.25 (aggressive limit) + 2 ms of SPI poll overhead. */
	const int64_t limit_ms = (((((uint32_t)FPGA_CAPTURE_DEPTH + trig->post) << trig->decim) / 250u) * 5u / 4u) / 1000u + 2;
	const int64_t end = k_uptime_get() + limit_ms;

	rc = fpga_write(FPGA_REG_FORCE, &force, 1);
	rc = rc ?: fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));
	rc = rc ?: fpga_write(FPGA_REG_DECIM, &trig->decim, 1);
	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, &trig->post, 1);
	rc = rc ?: fpga_write(FPGA_REG_CTRL, &arm, 1);
	for (int i = 0; rc == 0 && (i < CAPTURE_POLLS || k_uptime_get() < end); i++) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			return fpga_read(FPGA_REG_WPTRIG, wp_trig, 1);
		}
	}
	if (rc == 0) {
		LOG_WRN("fpga: capture not frozen after %d status polls, STATUS=0x%02x (bit0 armed, bit1 triggered, bit2 frozen)%s",
			CAPTURE_POLLS, st, trig->force ? "" : "; no edge crossed the level, try force");
		s_last_status = st;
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
	const uint8_t held = cfg & ~FPGA_AFE_COILS;
	int rc = fpga_write(reg, &cfg, 1);

	if (rc == 0 && (cfg & FPGA_AFE_COILS)) {
		k_msleep(AFE_PULSE_MS);
		rc = fpga_write(reg, &held, 1);
		k_msleep(AFE_SETTLE_MS);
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

int fpga_offset_set(unsigned int ch, uint16_t word)
{
	if (ch > 1) {
		return -EINVAL;
	}
	const uint8_t w[2] = { word, word >> 8 };
	uint8_t fast = 0;
	int rc = fpga_write(FPGA_REG_PWM1 + 2 * ch, w, sizeof(w));

	if (rc == 0 && ch == 1) {
		rc = fpga_read(FPGA_REG_FAST, &fast, 1);
		fast |= BIT(2);
		rc = rc ?: fpga_write(FPGA_REG_FAST, &fast, 1);
	}
	return rc;
}

int fpga_awg_set(unsigned int wave, uint32_t hz, unsigned int shift, bool pin60)
{
	if (wave > 3 || shift > 3 || hz > 62500000u) {
		return -EINVAL;
	}
	const uint32_t w = (uint32_t)(((uint64_t)hz << 32) / 125000000u);
	const uint8_t freq[4] = { w, w >> 8, w >> 16, w >> 24 };
	const uint8_t ctrl = (hz ? BIT(0) : 0) | (wave << 1) | (pin60 ? BIT(3) : 0) | (shift << 4);
	int rc = fpga_write(FPGA_REG_AWG_FREQ, freq, sizeof(freq));

	return rc ?: fpga_write(FPGA_REG_AWG_CTRL, &ctrl, 1);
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
	int rc = spi_transceive_dt(&s_spi, &txs, &rxs);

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
	uint16_t addr = strtoul(argv[1], NULL, 16);
	size_t n = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
	static uint8_t buf[FPGA_MAX_BURST];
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
	uint16_t addr = strtoul(argv[1], NULL, 16);
	uint8_t buf[16];
	size_t n = MIN(argc - 2, sizeof(buf));

	for (size_t i = 0; i < n; i++) {
		buf[i] = strtoul(argv[2 + i], NULL, 16);
	}
	int rc = fpga_write(addr, buf, n);

	if (rc) {
		shell_error(sh, "fpga write: rc=%d", rc);
	}
	return rc;
}

/* fpga capture [level] [n] [force] [decim]: rising edge, hysteresis 8, n/2 post-trigger samples.
 * decim = log2: sample period 4 ns << decim; 10 puts a 256-sample ring at about 1 ms. */
static int cmd_capture(const struct shell *sh, size_t argc, char **argv)
{
	struct fpga_trigger trig = { .edge = FPGA_EDGE_RISING, .level = 128, .hyst = 8 };
	size_t n = argc > 2 ? MIN(strtoul(argv[2], NULL, 0), 250) : 16;
	static uint8_t win[FPGA_CAPTURE_DEPTH];
	uint8_t wp = 0;

	if (argc > 1) {
		trig.level = strtoul(argv[1], NULL, 0);
	}
	trig.force = argc > 3 && !strcmp(argv[3], "force");
	trig.decim = argc > 4 ? MIN(strtoul(argv[4], NULL, 0), 15) : 0;
	trig.post = MAX(n / 2, 1);
	int rc = fpga_capture(&trig, &wp);

	if (rc) {
		shell_error(sh, "fpga capture: rc=%d%s, STATUS=0x%02x (bit0 armed, bit1 triggered, bit2 frozen)%s", rc,
			    rc == -ETIMEDOUT ? " (timeout)" : "", s_last_status,
			    trig.force ? "" : "; no edge crossed the level: retry with 'force'");
		return rc;
	}
	uint16_t start = (uint16_t)((wp - n / 2) & (FPGA_CAPTURE_DEPTH - 1));

	rc = fpga_read(FPGA_CAPTURE_BASE + start, win, n);
	if (rc) {
		shell_error(sh, "fpga capture: window read rc=%d", rc);
		return rc;
	}
	shell_print(sh, "fpga capture: frozen, level=%u decim=%u (%u ns/sample) wp_trig=%u, window from %u:",
		    trig.level, trig.decim, 4u << trig.decim, wp, start);
	hexdump(sh, start, win, n);
	return 0;
}

/* fpga offset <1|2> <hex word>: front-end offset PWM (pads 3 and 2); high fraction = 1 - word / 65536 */
static int cmd_offset(const struct shell *sh, size_t argc, char **argv)
{
	unsigned int ch = strtoul(argv[1], NULL, 0);
	uint16_t word = strtoul(argv[2], NULL, 16);

	if (ch < 1 || ch > 2) {
		shell_error(sh, "fpga offset: channel is 1 or 2");
		return -EINVAL;
	}
	int rc = fpga_offset_set(ch - 1, word);

	shell_print(sh, "fpga offset: CH%u word 0x%04x, rc=%d", ch, word, rc);
	return rc;
}

/* fpga awg <sine|square|ramp|tri|off> [hz] [shift] [mute0]: aw2 DDS to the DAC (EFB image) */
static int cmd_awg(const struct shell *sh, size_t argc, char **argv)
{
	static const char *const names[] = { "sine", "square", "ramp", "tri" };
	unsigned int wave = 0;
	uint32_t hz = 0;

	if (strcmp(argv[1], "off")) {
		for (wave = 0; wave < ARRAY_SIZE(names) && strcmp(argv[1], names[wave]); wave++) {
		}
		if (wave == ARRAY_SIZE(names)) {
			shell_error(sh, "fpga awg: wave is sine|square|ramp|tri|off");
			return -EINVAL;
		}
		hz = argc > 2 ? strtoul(argv[2], NULL, 0) : 1000;
	}
	unsigned int shift = argc > 3 ? strtoul(argv[3], NULL, 0) : 0;
	bool pin60 = !(argc > 4 && !strcmp(argv[4], "mute0"));
	int rc = fpga_awg_set(wave, hz, shift, pin60);

	shell_print(sh, "fpga awg: %s %u Hz, amplitude >> %u, pin60=%d, rc=%d", hz ? argv[1] : "off", hz, shift,
		    pin60, rc);
	return rc;
}

/* fpga dbg: ADC/ring clock check. Arms a capture that cannot trigger (level 255, rising) and
 * samples the ring pair write address (reg 0x1F28): it moves only while the 125 MHz domain runs. */
static int cmd_dbg(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	const uint8_t tcfg[] = { FPGA_EDGE_RISING, 255, 8 }, z = 0, post = 30, go = 1;
	uint8_t wr[3];
	int rc = fpga_write(FPGA_REG_FORCE, &z, 1);

	rc = rc ?: fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));
	rc = rc ?: fpga_write(FPGA_REG_DECIM, &z, 1);
	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, &post, 1);
	rc = rc ?: fpga_write(FPGA_REG_CTRL, &go, 1);
	for (int i = 0; rc == 0 && i < 3; i++) {
		rc = fpga_read(0x1F28, &wr[i], 1);
		k_busy_wait(137); /* odd, so the 128-pair address cannot alias to the same value */
	}
	if (rc) {
		shell_error(sh, "fpga dbg: rc=%d", rc);
		return rc;
	}
	shell_print(sh, "ring wr : pair addr low byte %02x %02x %02x (moves while armed) %s", wr[0], wr[1], wr[2],
		    (wr[0] != wr[1] || wr[1] != wr[2]) ? "RUNNING" : "STOPPED");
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

/* Dynamic set: machxo2_load.c adds status/refresh/load/probe to the same root. */
SHELL_SUBCMD_SET_CREATE(sub_fpga, (fpga));
SHELL_SUBCMD_ADD((fpga), ping, NULL, "Check aw2_gateware responds on SPI1", cmd_probe, 0, 0);
SHELL_SUBCMD_ADD((fpga), ident, NULL, "Stock design ident register (REG 0x05)", cmd_ident, 0, 0);
SHELL_SUBCMD_ADD((fpga), read, NULL, "read <addr hex> [n]", cmd_read, 2, 1);
SHELL_SUBCMD_ADD((fpga), write, NULL, "write <addr> <byte>...", cmd_write, 3, 15);
SHELL_SUBCMD_ADD((fpga), capture, NULL, "capture [level] [n] [force] [decim]: arm, wait, print window; force = trigger without an edge; decim = log2 (10 = ~1 ms ring)", cmd_capture, 1, 4);
SHELL_SUBCMD_ADD((fpga), offset, NULL, "offset <1|2> <hex word>: front-end offset PWM, 8000 = 50 %", cmd_offset, 3, 0);
SHELL_SUBCMD_ADD((fpga), awg, NULL, "awg <sine|square|ramp|tri|off> [hz] [shift] [mute0]: DDS out (EFB image)", cmd_awg, 2, 3);
SHELL_SUBCMD_ADD((fpga), dbg, NULL, "dbg: ring write address moves = ADC clock domain running", cmd_dbg, 1, 0);
SHELL_SUBCMD_ADD((fpga), afe, NULL, "afe <1|2> <mV/div> [ac|dc|gnd] [bw]: set front end", cmd_afe, 3, 2);
SHELL_CMD_REGISTER(fpga, &sub_fpga, "aw2_gateware SPI-v2 access", NULL);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_FPGA */
