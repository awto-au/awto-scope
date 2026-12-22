/* MachXO2 SRAM loader over SSPI (TN-02155 s9.4); shell commands in machxo2_shell.c.
 * Only the const frames below can be sent: no CF/UFM/Feature Row write. Plan: awto-2000#257. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/sys/crc.h>
#include "a2k_board/fpga_image.h"
#include "mx2_load_priv.h"
#include "machxo2_priv.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/fpga.h"

#ifdef MX2_LOAD_ACTIVE

LOG_MODULE_REGISTER(a2k_xo2load, LOG_LEVEL_INF);

#define s_lock mx2_sspi_lock   /* one SSPI owner for UFM, cfg and load */

/* Opcode whitelist: the only frames this file can put on the wire (TN-02155 Table 9.3). */
#define OP_OK(o, b1, b2, b3)                                                                   \
	((o) == 0x79 || ((o) == 0xC6 && ((b1) == 0x00 || (b1) == 0x08) && !(b2) && !(b3)) ||   \
	 ((o) == 0x0E && (b1) == 0x01 && !(b2) && !(b3)) || (o) == 0x3C || (o) == 0x7A ||      \
	 (o) == 0xC0 || (o) == 0xE0 || (o) == 0x19 || (o) == 0x26 || (o) == 0xFF)

/* name, bytes sent, op, b1, b2, b3 */
#define FRAMES(X)                                                                              \
	X(REFRESH,        3, 0x79, 0x00, 0x00, 0x00)  /* IEEE 1532 REFRESH, reload from CF */  \
	X(ENABLE_OFFLINE, 4, 0xC6, 0x00, 0x00, 0x00)                                           \
	X(ENABLE_TRANSP,  4, 0xC6, 0x08, 0x00, 0x00)                                           \
	X(ERASE_SRAM,     4, 0x0E, 0x01, 0x00, 0x00)  /* mask 01 = SRAM only */               \
	X(STATUS,         4, 0x3C, 0x00, 0x00, 0x00)                                           \
	X(BURST,          4, 0x7A, 0x00, 0x00, 0x00)  /* LSC_BITSTREAM_BURST */                \
	X(USERCODE,       4, 0xC0, 0x00, 0x00, 0x00)                                           \
	X(IDCODE,         4, 0xE0, 0x00, 0x00, 0x00)                                           \
	X(TRACEID,        4, 0x19, 0x00, 0x00, 0x00)  /* read only */                         \
	X(DISABLE,        3, 0x26, 0x00, 0x00, 0x00)                                           \
	X(NOOP,           4, 0xFF, 0xFF, 0xFF, 0xFF)

#define X_ENUM(n, l, o, a, b, c) F_##n,
enum frame_id { FRAMES(X_ENUM) F_COUNT };

struct frame {
	uint8_t len;
	uint8_t b[4];
};
#define X_TAB(n, l, o, a, b, c) [F_##n] = { l, { o, a, b, c } },
static const struct frame s_frames[F_COUNT] = { FRAMES(X_TAB) };
#define X_CHK(n, l, o, a, b, c) BUILD_ASSERT(OP_OK(o, a, b, c), "opcode not whitelisted: " #n);
FRAMES(X_CHK)

#define ST_ERASE_MASK (ST_DONE | ST_BUSY | ST_FAIL)   /* TN-02155 s9.4: expect all 0 */
#define IDCODE_1200 0x012BA043U
#define AW2G_USERCODE MX2_USERCODE_AW2G

/* Waits. Sources: TN-02155 s9.4 flow chart (wait after ISC_ERASE), TN-02155 ISC_ENABLE
 * (as ufm.c), DS-02056 Table 3.33 tREFRESH MachXO2-1200 typ. Delay = source less the delay margin;
 * limit = 1.25 x source, measured from the end of the command. Expiry: log op, limit, elapsed. */
#define ENABLE_WAIT_US   4
#define ENABLE_POLLS     8
#define ERASE_WAIT_US    180
#define ERASE_LIMIT_US   250
#define BURST_DONE_LIMIT_US 83   /* no spec figure: 1.25 x worst measured DONE, awto-2000#388 */
#define REFRESH_WAIT_US  1710
#define REFRESH_LIMIT_US 2375

/* One CS-framed transaction: whitelisted frame (transfer code: machxo2_sspi.c), then n bytes read. */
static int xfer(enum frame_id id, uint8_t *rd, size_t n)
{
	const struct frame *f = &s_frames[id];

	return mx2_sspi_xfer(f->b, f->len, rd, n);
}

static int read32(enum frame_id id, uint32_t *v)
{
	const struct frame *f = &s_frames[id];

	return mx2_sspi_read32(f->b, f->len, v);
}

static uint32_t last_wait_us;   /* elapsed at the last satisfied wait_status poll, for the load log */

static uint32_t us_since(uint32_t t0)
{
	return k_cyc_to_us_ceil32(k_cycle_get_32() - t0);
}

/* Poll STATUS until (st & mask) == want. Expiry is judged from the time sampled BEFORE each read, so a
 * preemption between read and check cannot fail a wait whose condition already holds. */
static int wait_status(const char *what, uint32_t mask, uint32_t want, uint32_t limit_us,
		       uint32_t t0, uint32_t *st_out)
{
	uint32_t st, el;

	for (;;) {
		el = us_since(t0);
		int rc = read32(F_STATUS, &st);

		if (rc) {
			return rc;
		}
		if ((st & mask) == want) {
			break;
		}
		if (el > limit_us) {
			LOG_ERR("%s: status 0x%08x want 0x%04x/mask 0x%04x after %u us, limit %u us",
				what, st, want, mask, el, limit_us);
			return -ETIMEDOUT;
		}
	}
	if (st_out) {
		*st_out = st;
	}
	last_wait_us = el;
	return 0;
}

int mx2_refresh_locked(const struct shell *sh)
{
#ifdef CONFIG_AW2_FPGA
	fpga_set_efb_framing(false);
#endif
	int rc = xfer(F_REFRESH, NULL, 0);
	uint32_t t0 = k_cycle_get_32(), st;

	if (rc) {
		return rc;
	}
	k_busy_wait(REFRESH_WAIT_US);
	rc = wait_status("refresh DONE", ST_DONE | ST_FAIL, ST_DONE, REFRESH_LIMIT_US, t0, &st);
	if (!rc && sh) {
		shell_print(sh, "fpga: refresh done in %u us", us_since(t0));
	}
#ifdef CONFIG_AW2_FPGA
	uint32_t uc;

	if (!rc && !read32(F_USERCODE, &uc)) {
		fpga_set_efb_framing(uc == AW2G_USERCODE);   /* the flash image decides the runtime link */
	}
#endif
	return rc;
}

void mx2_report_ids(const struct shell *sh)
{
	uint32_t id = 0, uc = 0, st = 0;

	read32(F_IDCODE, &id);
	read32(F_USERCODE, &uc);
	read32(F_STATUS, &st);
	SH_PRINT(sh, "IDCODE 0x%08x (LCMXO2-1200 = 0x%08x)  USERCODE 0x%08x  status 0x%08x",
		    id, IDCODE_1200, uc, st);
}

/* Failure path: REFRESH back to the CF image, then show who answers. */
__maybe_unused static void recover(const struct shell *sh)
{
	SH_ERR(sh, "fpga: load failed, sending REFRESH");
	if (mx2_refresh_locked(sh)) {
		SH_ERR(sh, "fpga: refresh did not reach DONE");
	}
	mx2_report_ids(sh);
}

/* Pads tri-state during config, so the 595s hold unknown bits: re-send the relay bytes (awto-2000#257).
 * USERCODE 0x41573200 = probe image (none), else aw2 gateware. */
#define UC_PROBE 0x41573200u

void mx2_afe_resend(const struct shell *sh)
{
	uint32_t uc = 0;

	if (!IS_ENABLED(CONFIG_AW2_FPGA) || read32(F_USERCODE, &uc) || uc == UC_PROBE || uc == 0) {
		return;
	}
	for (unsigned int ch = 0; ch < 2; ch++) {
		struct fpga_afe a;
		int rc;

		if (fpga_afe_get(ch, &a)) {
			a = FPGA_AFE_DEFAULT;
		}
		rc = fpga_afe_apply(ch, &a);
		SH_PRINT(sh, "fpga: AFE CH%u resend rc=%d", ch + 1, rc);
	}
}

#define INCBIN_IMAGE(sym, file) \
	__asm__(".section .rodata." #sym ",\"a\"\n.balign 4\n.global " #sym "\n" #sym ":\n.incbin \"" file "\"\n.previous\n")

#ifdef AW2_FPGA_IMAGE_FILE
INCBIN_IMAGE(aw2_fpga_image, AW2_FPGA_IMAGE_FILE);
extern const uint8_t aw2_fpga_image[];
#endif
/* Before the burst: IDCODE, REFRESH, ENABLE (offline), SRAM erase. Caller holds s_lock, parks acquisition, and
 * calls mx2_load_recover on failure. */
int mx2_load_prep(const struct shell *sh)
{
	uint32_t id = 0, st = 0, t0;
	int rc;

	if (read32(F_IDCODE, &id) || id != IDCODE_1200) {
		SH_ERR(sh, "fpga: IDCODE 0x%08x, want 0x%08x, nothing sent", id, IDCODE_1200);
		return -ENODEV;
	}
	/* TN-02155 Fig 9.3: REFRESH resets the device before ENABLE; skipped, a load over a running
	 * non-CF image ends with BSE CMD error and no DONE (awto-2000#388). A CF without image: no DONE, go on. */
	if (mx2_refresh_locked(NULL)) {
		LOG_WRN("load: no DONE after pre-load REFRESH (CF has no image?), continuing");
	}
	rc = xfer(F_ENABLE_OFFLINE, NULL, 0);
	if (rc) {
		return rc;
	}
	k_busy_wait(ENABLE_WAIT_US);
	for (int i = 0; i < ENABLE_POLLS; i++) {
		rc = read32(F_STATUS, &st);
		if (rc || (!(st & ST_BUSY) && (st & ST_ISC_EN))) {
			break;
		}
		rc = -ETIMEDOUT;
	}
	if (rc) {
		LOG_ERR("ISC_ENABLE: no ISC_EN/!BUSY after %d polls, status 0x%08x", ENABLE_POLLS, st);
		return rc;
	}
	rc = xfer(F_ERASE_SRAM, NULL, 0);
	if (rc) {
		return rc;
	}
	t0 = k_cycle_get_32();
	k_busy_wait(ERASE_WAIT_US);
	return wait_status("SRAM erase", ST_ERASE_MASK, 0, ERASE_LIMIT_US, t0, &st);
}

/* After the burst: DONE, USERCODE, ISC_DISABLE, runtime framing, front-end resend. t_all = k_cycle_get_32() at the start. */
int mx2_load_post(const struct shell *sh, uint32_t img_len, uint32_t burst_us, uint32_t t_all)
{
	uint32_t uc, st = 0, t0 = k_cycle_get_32();
	int rc = wait_status("config DONE", ST_DONE | ST_FAIL, ST_DONE, BURST_DONE_LIMIT_US, t0, &st);

	if (rc) {
		return rc;
	}
	const uint32_t done_us = last_wait_us;

	rc = read32(F_USERCODE, &uc);
	if (rc) {
		return rc;
	}
	if (CONFIG_AW2_FPGA_IMAGE_USERCODE && uc != CONFIG_AW2_FPGA_IMAGE_USERCODE) {
		LOG_ERR("USERCODE 0x%08x, want 0x%08x", uc, (uint32_t)CONFIG_AW2_FPGA_IMAGE_USERCODE);
		return -EBADMSG;
	}
	xfer(F_DISABLE, NULL, 0);
	xfer(F_NOOP, NULL, 0);
#ifdef CONFIG_AW2_FPGA
	fpga_set_efb_framing(uc == AW2G_USERCODE);
#endif
	SH_PRINT(sh, "fpga: loaded %u B, burst %u us, DONE +%u us, at SCK cfg %u Hz, total %u us, USERCODE 0x%08x status 0x%08x",
		    img_len, burst_us, done_us, (unsigned int)mx2_sspi_spec()->config.frequency, us_since(t_all), uc, st);
	mx2_afe_resend(sh);
	return 0;
}

/* The LSC_BITSTREAM_BURST command; the whole Diamond .bit follows in the same CS-low transaction. */
const uint8_t *mx2_burst_cmd(size_t *len)
{
	*len = s_frames[F_BURST].len;
	return s_frames[F_BURST].b;
}

void mx2_load_recover(void)
{
	recover(NULL);
}

/* Whole Diamond .bit (header included: a stripped stream aborts, awto-2000#257) -> SRAM; caller holds s_lock and parks acquisition. */
__maybe_unused static int load_image(const struct shell *sh, const uint8_t *img, uint32_t img_len, uint32_t img_crc)
{
	const uint32_t t_all = k_cycle_get_32();
	uint32_t t0;
	int rc;

	if (crc32_ieee(img, img_len) != img_crc) {
		SH_ERR(sh, "fpga: image CRC mismatch, nothing sent");
		return -EBADMSG;
	}
	rc = mx2_load_prep(sh);
	if (rc) {
		goto fail;
	}
	const struct spi_buf tb[2] = {
		{ .buf = (void *)s_frames[F_BURST].b, .len = s_frames[F_BURST].len },
		{ .buf = (void *)img, .len = img_len },
	};
	const struct spi_buf_set txs = { .buffers = tb, .count = 2 };
	struct burst_probe bp;

	burst_probe_start(&bp);
	t0 = k_cycle_get_32();
	rc = aw2_spi1_write(mx2_sspi_spec(), &txs);
	const uint32_t burst_us = us_since(t0);

	if (rc) {
		LOG_ERR("burst: spi error %d after %u us", rc, burst_us);
		goto fail;
	}
	rc = mx2_load_post(sh, img_len, burst_us, t_all);
	if (rc) {
		goto fail;
	}
	burst_probe_report(sh, &bp, img_len + s_frames[F_BURST].len, burst_us);
	return 0;
fail:
	recover(sh);
	return rc;
}

int mx2_load_sram(const struct shell *sh)
{
#ifndef AW2_FPGA_IMAGE_FILE
	shell_error(sh, "fpga: no image linked; build with -DAW2_FPGA_IMAGE_PATH=<Diamond .bit>");
	return -ENOENT;
#else
	return load_image(sh, aw2_fpga_image, AW2_FPGA_IMAGE_LEN, AW2_FPGA_IMAGE_CRC);
#endif
}

#ifdef CONFIG_AW2_DIAG_MODE
static bool s_diag;

bool fpga_diag_active(void)
{
	return s_diag;
}

int fpga_diag_enter(uint32_t *load_us)
{
	const uint32_t t0 = k_cycle_get_32();

	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_stream_load(FPGA_IMG_DIAG, &s_diag);

	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	if (load_us) {
		*load_us = us_since(t0);
	}
	return rc;
}

int fpga_diag_exit(uint32_t *back_us)
{
	const uint32_t t0 = k_cycle_get_32();

	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_refresh_locked(NULL);

	if (!rc) {
		mx2_afe_resend(NULL);
		s_diag = false;
	}
	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	if (back_us) {
		*back_us = us_since(t0);
	}
	return rc;
}
#endif

#ifdef CONFIG_AW2_CAN_MODE
static bool s_can;

bool fpga_can_active(void)
{
	return s_can;
}

int fpga_can_enter(uint32_t *load_us)
{
	const uint32_t t0 = k_cycle_get_32();

	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_stream_load(FPGA_IMG_CAN, &s_can);

	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	if (load_us) {
		*load_us = us_since(t0);
	}
	return rc;
}

int fpga_can_exit(uint32_t *back_us)
{
	const uint32_t t0 = k_cycle_get_32();

	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = mx2_refresh_locked(NULL);

	if (!rc) {
		mx2_afe_resend(NULL);
		s_can = false;
	}
	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	if (back_us) {
		*back_us = us_since(t0);
	}
	return rc;
}
#endif

#endif
