/* aw2_gateware SPI-v2 link: capture and init/status. Transport: fpga_frame.c. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_FPGA)

#include <errno.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include "a2k_board/drv.h"
#include "a2k_board/fpga_diag.h"
#include "fpga_priv.h"
#include "a2k_board/machxo2_sspi.h"
#ifdef CONFIG_AW2_UFM
#include "a2k_board/persist.h"
#endif

LOG_MODULE_REGISTER(a2k_fpga, LOG_LEVEL_INF);

/* Minimum STATUS polls before giving up on a freeze; fpga_capture() also waits the window time. */
#define CAPTURE_POLLS 16

#define POST_LOAD_LIMIT_MS 22

static a2k_drv_t s_status = { .name = "fpga" };
static uint8_t s_last_status;
static uint8_t s_ver;   /* FPGA_REG_VER at the last probe */
static bool s_tab_ok;   /* AWG table in the FPGA holds the codes for s_tab_amp / s_tab_off */
static uint16_t s_tab_amp, s_tab_off;

static int fpga_probe(bool quiet);

void fpga_set_efb_framing(bool efb)
{
	k_mutex_lock(&fpga_lock, K_FOREVER);   /* acq thread reads fpga_efb under this lock */
	fpga_efb = efb;
	fpga_cfg_reset();
	s_tab_ok = false;
	s_status.ok = false;   /* backend follows the loaded image: aw2 when it answers, else stock */
	k_mutex_unlock(&fpga_lock);
	if (!efb) {
		return;
	}
	/* Registers answer once the PLL locks: tLOCK max (DS-02056) x1.25. */
	const int64_t t0 = k_uptime_get();
	int rc;

	while ((rc = fpga_probe(true)) != 0 && k_uptime_get() - t0 < POST_LOAD_LIMIT_MS) {
		k_msleep(1);
	}
	if (rc) {
		LOG_ERR("fpga: aw2 not answering %lld ms after load (limit %d ms), rc=%d",
			k_uptime_get() - t0, POST_LOAD_LIMIT_MS, rc);
	}
}

bool fpga_has_minmax(void)
{
	return s_status.ok && s_ver >= 2;
}

bool fpga_has_digital(void)
{
	return s_status.ok && s_ver >= 4;
}

bool fpga_has_dual(void)
{
	return s_status.ok && s_ver >= 8;
}

bool fpga_has_awg_pd(void)
{
	return s_status.ok && s_ver >= 10;
}

bool fpga_has_digcap(void)
{
	return s_status.ok && s_ver >= 9;
}

uint64_t fpga_dig_word_ns(const struct fpga_trigger *trig)
{
	const unsigned int n = fpga_has_digcap() ? CLAMP(trig->dig_cap, 1u, 4u) : 1u;

	return 8ull * (2048ull << (3u * n));   /* clock period 8 (ns), ring 2048 << 3n */
}

bool fpga_has_awg_table(void)
{
	return s_status.ok && s_ver >= 7;
}

int fpga_ident(char ident[FPGA_IDENT_LEN + 1], uint8_t *version)
{
	uint8_t id[FPGA_IDENT_LEN], ver = 0;
	int rc = fpga_read(FPGA_REG_IDENT, id, sizeof(id));

	rc = rc ?: fpga_read(FPGA_REG_VER, &ver, 1);
	if (rc) {
		return rc;
	}
	if (memcmp(id, "AW2G", FPGA_IDENT_LEN) != 0) {
		return -ENODEV;
	}
	memcpy(ident, id, FPGA_IDENT_LEN);
	ident[FPGA_IDENT_LEN] = '\0';
	*version = ver;
	return 0;
}

bool fpga_has_pre(void)
{
	return s_status.ok && s_ver >= 6;
}

int fpga_write_pre(const struct fpga_trigger *t)
{
	if (t->digital && fpga_has_digcap()) {   /* the digital word cap rides with the arm sequence of both capture paths */
		const uint8_t cap = CLAMP(t->dig_cap, 1u, 4u);
		const int rc = fpga_write(FPGA_REG_DIGCAP, &cap, 1);

		if (rc) {
			return rc;
		}
	}
	/* register = ring bytes before the trigger counts, post included */
	const uint16_t w = t->pre ? (uint16_t)(MIN(t->pre + t->post, FPGA_RING_DEPTH - 2) | FPGA_PRE_EN) : 0;
	const uint8_t b[2] = { w, w >> 8 };

	return fpga_has_pre() ? fpga_write(FPGA_REG_PRE, b, sizeof(b)) : 0;
}

uint16_t fpga_ring_depth(void)
{
	return s_status.ok && s_ver >= 5 ? FPGA_RING_DEPTH : FPGA_CAPTURE_DEPTH;
}

int fpga_ring_stream(uint16_t idx, size_t n, uint8_t *buf, fpga_chunk_fn fn, void *ctx)
{
	const uint16_t depth = fpga_ring_depth();
	int rc = 0;

	idx %= depth;
	while (rc == 0 && n) {
		const size_t m = MIN(n, (size_t)FPGA_MAX_BURST - (idx & (FPGA_MAX_BURST - 1)));

		rc = fpga_read(FPGA_CAPTURE_BASE + idx, buf, m);
		if (rc == 0) {
			fn(buf, m, ctx);
		}
		idx = (idx + m) % depth;
		n -= m;
	}
	return rc;
}

int fpga_ring_read(uint16_t idx, uint8_t *buf, size_t n)
{
	const uint16_t depth = fpga_ring_depth();
	int rc = 0;

	idx %= depth;
	while (rc == 0 && n) {
		const size_t m = MIN(n, (size_t)FPGA_MAX_BURST - (idx & (FPGA_MAX_BURST - 1)));

		rc = fpga_read(FPGA_CAPTURE_BASE + idx, buf, m);
		buf += m;
		idx = (idx + m) % depth;
		n -= m;
	}
	return rc;
}

static bool s_digital_wanted;

void fpga_set_digital(bool on)
{
	s_digital_wanted = on;
}

static bool s_il_off;

void fpga_set_il(bool on)
{
	s_il_off = !on;
}

bool fpga_il_enabled(void)
{
	return !s_il_off;
}

bool fpga_digital_wanted(void)
{
	return s_digital_wanted;
}

uint8_t fpga_last_status(void)
{
	return s_last_status;
}

int64_t fpga_capture_window_ms(const struct fpga_trigger *trig)
{
	/* Fill + post at 250 MSa/s >> decim, x1.25 (aggressive limit) + SPI poll overhead.
	 * Digital: a word ends at the latest after the cap (fpga_dig_word_ns); fill + post + the trigger word. */
	const uint32_t depth = fpga_ring_depth();
	const uint32_t fill = trig->pre && fpga_has_pre() ? trig->pre : depth;   /* bytes written before an edge counts */

	/* a cap above the default (slow timebases) sizes the fill from the pre-trigger bytes, else the whole ring as before */
	const int64_t dig_words = (trig->dig_cap > 1 && fpga_has_digcap() ? (int64_t)(fill + trig->post) : (int64_t)depth) / 2 + trig->post / 2 + 1;

	return trig->digital ?
		(dig_words * (int64_t)fpga_dig_word_ns(trig) * 5 / 4) / 1000000 + 2 :
		(((((uint32_t)fill + trig->post) << trig->decim) / 250u) * 5u / 4u) / 1000u + 2;
}

int fpga_capture(const struct fpga_trigger *trig, uint16_t *wp_trig)
{
	const uint8_t tcfg[] = { trig->edge, trig->level, trig->hyst };
	const uint8_t arm = 1;
	const uint8_t force = trig->force;
	const uint8_t decim = fpga_decim_byte(trig);
	uint8_t st = 0;
	int rc;
	const int64_t limit_ms = fpga_capture_window_ms(trig);
	const uint8_t post[2] = { trig->post, trig->post >> 8 };
	const size_t pn = s_ver >= 5 ? 2 : 1;
	const int64_t end = k_uptime_get() + limit_ms;

	rc = fpga_write(FPGA_REG_FORCE, &force, 1);
	rc = rc ?: fpga_write(FPGA_REG_TEDGE, tcfg, sizeof(tcfg));
	rc = rc ?: fpga_write(FPGA_REG_DECIM, &decim, 1);
	rc = rc ?: fpga_write(FPGA_REG_POSTDLY, post, pn);
	rc = rc ?: fpga_write_pre(trig);
	rc = rc ?: fpga_write(FPGA_REG_CTRL, &arm, 1);
	for (int i = 0; rc == 0 && (i < CAPTURE_POLLS || k_uptime_get() < end); i++) {
		rc = fpga_read(FPGA_REG_STATUS, &st, 1);
		if (rc == 0 && (st & FPGA_STATUS_FROZEN)) {
			uint8_t w[2] = { 0, 0 };

			rc = fpga_read(FPGA_REG_WPTRIG, w, pn);
			*wp_trig = w[0] | w[1] << 8;
			return rc;
		}
	}
	if (rc == 0) {
		LOG_WRN("fpga: capture not frozen, STATUS=0x%02x (bit0 armed, bit1 triggered, bit2 frozen)%s",
			st, trig->force ? "" : "; no edge crossed the level, try force");
		s_last_status = st;
		rc = -ETIMEDOUT;
	}
	return rc;
}

static int fpga_probe(bool quiet)
{
	uint8_t alive = 0;
	uint8_t st = 0;

	s_status.enabled = true;
	s_status.ok = false;
	if (!spi_is_ready_dt(&fpga_spi)) {
		LOG_ERR("fpga: SPI1 not ready");
		return -ENODEV;
	}
	int rc = fpga_read(FPGA_REG_UNMAPPED, &alive, 1);

	rc = rc ?: fpga_read(FPGA_REG_STATUS, &st, 1);
	if (rc || alive != FPGA_UNMAPPED_VALUE) {
		if (!quiet) {
			LOG_WRN("fpga: no aw2_gateware on SPI1 (rc=%d probe=0x%02x, want 0x%02x)",
				rc, alive, FPGA_UNMAPPED_VALUE);
		}
		return rc ? rc : -ENODEV;
	}
	s_ver = 0;
	(void)fpga_read(FPGA_REG_VER, &s_ver, 1);
	s_status.ok = true;
	LOG_INF("fpga: aw2_gateware alive on SPI1 (status=0x%02x, version %u)", st, s_ver);
	return 0;
}

int fpga_init(void)
{
#if defined(CONFIG_AW2_SSPI) || defined(CONFIG_AW2_UNIT_ID) || defined(CONFIG_AW2_FPGA_LOAD)
	uint32_t uc;

	/* Our scope image boots from config flash: the USERCODE says which runtime framing it needs (awto-2000#336) */
	k_mutex_lock(&mx2_sspi_lock, K_FOREVER);
	int uc_rc = mx2_sspi_op32(MX2_OP_USERCODE, &uc);

	k_mutex_unlock(&mx2_sspi_lock);
	if (!uc_rc && uc == MX2_USERCODE_AW2G) {
		fpga_set_efb_framing(true);
		return s_status.ok ? 0 : -ENODEV;
	}
#endif
	return fpga_probe(false);
}

int fpga_fast_set(uint8_t mask, bool on)
{
	uint8_t fast = 0;
	int rc = fpga_read(FPGA_REG_FAST, &fast, 1);
	const uint8_t want = on ? (fast | mask) : (fast & ~mask);

	return rc ?: want == fast ? 0 : fpga_write(FPGA_REG_FAST, &want, 1);
}

static atomic_t s_offset_gen[2];

uint32_t fpga_offset_gen(unsigned int ch)
{
	return ch > 1 ? 0 : (uint32_t)atomic_get(&s_offset_gen[ch]);
}

int fpga_offset_set(unsigned int ch, uint16_t word)
{
	if (ch > 1) {
		return -EINVAL;
	}
	atomic_inc(&s_offset_gen[ch]);
	const uint8_t w[2] = { word, word >> 8 };
	int rc = fpga_write(FPGA_REG_PWM1 + 2 * ch, w, sizeof(w));

	if (rc == 0 && ch == 1) {
		rc = fpga_fast_set(FPGA_FAST_OFF2, true);
	}
	return rc;
}

void fpga_awg_volts(int32_t peak_mv, int32_t off_mv, uint16_t *amp, uint16_t *off)
{
	float g = 1.0f, o_mv = 0.0f;

#ifdef CONFIG_AW2_UFM
	const struct persist_cal_awg *c = persist_cal_awg();

	if (c->valid && c->gain_q15) {   /* out = g * req + o: ask for (want - o) / g (awto-2000#246) */
		g = c->gain_q15 / 32768.0f;
		o_mv = c->offset_uv / 1000.0f;
	}
#endif
	float a = peak_mv / g / 1000.0f / 2.5f * 32767.0f;
	float o = 32767.0f - (off_mv - o_mv) / g / 1000.0f / 2.5f * 32767.0f;

	*amp = a < 0 ? 0 : a > 32767.0f ? 32767 : (uint16_t)a;   /* 1C is a signed word, as stock */
	*off = o < 0 ? 0 : o > 65535.0f ? 65535 : (uint16_t)o;
}

/* Output stage nonlinearity at the negative end: codes to subtract to stay on the line, 0 outside the table.
 * Raw curve and derivation: awto-2000#343. */
static const struct { uint16_t code; uint16_t sub; } s_neg_fix[] = {
	{ 3808, 0 }, { 3856, 1 }, { 3880, 5 }, { 3904, 12 }, { 3920, 15 }, { 3936, 8 }, { 3952, 0 },
};

static int32_t awg_neg_fix(int32_t c)
{
	for (size_t i = 1; i < ARRAY_SIZE(s_neg_fix); i++) {
		if (c <= s_neg_fix[i].code) {
			if (c < s_neg_fix[i - 1].code) {
				return c;
			}
			const int32_t x0 = s_neg_fix[i - 1].code, x1 = s_neg_fix[i].code;
			const int32_t y0 = s_neg_fix[i - 1].sub, y1 = s_neg_fix[i].sub;

			return c - (y0 + (y1 - y0) * (c - x0) / (x1 - x0));
		}
	}
	return c;
}

static uint16_t awg_code(int16_t smp, uint16_t amp, uint16_t off)
{
	const int32_t d = (int32_t)smp * amp;   /* |d| < 2^30 */
	const int32_t w = (int32_t)off - (d + (d < 0 ? -16383 : 16383)) / 32767;
	const int32_t c = awg_neg_fix((w + 8) >> 4);

	return c < 0 ? 0 : c > 4095 ? 4095 : (uint16_t)c;
}

int fpga_awg_table_part(unsigned int first, unsigned int count, int16_t (*get)(void *ctx, unsigned int i), void *ctx,
			uint16_t amp, uint16_t off)
{
	uint8_t *const page = &fpga_tx[HDR_LEN];   /* built in place under fpga_lock; the gateware address wraps inside a 256 B page */
	const uint8_t hold[4] = { 0 };
	int rc = 0;

	if (!fpga_has_awg_table()) {
		return -ENOTSUP;
	}
	if (first + count > FPGA_AWG_PTS) {
		return -EINVAL;
	}
	s_tab_ok = false;
	if (first == 0) {
		rc = fpga_write(FPGA_REG_AWG_FREQ, hold, sizeof(hold));
	}
	for (unsigned int done = 0; rc == 0 && done < count;) {
		const unsigned int idx = first + done;
		const unsigned int n = MIN(count - done, 128u - idx % 128u);

		k_mutex_lock(&fpga_lock, K_FOREVER);
		for (unsigned int i = 0; i < n; i++) {
			const uint16_t c = awg_code(get(ctx, done + i), amp, off);

			page[2 * i] = c;
			page[2 * i + 1] = c >> 8;
		}
		rc = fpga_write(FPGA_REG_AWG_TAB + idx * 2u, page, 2u * n);
		k_mutex_unlock(&fpga_lock);
		done += n;
	}
	return rc;
}

int fpga_awg_table(int16_t (*sample)(void *ctx, unsigned int i), void *ctx, uint16_t amp, uint16_t off, bool force)
{
	if (!fpga_has_awg_table()) {
		return -ENOTSUP;
	}
	if (!force && s_tab_ok && amp == s_tab_amp && off == s_tab_off) {
		return 0;
	}
	const int rc = fpga_awg_table_part(0, FPGA_AWG_PTS, sample, ctx, amp, off);

	s_tab_ok = rc == 0;
	s_tab_amp = amp;
	s_tab_off = off;
	return rc;
}

int fpga_awg_set(uint32_t hz, bool pin60, unsigned int p61)
{
	if (fpga_diag_active()) {   /* the Test & Diag image owns 0x1E20.. */
		return -EBUSY;
	}
	if (hz > 62500000u) {
		return -EINVAL;
	}
	const uint32_t w = (uint32_t)(((uint64_t)hz << 32) / 125000000u);
	const uint8_t freq[4] = { w, w >> 8, w >> 16, w >> 24 };
	const uint8_t ctrl = (hz ? BIT(0) : 0) | (pin60 ? BIT(3) : 0) | ((p61 & 3u) << 4);
	int rc = fpga_write(FPGA_REG_AWG_FREQ, freq, sizeof(freq));

	return rc ?: fpga_write(FPGA_REG_AWG_CTRL, &ctrl, 1);
}

const a2k_drv_t *fpga_status(void) { return &s_status; }

#endif /* CONFIG_AW2_FPGA */
