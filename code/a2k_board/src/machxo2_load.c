/* MachXO2 SRAM loader over SSPI (TN-02155 s9.4) + aw2 probe-image runtime SPI helper.
 * Only the const frames below can be sent: no CF/UFM/Feature Row write. Plan: awto-2000#257. */
#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <a2k_board/spi1.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/crc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <stm32_ll_spi.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>
#include "a2k/util/hexarg.h"
#include "a2k/util/img_upload.h"
#include "a2k_board/fpga_image.h"
#include "a2k_board/machxo2_sspi.h"
#include "a2k_board/fpga.h"
#ifdef CONFIG_AW2_FPGA
#include "fpga_priv.h"
/* Capture traffic waits while the FPGA reconfigures (and the framing switches). */
#define PARK_ACQ()   k_mutex_lock(&fpga_lock, K_FOREVER)
#define UNPARK_ACQ() k_mutex_unlock(&fpga_lock)
#else
#define PARK_ACQ()
#define UNPARK_ACQ()
#endif

/* sh == NULL: the Diag screen loads the image, messages go to the log. */
#define SH_PRINT(sh, ...) do { if (sh) { shell_print(sh, __VA_ARGS__); } else { LOG_INF(__VA_ARGS__); } } while (0)
#define SH_ERR(sh, ...)   do { if (sh) { shell_error(sh, __VA_ARGS__); } else { LOG_ERR(__VA_ARGS__); } } while (0)

#define SSPI_NODE  DT_NODELABEL(machxo2_sspi)
#define PROBE_NODE DT_NODELABEL(fpga_spi)
#if DT_NODE_HAS_STATUS(SSPI_NODE, okay) && DT_NODE_HAS_STATUS(PROBE_NODE, okay) && \
	defined(CONFIG_AW2_FPGA_LOAD)

LOG_MODULE_REGISTER(a2k_xo2load, LOG_LEVEL_INF);

/* Runtime link (CS = PA4, pin 27 of the FPGA), same device as fpga.c */
static const struct spi_dt_spec s_rt = SPI_DT_SPEC_GET(
	PROBE_NODE, SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB);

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

#define ST_DONE   BIT(8)
#define ST_ISC_EN BIT(9)
#define ST_BUSY   BIT(12)
#define ST_FAIL   BIT(13)
#define ST_ERASE_MASK (ST_DONE | ST_BUSY | ST_FAIL)   /* TN-02155 s9.4: expect all 0 */

#define IDCODE_1200 0x012BA043U
#define AW2G_USERCODE MX2_USERCODE_AW2G

/* Waits. Sources: TN-02155 s9.4 flow chart (Wait 200 us after ISC_ERASE), TN-02155 ISC_ENABLE
 * 5 us (as ufm.c), DS-02056 Table 3.33 tREFRESH MachXO2-1200 1.9 ms typ. Delay = source -10 %;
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

/* Burst timing split (awto-2000#257): wire time from the SPI prescaler actually programmed vs the
 * time the loader thread ran, the CPU was idle, and everything else (other threads, ISRs, SPI lock). */
struct burst_probe {
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_t me, all;
#endif
};

__maybe_unused static void burst_probe_start(struct burst_probe *bp)
{
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_get(k_current_get(), &bp->me);
	k_thread_runtime_stats_all_get(&bp->all);
#else
	ARG_UNUSED(bp);
#endif
}

__maybe_unused static void burst_probe_report(const struct shell *sh, const struct burst_probe *bp,
			       uint32_t bytes, uint32_t burst_us)
{
	static const struct stm32_pclken pclk = STM32_CLOCK_INFO(0, DT_NODELABEL(spi1));
	if (!sh) {
		return;
	}
	SPI_TypeDef *spi = (SPI_TypeDef *)DT_REG_ADDR(DT_NODELABEL(spi1));
	uint32_t apb = 0, div = 2U << ((spi->CR1 & SPI_CR1_BR_Msk) >> SPI_CR1_BR_Pos);
	uint32_t wire_us;

	(void)clock_control_get_rate(DEVICE_DT_GET(DT_NODELABEL(rcc)), (clock_control_subsys_t)&pclk, &apb);
	wire_us = apb ? (uint32_t)(((uint64_t)bytes * 8 * div * 1000000ULL) / apb) : 0;
	shell_print(sh, "fpga: burst spi1 %u Hz (APB %u / %u, dma %s), wire %u us, measured %u us, prio %d",
		    apb / div, apb, div, IS_ENABLED(CONFIG_SPI_STM32_DMA) ? "cfg" : "off", wire_us, burst_us,
		    k_thread_priority_get(k_current_get()));
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_t me, all;

	k_thread_runtime_stats_get(k_current_get(), &me);
	k_thread_runtime_stats_all_get(&all);
	uint32_t own = k_cyc_to_us_ceil32(me.execution_cycles - bp->me.execution_cycles);
	uint32_t idle = k_cyc_to_us_ceil32(all.idle_cycles - bp->all.idle_cycles);

	shell_print(sh, "fpga: burst own cpu %u us, idle %u us, other threads/ISR/lock wait %u us",
		    own, idle, burst_us > own + idle ? burst_us - own - idle : 0);
#else
	ARG_UNUSED(bp);
#endif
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

static int refresh_locked(const struct shell *sh)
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

static void report_ids(const struct shell *sh)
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
	if (refresh_locked(sh)) {
		SH_ERR(sh, "fpga: refresh did not reach DONE");
	}
	report_ids(sh);
}

/* Pads tri-state during config, so the 595s hold unknown bits: re-send the relay bytes (awto-2000#257).
 * USERCODE 0x41573200 = probe image (none), else aw2 gateware. */
#define UC_PROBE 0x41573200u

static void afe_resend(const struct shell *sh)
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

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	uint32_t id, uc, st;
	uint8_t tr[8];

	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = read32(F_IDCODE, &id) || read32(F_USERCODE, &uc) || xfer(F_TRACEID, tr, 8) ||
		 read32(F_STATUS, &st);

	k_mutex_unlock(&s_lock);
	if (rc) {
		shell_error(sh, "fpga: spi error");
		return -EIO;
	}
	shell_print(sh, "IDCODE 0x%08x (LCMXO2-1200 = 0x%08x)  USERCODE 0x%08x", id, IDCODE_1200, uc);
	shell_print(sh, "TraceID %02x%02x%02x%02x%02x%02x%02x%02x  status 0x%08x",
		    tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7], st);
	shell_print(sh, "  DONE=%d ISC=%d BUSY=%d FAIL=%d", !!(st & ST_DONE), !!(st & ST_ISC_EN),
		    !!(st & ST_BUSY), !!(st & ST_FAIL));
	return 0;
}

static int cmd_refresh(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = refresh_locked(sh);

	if (rc) {
		shell_error(sh, "fpga: refresh failed (%d)", rc);
	} else {
		afe_resend(sh);
	}
	report_ids(sh);
	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
	return rc;
}

#define INCBIN_IMAGE(sym, file) \
	__asm__(".section .rodata." #sym ",\"a\"\n.balign 4\n.global " #sym "\n" #sym ":\n.incbin \"" file "\"\n.previous\n")

#ifdef AW2_FPGA_IMAGE_FILE
INCBIN_IMAGE(aw2_fpga_image, AW2_FPGA_IMAGE_FILE);
extern const uint8_t aw2_fpga_image[];
#endif
#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)
static int load_image(const struct shell *sh, const uint8_t *img, uint32_t img_len, uint32_t img_crc);

/* Diag / CAN images are uploaded by the host (fpga_image.h); one buffer, the last upload wins. */
static uint8_t s_img_buf[CONFIG_AW2_FPGA_IMG_BUF];
static struct a2k_img s_img = { .buf = s_img_buf, .cap = sizeof(s_img_buf) };

static uint32_t img_crc(const uint8_t *d, size_t n)
{
	return crc32_ieee(d, n);
}

int fpga_img_begin(uint8_t kind, uint32_t len, uint32_t crc)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = a2k_img_begin(&s_img, kind, len, crc);

	k_mutex_unlock(&s_lock);
	return rc;
}

int fpga_img_put(const uint8_t *d, size_t n)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = a2k_img_put(&s_img, d, n);

	k_mutex_unlock(&s_lock);
	return rc;
}

int fpga_img_end(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = a2k_img_end(&s_img, img_crc);

	k_mutex_unlock(&s_lock);
	return rc;
}

bool fpga_img_info(uint8_t kind, uint32_t *len, uint32_t *crc)
{
	uint32_t l, c;

	k_mutex_lock(&s_lock, K_FOREVER);
	const bool ok = a2k_img_get(&s_img, kind, &l, &c) != NULL;

	k_mutex_unlock(&s_lock);
	if (ok && len) {
		*len = l;
	}
	if (ok && crc) {
		*crc = c;
	}
	return ok;
}

/* Caller holds s_lock. -ENOEXEC: no uploaded image of this kind, the FPGA is untouched. */
static int load_uploaded(uint8_t kind)
{
	uint32_t len, crc;
	const uint8_t *img = a2k_img_get(&s_img, kind, &len, &crc);

	return img ? load_image(NULL, img, len, crc) : -ENOEXEC;
}
#endif

/* Whole Diamond .bit (header included: a stripped stream aborts, awto-2000#257) -> SRAM; caller holds s_lock and parks acquisition. */
__maybe_unused static int load_image(const struct shell *sh, const uint8_t *img, uint32_t img_len, uint32_t img_crc)
{
	const uint32_t t_all = k_cycle_get_32();
	uint32_t id = 0, uc, st = 0, t0;
	int rc;

	if (crc32_ieee(img, img_len) != img_crc) {
		SH_ERR(sh, "fpga: image CRC mismatch, nothing sent");
		return -EBADMSG;
	}
	if (read32(F_IDCODE, &id) || id != IDCODE_1200) {
		SH_ERR(sh, "fpga: IDCODE 0x%08x, want 0x%08x, nothing sent", id, IDCODE_1200);
		return -ENODEV;
	}
	/* TN-02155 Fig 9.3: REFRESH resets the device before ENABLE; skipped, a load over a running
	 * non-CF image ends with BSE CMD error and no DONE (awto-2000#388). A CF without image: no DONE, go on. */
	if (refresh_locked(NULL)) {
		LOG_WRN("load: no DONE after pre-load REFRESH (CF has no image?), continuing");
	}
	rc = xfer(F_ENABLE_OFFLINE, NULL, 0);
	if (rc) {
		goto fail;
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
		goto fail;
	}
	rc = xfer(F_ERASE_SRAM, NULL, 0);
	if (rc) {
		goto fail;
	}
	t0 = k_cycle_get_32();
	k_busy_wait(ERASE_WAIT_US);
	rc = wait_status("SRAM erase", ST_ERASE_MASK, 0, ERASE_LIMIT_US, t0, &st);
	if (rc) {
		goto fail;
	}
	/* LSC_BITSTREAM_BURST + whole Diamond .bit (header included: stripped stream aborts, awto-2000#257) */
	const struct spi_buf tb[2] = {
		{ .buf = (void *)s_frames[F_BURST].b, .len = s_frames[F_BURST].len },
		{ .buf = (void *)img, .len = img_len },
	};
	const struct spi_buf_set txs = { .buffers = tb, .count = 2 };

	struct burst_probe bp;

	burst_probe_start(&bp);
	t0 = k_cycle_get_32();
	rc = aw2_spi1_write(mx2_sspi_spec(), &txs);
	uint32_t burst_us = us_since(t0);

	if (rc) {
		LOG_ERR("burst: spi error %d after %u us", rc, burst_us);
		goto fail;
	}
	t0 = k_cycle_get_32();
	rc = wait_status("config DONE", ST_DONE | ST_FAIL, ST_DONE, BURST_DONE_LIMIT_US, t0, &st);
	if (rc) {
		goto fail;
	}
	const uint32_t done_us = last_wait_us;

	rc = read32(F_USERCODE, &uc);
	if (rc) {
		goto fail;
	}
	if (CONFIG_AW2_FPGA_IMAGE_USERCODE && uc != CONFIG_AW2_FPGA_IMAGE_USERCODE) {
		LOG_ERR("USERCODE 0x%08x, want 0x%08x", uc, (uint32_t)CONFIG_AW2_FPGA_IMAGE_USERCODE);
		rc = -EBADMSG;
		goto fail;
	}
	xfer(F_DISABLE, NULL, 0);
	xfer(F_NOOP, NULL, 0);
#ifdef CONFIG_AW2_FPGA
	fpga_set_efb_framing(uc == AW2G_USERCODE);
#endif
	SH_PRINT(sh, "fpga: loaded %u B, burst %u us, DONE +%u us, at SCK cfg %u Hz, total %u us, USERCODE 0x%08x status 0x%08x",
		    img_len, burst_us, done_us, (unsigned int)mx2_sspi_spec()->config.frequency, us_since(t_all), uc, st);
	burst_probe_report(sh, &bp, img_len + s_frames[F_BURST].len, burst_us);
	afe_resend(sh);
	return 0;
fail:
	recover(sh);
	return rc;
}

static int load_sram(const struct shell *sh)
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
	int rc = load_uploaded(FPGA_IMG_DIAG);

	s_diag = rc == 0;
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
	int rc = refresh_locked(NULL);

	if (!rc) {
		afe_resend(NULL);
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
	int rc = load_uploaded(FPGA_IMG_CAN);

	s_can = rc == 0;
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
	int rc = refresh_locked(NULL);

	if (!rc) {
		afe_resend(NULL);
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

static int cmd_load_sram(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2 || strcmp(argv[argc - 1], "--yes")) {
		shell_error(sh, "refused: this reconfigures the FPGA SRAM (V07 is lost until refresh); add --yes");
		return -EPERM;
	}
	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	int rc = load_sram(sh);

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
#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE)
static int img_kind(const char *n)
{
	return !strcmp(n, "diag") ? FPGA_IMG_DIAG : !strcmp(n, "can") ? FPGA_IMG_CAN : 0;
}

static int cmd_img_begin(const struct shell *sh, size_t argc, char **argv)
{
	const int kind = img_kind(argv[1]);
	int rc = kind ? fpga_img_begin(kind, strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 16)) : -EINVAL;

	shell_print(sh, "img begin rc %d", rc);
	return rc;
}

/* put <hex bytes>: up to 100 bytes per line (shell line limit) */
static int cmd_img_put(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t b[100];
	const size_t hl = strlen(argv[1]);
	int rc = hl % 2 || hl / 2 > sizeof(b) ? -EINVAL : 0;

	for (size_t i = 0; !rc && i < hl / 2; i++) {
		char t[3] = { argv[1][2 * i], argv[1][2 * i + 1], 0 };
		char *e;

		b[i] = strtoul(t, &e, 16);
		rc = *e ? -EINVAL : 0;
	}
	rc = rc ?: fpga_img_put(b, hl / 2);
	shell_print(sh, "img put rc %d", rc);
	return rc;
}

static int cmd_img_end(const struct shell *sh, size_t argc, char **argv)
{
	int rc = fpga_img_end();

	shell_print(sh, "img end rc %d", rc);
	return rc;
}

static int cmd_img_info(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t len, crc;

	for (unsigned int k = FPGA_IMG_DIAG; k <= FPGA_IMG_CAN; k++) {
		if (fpga_img_info(k, &len, &crc)) {
			shell_print(sh, "img %s: %u B crc32 %08x", k == FPGA_IMG_CAN ? "can" : "diag", len, crc);
			return 0;
		}
	}
	shell_print(sh, "img: none loaded");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_img,
	SHELL_CMD_ARG(begin, NULL, "begin <diag|can> <len> <crc32 hex>: start an image upload", cmd_img_begin, 4, 0),
	SHELL_CMD_ARG(put, NULL, "put <hex>: append bytes (max 100)", cmd_img_put, 2, 0),
	SHELL_CMD(end, NULL, "end: check length + CRC32, make the image loadable", cmd_img_end),
	SHELL_CMD(info, NULL, "info: the uploaded image", cmd_img_info),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), img, &sub_fpga_img, "host image upload for Diag / CAN: begin | put | end | info", NULL, 1, 0);
#endif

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
