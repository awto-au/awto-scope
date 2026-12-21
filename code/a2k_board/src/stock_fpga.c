/* Hantek V07 design still in the FPGA, before aw2_gateware replaces it: stock-protocol transport,
 * register shadow, live API. Shell commands: stock_fpga_shell.c.
 * Wire protocol per the stock decompile (awto-2000#237): one CS (PA4) per transaction,
 * multi-byte values little-endian, reads clock a dummy byte (stock 0xFF). */
#include <errno.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/kernel.h>
#include "a2k/dsp/awg_wave.h"
#include "a2k_board/diag_log.h"
#include "a2k_board/stock_fpga.h"
#include "stock_fpga_priv.h"

static const struct spi_dt_spec s_spi = SPI_DT_SPEC_GET(
	DT_NODELABEL(fpga_spi), SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

static uint8_t s_dummy[MAX_RX];
uint8_t sfpga_rx[MAX_RX];
uint8_t sfpga_dummy_val = 0xff;
K_MUTEX_DEFINE(sfpga_lock);

/* One CS window: send hdr, then clock n dummy bytes into sfpga_rx. */
int sfpga_xfer(const uint8_t *hdr, size_t hlen, size_t n)
{
	if (n > MAX_RX) {
		return -EINVAL;
	}
	memset(s_dummy, sfpga_dummy_val, n);
	struct spi_buf tb[2] = { { .buf = (void *)hdr, .len = hlen }, { .buf = s_dummy, .len = n } };
	struct spi_buf rb[2] = { { .buf = NULL, .len = hlen }, { .buf = sfpga_rx, .len = n } };
	const struct spi_buf_set txs = { .buffers = tb, .count = n ? 2 : 1 };
	const struct spi_buf_set rxs = { .buffers = rb, .count = n ? 2 : 1 };

	return aw2_spi1_transceive(&s_spi, &txs, &rxs);
}

/* Last value written per register (LE), for the diag text page; the FPGA has no write readback. */
static const uint8_t s_track[] = { 0x00, 0x01, 0x02, 0x03, 0x06, 0x08, 0x0a,
				   0x0c, 0x0e, 0x0f, 0x17, 0x18, 0x1c, 0x1e };
static uint32_t s_shadow[ARRAY_SIZE(s_track)];
static uint16_t s_shadow_valid;
int16_t sfpga_arm_val = -1;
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
	} else if (reg < 2 && n && s_afe_coil[reg]) {
		s_afe_coil[reg] = d[0] | (s_afe_coil[reg] & 0x09);   /* held write: keep coil, take the rest */
	}
}

int sfpga_write(uint8_t reg, const uint8_t *d, size_t n)
{
	uint8_t hdr[2 + 8] = { ST_WRITE, reg };

	if (n > 8) {
		return -EINVAL;
	}
	memcpy(&hdr[2], d, n);
	int rc = sfpga_xfer(hdr, 2 + n, 0);

	if (rc == 0) {
		note_write(reg, d, n);
	}
	return rc;
}

/* V07 drops ~1 in 200 transactions (reply all 0xFF); reads are idempotent, so retry. Writes have
 * no readback on V07 and cannot be verified, so they are not retried. */
#define READ_TRIES 3
uint32_t sfpga_reads, sfpga_retries, sfpga_noanswer;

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
	return all_ff_buf(sfpga_rx, n);
}

int sfpga_read(uint8_t reg, size_t n)
{
	const uint8_t hdr[3] = { ST_READ, reg, ST_READ };
	int rc = 0;

	sfpga_reads++;
	for (int t = 0; t < READ_TRIES; t++) {
		rc = sfpga_xfer(hdr, sizeof(hdr), n);
		if (rc || !all_ff(n)) {
			return rc;
		}
		if (t + 1 < READ_TRIES) {
			sfpga_retries++;
		}
	}
	sfpga_noanswer++;   /* genuine 0xFF replies land here too; caller still sees the data */
	return rc;
}

int sfpga_burst(uint16_t addr, size_t n, bool hdr8)
{
	const uint8_t hdr[8] = { ST_BURST, 0x01, addr & 0xff, addr >> 8,
				 ST_BURST, 0x01, ST_BURST, 0x01 };

	return sfpga_xfer(hdr, hdr8 ? 8 : 6, n);
}

size_t sfpga_read_len(uint8_t reg)
{
	switch (reg) {
	case 0x00: return 1;
	case 0x05: return 8;
	case 0x0c: return 4;
	default:   return 2;   /* 01, 03 */
	}
}

int sfpga_status(uint8_t *st)
{
	int rc = sfpga_read(0x00, 1);

	*st = sfpga_rx[0];
	if (rc == 0) {
		diag_fpga_status_set(*st);
	}
	return rc;
}

/* Coil write cfg, RELAY_MS, held write cfg & 0xf6, RELAY_MS (stock relay double-write); ch 0-based. */
int stock_fpga_afe_set(unsigned int ch, uint8_t cfg)
{
	const uint8_t held = cfg & 0xf6;

	if (ch > 1) {
		return -EINVAL;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_write(ch, &cfg, 1);

	k_msleep(RELAY_MS);
	rc = rc ?: sfpga_write(ch, &held, 1);
	k_msleep(RELAY_MS);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

int stock_fpga_afe_hold(unsigned int ch, uint8_t cfg)
{
	const uint8_t held = cfg & 0xf6;

	if (ch > 1) {
		return -EINVAL;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_write(ch, &held, 1);

	k_mutex_unlock(&sfpga_lock);
	return rc;
}

static bool shadow_is(uint8_t reg, uint32_t want);

int stock_fpga_offset_set(unsigned int ch, uint16_t code)
{
	const uint8_t v[2] = { code, code >> 8 };
	int rc = 0;

	if (ch > 1) {
		return -EINVAL;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	if (!shadow_is(0x0a + 2 * ch, code)) {
		rc = sfpga_write(0x0a + 2 * ch, v, 2);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* 1-based channel wrapper (relay test screen). */
int stock_fpga_afe_write(unsigned int ch, uint8_t cfg)
{
	return (ch < 1 || ch > 2) ? -EINVAL : stock_fpga_afe_set(ch - 1, cfg);
}

int stock_fpga_ident(uint8_t id[8])
{
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_read(0x05, 8);

	memcpy(id, sfpga_rx, 8);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* Stock waits 10 ms after the REG02 b6 clear; -10 % = 9 ms (#312 gap 7). */
#define AWG_OFF_WAIT_MS 9

int stock_fpga_awg_present(void)
{
	uint8_t st = 0xFF;
	uint32_t r02 = 0;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	/* stock: AWG off (REG02 b6 = 0) before reading b6, else a running AWG reads as absent (#312 gap 7) */
	stock_fpga_shadow(0x02, &r02);
	const uint8_t off = r02 & ~BIT(6);
	int rc = sfpga_write(0x02, &off, 1);

	if (rc == 0) {
		k_msleep(AWG_OFF_WAIT_MS);
	}
	rc = rc ?: sfpga_status(&st);

	k_mutex_unlock(&sfpga_lock);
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

int stock_fpga_arm(void) { return sfpga_arm_val; }

void stock_fpga_forget(void)
{
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	s_shadow_valid = 0;
	sfpga_arm_val = -1;
	k_mutex_unlock(&sfpga_lock);
}

int stock_fpga_afe_coil(unsigned int ch) { return ch < 2 ? s_afe_coil[ch] : 0; }

/* Three short reads; a shell command holding the lock (cap waits) must not stall the UI. */
#define LIVE_LOCK_MS 5

int stock_fpga_live(struct stock_live *l)
{
	if (k_mutex_lock(&sfpga_lock, K_MSEC(LIVE_LOCK_MS)) != 0) {
		return -EBUSY;
	}
	int rc = sfpga_status(&l->status);

	rc = rc ?: sfpga_read(0x01, 2);
	l->reg01 = sfpga_rx[0] | (sfpga_rx[1] << 8);
	rc = rc ?: sfpga_read(0x03, 2);
	l->reg03 = sfpga_rx[0] | (sfpga_rx[1] << 8);
	k_mutex_unlock(&sfpga_lock);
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

#define ARM_SETTLE_MS STOCK_FPGA_ARM_SETTLE_MS
#define REG0E_BOTH    0x0c   /* bit2 CH1 on, bit3 CH2 on: ring is CH1/CH2 byte pairs */
#define REG02_TRIG_CH1     0x01
#define REG02_TRIG_INHIBIT 0x02   /* awto-2000#314 */
#define REG02_EDGE_SHIFT   3
#define REG02_EDGE         (0x03 << REG02_EDGE_SHIFT)

static uint8_t reg02_trig(uint32_t r02, const struct stock_cap *c)
{
	return (r02 & ~(REG02_TRIG_CH1 | REG02_TRIG_INHIBIT | REG02_EDGE)) | (c->src ? 0 : REG02_TRIG_CH1) |
	       (c->inhibit ? REG02_TRIG_INHIBIT : 0) | ((c->edge << REG02_EDGE_SHIFT) & REG02_EDGE);
}


#define CAPLOG_N 32
static struct caplog_ent s_caplog[CAPLOG_N];
static unsigned int s_caplog_n;

void stock_fpga_caplog_mark(char kind, uint16_t trig, uint16_t end)
{
	s_caplog[s_caplog_n++ % CAPLOG_N] = (struct caplog_ent){ .ms = k_uptime_get(), .kind = kind, .trig = trig, .end = end };
}

/* Last CAPLOG_N config / arm / done / read events, newest last (shell `stock caplog`, awto-2000#320). */
unsigned int stock_fpga_caplog(unsigned int i, struct caplog_ent *e)
{
	const unsigned int n = MIN(s_caplog_n, CAPLOG_N);

	if (i >= n) {
		return 0;
	}
	*e = s_caplog[(s_caplog_n - n + i) % CAPLOG_N];
	return n;
}

/* Writes only the registers whose last value differs; a new arm pre-divider rewrites everything
 * after it (the divider restart is assumed to clear them), as stock does. */
int stock_fpga_cap_config(const struct stock_cap *c)
{
	const uint8_t div4[4] = { c->div, c->div >> 8, c->div >> 16, c->div >> 24 };
	const uint8_t pre[2] = { c->pre, c->pre >> 8 };
	const uint8_t post[2] = { c->post, c->post >> 8 };
	const uint8_t arm[3] = { ST_CTRL, 0x07, c->arm };
	const uint8_t both = c->mode ?: REG0E_BOTH;
	const uint8_t off0[2] = { c->off[0], c->off[0] >> 8 };
	const uint8_t off1[2] = { c->off[1], c->off[1] >> 8 };
	const uint32_t band = c->band[0] | c->band[1] << 8 | c->band[2] << 16;
	uint32_t r02 = 0;
	int rc = 0;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	stock_fpga_shadow(0x02, &r02);
	const uint8_t trig = reg02_trig(r02, c);
	const bool full = sfpga_arm_val != c->arm;

	s_caplog[s_caplog_n++ % CAPLOG_N] = (struct caplog_ent){
		.ms = k_uptime_get(), .band = band, .r02 = trig, .mode = both, .full = full, .kind = 'c',
		.wrote = (shadow_is(0x02, trig) ? 0 : 1) | (shadow_is(0x03, band) ? 0 : 2),
	};
	rc = shadow_is(0x0a, c->off[0]) ? 0 : sfpga_write(0x0a, off0, 2);
	rc = rc ?: shadow_is(0x0c, c->off[1]) ? 0 : sfpga_write(0x0c, off1, 2);
	rc = rc ?: shadow_is(0x02, trig) ? 0 : sfpga_write(0x02, &trig, 1);
	rc = rc ?: shadow_is(0x03, band) ? 0 : sfpga_write(0x03, c->band, 3);
	if (rc == 0 && full) {
		rc = sfpga_xfer(arm, sizeof(arm), 0);
		if (rc == 0) {
			sfpga_arm_val = c->arm;
			k_msleep(ARM_SETTLE_MS);
		}
	}
	rc = rc ?: (!full && shadow_is(0x0f, c->div)) ? 0 : sfpga_write(0x0f, div4, 4);
	rc = rc ?: (!full && shadow_is(0x0e, both)) ? 0 : sfpga_write(0x0e, &both, 1);
	rc = rc ?: (!full && shadow_is(0x06, c->pre)) ? 0 : sfpga_write(0x06, pre, 2);
	rc = rc ?: (!full && shadow_is(0x08, c->post)) ? 0 : sfpga_write(0x08, post, 2);
	k_mutex_unlock(&sfpga_lock);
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
	return sfpga_arm_val == c->arm && shadow_is(0x02, reg02_trig(r02, c)) && shadow_is(0x0f, c->div) &&
	       shadow_is(0x03, c->band[0] | c->band[1] << 8 | c->band[2] << 16) &&
	       shadow_is(0x0e, c->mode ?: REG0E_BOTH) && shadow_is(0x0a, c->off[0]) &&
	       shadow_is(0x0c, c->off[1]) && shadow_is(0x06, c->pre) && shadow_is(0x08, c->post);
}

int stock_fpga_cap_arm(bool auto_sweep)
{
	const uint8_t edge = auto_sweep ? 0x01 : 0x00;   /* bit0 = AUTO sweep: completes without a trigger; 0 = NORMAL (awto-2000#276) */

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_write(0x17, &edge, 1);

	stock_fpga_caplog_mark('a', 0, 0);

	k_mutex_unlock(&sfpga_lock);
	return rc;
}

int stock_fpga_cap_poll(uint16_t *trig, uint16_t *end, bool *trigd)
{
	uint8_t st;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = sfpga_status(&st);

	if (rc == 0 && st == 0xff) {
		rc = -EIO;
	} else if (rc == 0 && !(st & ST_DONE)) {
		rc = -EAGAIN;
	}
	*trigd = rc == 0 && (st & ST_TRIGD);
	rc = rc ?: sfpga_read(0x01, 2);
	*trig = (sfpga_rx[0] | (sfpga_rx[1] << 8)) * 2;
	rc = rc ?: sfpga_read(0x03, 2);
	*end = (sfpga_rx[0] | (sfpga_rx[1] << 8)) * 2;
	if (rc == 0) {
		stock_fpga_caplog_mark('d', *trig, *end);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* One burst of n bytes at 'addr' into ch1/ch2 from pair index 'at'; retries an all-0xFF reply. */
static int read_part(uint16_t addr, size_t n, uint8_t *ch1, uint8_t *ch2, size_t at)
{
	int rc = 0;

	for (int t = 0; t < READ_TRIES; t++) {
		rc = sfpga_burst(addr, n, false);
		if (rc || !all_ff(n)) {
			break;
		}
	}
	for (size_t i = 0; rc == 0 && i < n / 2; i++) {
		ch1[at + i] = sfpga_rx[2 * i];
		ch2[at + i] = sfpga_rx[2 * i + 1];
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
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = read_part(start, head, ch1, ch2, 0);

	if (rc == 0 && head < n) {
		rc = read_part(0, n - head, ch1, ch2, head / 2);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

int stock_fpga_cap_read_one(uint16_t start, uint8_t *out, size_t n)
{
	/* burst start and length are even (stock 8-byte header shifts odd): read the enclosing even span */
	static uint8_t tmp[MAX_RX];   /* under sfpga_lock */
	const size_t skip = start & 1;
	const uint16_t s0 = start - skip;
	const size_t len = (skip + n + 1) & ~(size_t)1;
	size_t head = MIN(len, STOCK_RING - s0);

	if (len > MAX_RX || start >= STOCK_RING) {
		return -EINVAL;
	}
	k_mutex_lock(&sfpga_lock, K_FOREVER);
	int rc = 0;
	size_t got = 0;

	for (int t = 0; t < READ_TRIES; t++) {
		rc = sfpga_burst(s0, head, false);
		if (rc || !all_ff(head)) {
			break;
		}
	}
	if (rc == 0) {
		memcpy(tmp, sfpga_rx, head);
		got = head;
	}
	if (rc == 0 && head < len) {
		for (int t = 0; t < READ_TRIES; t++) {
			rc = sfpga_burst(0, len - head, false);
			if (rc || !all_ff(len - head)) {
				break;
			}
		}
		if (rc == 0) {
			memcpy(tmp + head, sfpga_rx, len - head);
			got = len;
		}
	}
	if (rc == 0 && got == len) {
		memcpy(out, tmp + skip, n);
	}
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

/* Stock fw_awg_mode_enable order: REG1c amp, REG1e offset, REG18 DDS word, table, REG02 bit6.
 * Off: REG1c 0 and REG02 bit6 cleared. A table change mutes REG1c while the table loads. */
int stock_fpga_awg_set(const struct stock_awg *a)
{
	static uint8_t buf[2 + 2 * AWG_PTS];
	const uint16_t amp = a->on ? a->amp : 0;
	const uint8_t amp_le[2] = { amp, amp >> 8 };
	const uint8_t mute[2] = { 0, 0 };
	const uint8_t off_le[2] = { a->off, a->off >> 8 };
	const uint32_t word = a2k_awg_dds_word(a->hz);
	const uint8_t freq_le[4] = { word, word >> 8, word >> 16, word >> 24 };
	const bool table = a->on && a->load_table && a->sample;
	uint32_t r02 = 0;

	k_mutex_lock(&sfpga_lock, K_FOREVER);
	stock_fpga_shadow(0x02, &r02);
	const uint8_t en = a->on ? (r02 | 0x40) : (r02 & ~0x40u);
	int rc = sfpga_write(0x1c, table ? mute : amp_le, 2);

	rc = rc ?: sfpga_write(0x1e, off_le, 2);
	if (a->on) {
		rc = rc ?: sfpga_write(0x18, freq_le, 4);
	}
	if (table) {
		buf[0] = ST_AWG;
		buf[1] = 0x00;
		for (unsigned i = 0; i < AWG_PTS; i++) {
			const int16_t v = -a->sample(a->ctx, i);

			buf[2 + 2 * i] = (uint16_t)v >> 8;
			buf[3 + 2 * i] = v & 0xff;
		}
		rc = rc ?: sfpga_xfer(buf, sizeof(buf), 0);
		/* the frame after a table write lands in table word 0 unless it is 1-3 bytes (awto-2000#312) */
		rc = rc ?: sfpga_xfer(mute, 1, 0);
		rc = rc ?: sfpga_write(0x1c, amp_le, 2);
	}
	rc = rc ?: sfpga_write(0x02, &en, 1);
	k_mutex_unlock(&sfpga_lock);
	return rc;
}

static int16_t sine_sample(void *ctx, unsigned i)
{
	return a2k_awg_sample(ctx, i);
}

/* Raw-word sine for the shell: hz 0 = output off. */
int stock_fpga_awg(uint16_t amp, uint16_t off, uint32_t hz)
{
	static const struct a2k_awg_shape sine = { .type = A2K_AWG_SINE };
	const struct stock_awg a = {
		.amp = amp, .off = off, .hz = hz, .on = hz != 0, .load_table = true,
		.sample = sine_sample, .ctx = (void *)&sine,
	};

	return stock_fpga_awg_set(&a);
}
