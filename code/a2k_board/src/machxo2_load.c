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
#include <stdio.h>
#include <string.h>
#include "a2k/util/hexarg.h"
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
#define BURST_DONE_LIMIT_US 1125   /* no spec figure: 1.25 x first DONE read on the bench, awto-2000#257 */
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

/* Poll STATUS until (st & mask) == want. */
static int wait_status(const char *what, uint32_t mask, uint32_t want, uint32_t limit_us,
		       uint32_t t0, uint32_t *st_out)
{
	uint32_t st;

	for (;;) {
		int rc = read32(F_STATUS, &st);

		if (rc) {
			return rc;
		}
		if ((st & mask) == want) {
			break;
		}
		if (us_since(t0) > limit_us) {
			LOG_ERR("%s: status 0x%08x want 0x%04x/mask 0x%04x after %u us, limit %u us",
				what, st, want, mask, us_since(t0), limit_us);
			return -ETIMEDOUT;
		}
	}
	if (st_out) {
		*st_out = st;
	}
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
#ifdef AW2_DIAG_IMAGE_FILE
INCBIN_IMAGE(aw2_diag_image, AW2_DIAG_IMAGE_FILE);
extern const uint8_t aw2_diag_image[];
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
	SH_PRINT(sh, "fpga: loaded %u B, burst %u us at SCK cfg %u Hz, total %u us, USERCODE 0x%08x status 0x%08x",
		    img_len, burst_us, (unsigned int)mx2_sspi_spec()->config.frequency, us_since(t_all), uc, st);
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

#ifdef AW2_DIAG_IMAGE_FILE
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
	int rc = load_image(NULL, aw2_diag_image, AW2_DIAG_IMAGE_LEN, AW2_DIAG_IMAGE_CRC);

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
SHELL_STATIC_SUBCMD_SET_CREATE(sub_fpga_probe,
	SHELL_CMD_ARG(rd, NULL, "rd <reg hex> [n]: probe image read", cmd_probe_rd, 2, 1),
	SHELL_CMD_ARG(wr, NULL, "wr <reg hex> <byte hex>...: probe image write", cmd_probe_wr, 3, 31),
	SHELL_CMD_ARG(hb, NULL, "hb [ms]: count heartbeat edges on PA6 with PA4 low", cmd_probe_hb, 1, 1),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((fpga), status, NULL, "SSPI: IDCODE, USERCODE, TraceID, status", cmd_status, 1, 0);
SHELL_SUBCMD_ADD((fpga), refresh, NULL, "REFRESH (reload from CF), then IDs", cmd_refresh, 1, 0);
SHELL_SUBCMD_ADD((fpga), load, &sub_fpga_load, "SRAM load: v07-refresh | sram --yes", NULL, 1, 0);
SHELL_SUBCMD_ADD((fpga), probe, &sub_fpga_probe, "probe image runtime SPI: rd | wr | hb", NULL, 1, 0);

/* ---- scratch: pinlink MCU<->FPGA continuity test (awto-2000#238), not for main ---- */
#define PLB "/mnt/2tb/git/pluribus/tmp/aw2_probes/pin_link_"
#define PL_INC(sym, name)                                                                         \
	__asm__(".section .rodata." #sym ",\"a\"\n.balign 4\n.global " #sym "\n" #sym ":\n.incbin \"" PLB name "/impl1/probe_impl1.bit\"\n.global " #sym "_end\n" #sym "_end:\n.previous\n")
PL_INC(pl_img0, "nopull");
PL_INC(pl_img1, "up");
PL_INC(pl_img2, "down");
extern const uint8_t pl_img0[], pl_img0_end[], pl_img1[], pl_img1_end[], pl_img2[], pl_img2_end[];

static const uint32_t pl_gb[5] = { 0x40010800, 0x40010C00, 0x40011000, 0x40011400, 0x40011800 };
#define GREG(p, off) (*(volatile uint32_t *)(pl_gb[p] + (off)))
struct plpin { uint8_t port, pin; };
static const struct plpin pl_cand[] = {
	{0,1},{0,2},{0,15},{1,1},{1,2},{1,3},{1,9},{1,10},{1,11},{2,0},{2,2},{2,8},{2,9},{2,10},{2,11},{2,12},
	{2,13},{2,14},{3,2},{3,6},{4,2},{4,4},
};
#define PL_N ARRAY_SIZE(pl_cand)

static uint32_t pl_getnib(int p, int pin)
{
	return (GREG(p, pin < 8 ? 0 : 4) >> ((pin & 7) * 4)) & 0xF;
}

static void pl_setnib(int p, int pin, uint32_t nib)
{
	volatile uint32_t *r = &GREG(p, pin < 8 ? 0 : 4);
	int sh = (pin & 7) * 4;

	*r = (*r & ~(0xFu << sh)) | (nib << sh);
}

static void pl_odr(int p, int pin, int v)
{
	GREG(p, 0x10) = v ? BIT(pin) : BIT(pin + 16);
}

static void pl_idr(uint16_t o[5])
{
	for (int p = 0; p < 5; p++) {
		o[p] = GREG(p, 8);
	}
}

static const uint8_t *pl_img(int v, uint32_t *len)
{
	static const uint8_t *const b[3] = { pl_img0, pl_img1, pl_img2 };
	static const uint8_t *const e[3] = { pl_img0_end, pl_img1_end, pl_img2_end };

	*len = e[v] - b[v];
	return b[v];
}

static int pl_rd(uint8_t reg, uint8_t *dst, size_t n)
{
	uint8_t tx[2 + PROBE_MAX_DUMMY + 16], rx[sizeof(tx)];
	size_t total = 2 + PROBE_MAX_DUMMY + n;

	memset(tx, 0xFF, total);
	tx[0] = 0xA0;
	tx[1] = reg;
	const struct spi_buf tb = { .buf = tx, .len = total }, rb = { .buf = rx, .len = total };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 }, rxs = { .buffers = &rb, .count = 1 };
	int rc = aw2_spi1_transceive(&s_rt, &txs, &rxs);

	if (rc) {
		return rc;
	}
	int mi = a2k_probe_marker(rx, PROBE_MAX_DUMMY);

	if (mi < 0) {
		return -ENODEV;
	}
	memcpy(dst, &rx[mi + 1], n);
	return 0;
}

static int pl_wr(uint8_t reg, const uint8_t *d, size_t n)
{
	uint8_t tx[2 + 16];

	tx[0] = 0xA8;
	tx[1] = reg;
	memcpy(&tx[2], d, n);
	const struct spi_buf tb = { .buf = tx, .len = 2 + n };
	const struct spi_buf_set txs = { .buffers = &tb, .count = 1 };

	return aw2_spi1_write(&s_rt, &txs);
}

static void pl_hex(char *o, const uint8_t *d, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		sprintf(o + 2 * i, "%02x", d[i]);
	}
}

static void pl_afio(const struct shell *sh)
{
	volatile uint32_t *apb2 = (volatile uint32_t *)0x40021018;
	volatile uint32_t *mapr = (volatile uint32_t *)0x40010004;

	*apb2 |= BIT(0);
	uint32_t m = *mapr;

	if (((m >> 24) & 7) != 2) {
		*mapr = (m & ~(7u << 24)) | (2u << 24);
	}
	shell_print(sh, "PL afio mapr 0x%08x -> 0x%08x", m, *mapr);
}

static int pl_lock(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
	PARK_ACQ();
	return 0;
}

static void pl_unlock(void)
{
	UNPARK_ACQ();
	k_mutex_unlock(&s_lock);
}

static int cmd_pl_load(const struct shell *sh, size_t argc, char **argv)
{
	int v = strtoul(argv[1], NULL, 0);
	uint32_t len;

	if (v < 0 || v > 2) {
		return -EINVAL;
	}
	const uint8_t *img = pl_img(v, &len);

	pl_lock();
	int rc = load_image(sh, img, len, crc32_ieee(img, len));

	pl_unlock();
	shell_print(sh, "PL load v%d len %u rc %d", v, len, rc);
	return rc;
}

static void pl_save_all(uint32_t *nib, uint16_t *odr)
{
	for (unsigned i = 0; i < PL_N; i++) {
		nib[i] = pl_getnib(pl_cand[i].port, pl_cand[i].pin);
		odr[i] = !!(GREG(pl_cand[i].port, 0xC) & BIT(pl_cand[i].pin));
	}
}

static void pl_restore_all(const uint32_t *nib, const uint16_t *odr)
{
	for (unsigned i = 0; i < PL_N; i++) {
		pl_odr(pl_cand[i].port, pl_cand[i].pin, odr[i]);
		pl_setnib(pl_cand[i].port, pl_cand[i].pin, nib[i]);
	}
}

static int cmd_pl_idr(const struct shell *sh, size_t argc, char **argv)
{
	uint16_t v[5];

	pl_afio(sh);
	pl_idr(v);
	shell_print(sh, "PL idr A %04x B %04x C %04x D %04x E %04x", v[0], v[1], v[2], v[3], v[4]);
	for (unsigned i = 0; i < PL_N; i++) {
		shell_print(sh, "PL cfg P%c%d nib %x odr %d", 'A' + pl_cand[i].port, pl_cand[i].pin,
			    pl_getnib(pl_cand[i].port, pl_cand[i].pin),
			    !!(GREG(pl_cand[i].port, 0xC) & BIT(pl_cand[i].pin)));
	}
	return 0;
}

/* MCU pin -> FPGA pad: each candidate pin driven 1,0,1,1,0,0,1,0 (others untouched), pad levels read after each step. */
static int cmd_pl_fwd(const struct shell *sh, size_t argc, char **argv)
{
	static const uint8_t pat[8] = { 1, 0, 1, 1, 0, 0, 1, 0 };
	uint8_t b[9], rd[8][9];
	char hx[8 * 9 * 2 + 1];

	pl_afio(sh);
	pl_lock();
	if (pl_rd(0x20, b, 9)) {
		pl_unlock();
		shell_error(sh, "PL fwd: no probe image");
		return -ENODEV;
	}
	pl_hex(hx, b, 9);
	shell_print(sh, "PL base %s", hx);
	for (unsigned i = 0; i < PL_N; i++) {
		int p = pl_cand[i].port, pin = pl_cand[i].pin, rc = 0;
		uint32_t nib = pl_getnib(p, pin);
		int odr = !!(GREG(p, 0xC) & BIT(pin));

		int ok = 0;

		pl_setnib(p, pin, 0x2);
		for (int s = 0; s < 8 && !rc; s++) {
			uint16_t id[5];

			pl_odr(p, pin, pat[s]);
			k_busy_wait(3);
			pl_idr(id);
			ok += ((id[p] >> pin) & 1) == pat[s];
			rc = pl_rd(0x20, rd[s], 9);
		}
		pl_odr(p, pin, odr);
		pl_setnib(p, pin, nib);
		for (int s = 0; s < 8; s++) {
			pl_hex(hx + s * 18, rd[s], 9);
		}
		shell_print(sh, "PL fwd P%c%d rc %d drv %d/8 %s", 'A' + p, pin, rc, ok, hx);
	}
	pl_unlock();
	return 0;
}

/* FPGA pad -> MCU pin: pad driven 1,0,0,1,0,1 by the probe image (one at a time, mask), all candidate MCU pins read as inputs with a pull. */
static int cmd_pl_rev(const struct shell *sh, size_t argc, char **argv)
{
	static const uint8_t pat[6] = { 1, 0, 0, 1, 0, 1 };
	int up = !strcmp(argv[1], "up");
	uint32_t mask = strtoul(argv[2], NULL, 16);
	uint32_t nib[PL_N];
	uint16_t odr[PL_N], v[6][5];
	uint8_t w[8], chk[4];

	pl_afio(sh);
	pl_lock();
	if (pl_rd(0x14, chk, 4)) {
		pl_unlock();
		shell_error(sh, "PL rev: no probe image");
		return -ENODEV;
	}
	pl_save_all(nib, odr);
	for (unsigned i = 0; i < PL_N; i++) {
		pl_odr(pl_cand[i].port, pl_cand[i].pin, up);
		pl_setnib(pl_cand[i].port, pl_cand[i].pin, 0x8);
	}
	k_busy_wait(50);
	pl_idr(v[0]);
	shell_print(sh, "PL rev %s base %04x %04x %04x %04x %04x", argv[1], v[0][0], v[0][1], v[0][2], v[0][3], v[0][4]);
	for (int i = 0; i < 22; i++) {
		if (!(mask & BIT(i))) {
			continue;
		}
		int fok = 0;

		for (int s = 0; s < 6; s++) {
			uint32_t oe = BIT(i), out = pat[s] ? BIT(i) : 0;
			uint8_t self[3];

			sys_put_le32(oe, w);
			sys_put_le32(out, w + 4);
			int wrc = pl_wr(0x14, w, 8);

			k_busy_wait(20);
			pl_idr(v[s]);
			if (s == 0) {
				uint8_t rb[8] = { 0 };
				int rrc = pl_rd(0x14, rb, 8);

				shell_print(sh, "PL dbg pad %d wr rc %d rd rc %d regs %02x%02x%02x%02x %02x%02x%02x%02x", i, wrc, rrc,
					    rb[0], rb[1], rb[2], rb[3], rb[4], rb[5], rb[6], rb[7]);
			}
			if (!pl_rd(0x20, self, 3)) {
				fok += ((sys_get_le24(self) >> i) & 1) == pat[s];
			}
		}
		memset(w, 0, 8);
		pl_wr(0x14, w, 8);
		shell_print(sh, "PL rev %s pad %d self %d/6 %04x%04x%04x%04x%04x %04x%04x%04x%04x%04x %04x%04x%04x%04x%04x %04x%04x%04x%04x%04x %04x%04x%04x%04x%04x %04x%04x%04x%04x%04x",
			    argv[1], i, fok, v[0][0], v[0][1], v[0][2], v[0][3], v[0][4], v[1][0], v[1][1], v[1][2], v[1][3], v[1][4],
			    v[2][0], v[2][1], v[2][2], v[2][3], v[2][4], v[3][0], v[3][1], v[3][2], v[3][3], v[3][4],
			    v[4][0], v[4][1], v[4][2], v[4][3], v[4][4], v[5][0], v[5][1], v[5][2], v[5][3], v[5][4]);
	}
	pl_restore_all(nib, odr);
	pl_unlock();
	return 0;
}

/* Pulse each candidate pin low 200 us with the probe image loaded; USERCODE != probe afterwards = FPGA reconfigured (PROGRAMN-like). */
static int cmd_pl_pgn(const struct shell *sh, size_t argc, char **argv)
{
	int v = strtoul(argv[1], NULL, 0);
	uint32_t len, uc, st;
	const uint8_t *img = pl_img(v, &len);

	pl_afio(sh);
	pl_lock();
	for (unsigned i = 0; i < PL_N; i++) {
		int p = pl_cand[i].port, pin = pl_cand[i].pin;
		uint32_t nib = pl_getnib(p, pin);
		int odr = !!(GREG(p, 0xC) & BIT(pin));

		if (read32(F_USERCODE, &uc) || uc != UC_PROBE) {
			load_image(NULL, img, len, crc32_ieee(img, len));
		}
		pl_odr(p, pin, 0);
		pl_setnib(p, pin, 0x2);
		k_busy_wait(200);
		pl_odr(p, pin, odr);
		pl_setnib(p, pin, nib);
		k_busy_wait(4000);
		int r1 = read32(F_USERCODE, &uc), r2 = read32(F_STATUS, &st);

		shell_print(sh, "PL pgn P%c%d uc 0x%08x st 0x%08x rc %d %d %s", 'A' + p, pin, uc, st, r1, r2,
			    uc == UC_PROBE ? "no-effect" : "RECONFIGURED");
	}
	load_image(NULL, img, len, crc32_ieee(img, len));
	pl_unlock();
	return 0;
}

/* REFRESH while all candidate MCU pins are pulled inputs: log every change of their levels (INITN / DONE / pads going Z). */
static int cmd_pl_refresh(const struct shell *sh, size_t argc, char **argv)
{
	int up = !strcmp(argv[1], "up");
	uint32_t nib[PL_N], mask[5] = { 0 }, ev_t[40];
	uint16_t odr[PL_N], ev[40][5], last[5], cur[5];
	int n = 0;

	pl_afio(sh);
	for (unsigned i = 0; i < PL_N; i++) {
		mask[pl_cand[i].port] |= BIT(pl_cand[i].pin);
	}
	pl_lock();
	pl_save_all(nib, odr);
	for (unsigned i = 0; i < PL_N; i++) {
		pl_odr(pl_cand[i].port, pl_cand[i].pin, up);
		pl_setnib(pl_cand[i].port, pl_cand[i].pin, 0x8);
	}
	k_busy_wait(50);
	pl_idr(last);
	for (int p = 0; p < 5; p++) {
		last[p] &= mask[p];
	}
	(void)xfer(F_REFRESH, NULL, 0);
	uint32_t t0 = k_cycle_get_32();

	while (us_since(t0) < 3000) {
		pl_idr(cur);
		bool ch = false;

		for (int p = 0; p < 5; p++) {
			cur[p] &= mask[p];
			ch |= cur[p] != last[p];
		}
		if (ch && n < 40) {
			ev_t[n] = us_since(t0);
			memcpy(ev[n], cur, sizeof(cur));
			memcpy(last, cur, sizeof(cur));
			n++;
		}
	}
	pl_restore_all(nib, odr);
	pl_unlock();
	shell_print(sh, "PL refresh %s events %d", argv[1], n);
	for (int i = 0; i < n; i++) {
		shell_print(sh, "PL ev t=%u us A %04x B %04x C %04x D %04x E %04x", ev_t[i], ev[i][0], ev[i][1], ev[i][2], ev[i][3], ev[i][4]);
	}
	return 0;
}

/* PE1 low for <us>; probe levels sampled mid-low, SSPI IDCODE/USERCODE/STATUS polled before, during and after. */
static int cmd_pl_pe1(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t low_us = strtoul(argv[1], NULL, 0), id, uc, st, t_hi;
	uint8_t lv0[9] = { 0 }, lv1[9] = { 0 }, lv2[9] = { 0 };
	char h0[19], h1[19], h2[19];
	int rl0, rl1 = -1, rl2;

	pl_lock();
	read32(F_IDCODE, &id);
	read32(F_USERCODE, &uc);
	read32(F_STATUS, &st);
	rl0 = pl_rd(0x20, lv0, 9);
	shell_print(sh, "PL pe1 pre id 0x%08x uc 0x%08x st 0x%08x lv rc %d", id, uc, st, rl0);
	uint32_t t0 = k_cycle_get_32();

	GREG(4, 0x10) = BIT(17);   /* PE1 low */
	if (low_us >= 400) {
		k_busy_wait(low_us / 2);
		rl1 = pl_rd(0x20, lv1, 9);
		uint32_t i2 = 0, u2 = 0, s2 = 0;

		read32(F_IDCODE, &i2);
		read32(F_USERCODE, &u2);
		read32(F_STATUS, &s2);
		shell_print(sh, "PL pe1 mid id 0x%08x uc 0x%08x st 0x%08x lv rc %d (at %u us)", i2, u2, s2, rl1, us_since(t0));
	}
	while (us_since(t0) < low_us) {
	}
	GREG(4, 0x10) = BIT(1);    /* PE1 high */
	t_hi = k_cycle_get_32();
	uint32_t pid = 0xdeadbeef, puc = 0xdeadbeef, pst = 0xdeadbeef;
	int ev = 0;

	while (us_since(t_hi) < 120000 && ev < 14) {
		read32(F_IDCODE, &id);
		read32(F_USERCODE, &uc);
		read32(F_STATUS, &st);
		if (id != pid || uc != puc || (st & 0x3300) != (pst & 0x3300)) {
			shell_print(sh, "PL pe1 +%u us id 0x%08x uc 0x%08x st 0x%08x", us_since(t_hi), id, uc, st);
			pid = id; puc = uc; pst = st;
			ev++;
		}
		k_busy_wait(100);
	}
	k_busy_wait(2000);
	rl2 = pl_rd(0x20, lv2, 9);
	pl_hex(h0, lv0, 9); pl_hex(h1, lv1, 9); pl_hex(h2, lv2, 9);
	shell_print(sh, "PL pe1 lv pre %s(rc %d) mid %s(rc %d) post %s(rc %d)", h0, rl0, h1, rl1, h2, rl2);
	pl_unlock();
	return 0;
}

/* PE1 low for <ms>, then high: poll SSPI id/usercode/status + probe pad levels every ~1 ms, print on change. */
static int cmd_pl_pe1l(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t low_us = strtoul(argv[1], NULL, 0) * 1000U, post_us = strtoul(argv[2], NULL, 0) * 1000U;
	uint32_t id, uc, st, pid = 1, puc = 1, pst = 1;
	uint8_t lv[9], plv[9] = { 0 };
	int rc, prc = 99, ev = 0;
	char h[19];

	bool quiet = argc > 3;

	pl_lock();
	uint32_t t0 = k_cycle_get_32();
	bool high = false;

	GREG(4, 0x10) = BIT(17);
	for (;;) {
		uint32_t t = us_since(t0);

		if (!high && t >= low_us) {
			GREG(4, 0x10) = BIT(1);
			high = true;
			ev = 0;
			pid = puc = pst = 1;
			shell_print(sh, "PL pe1l PE1 high at %u us", t);
		}
		if (t >= low_us + post_us) {
			break;
		}
		if (high && quiet) {
			k_busy_wait(1000);
			continue;
		}
		id = uc = st = 0;
		read32(F_IDCODE, &id);
		read32(F_USERCODE, &uc);
		read32(F_STATUS, &st);
		memset(lv, 0, sizeof(lv));
		rc = pl_rd(0x20, lv, 9);
		if ((id != pid || uc != puc || (st & 0x3300) != (pst & 0x3300) || rc != prc || memcmp(lv, plv, 9)) && ev < 24) {
			pl_hex(h, lv, 9);
			shell_print(sh, "PL pe1l t=%u us %s id 0x%08x uc 0x%08x st 0x%08x lv rc %d %s", t, high ? "hi" : "LO", id, uc, st, rc, h);
			pid = id; puc = uc; pst = st; prc = rc; memcpy(plv, lv, 9);
			ev++;
		}
		k_busy_wait(500);
	}
	GREG(4, 0x10) = BIT(1);
	if (quiet) {
		id = uc = st = 0;
		read32(F_IDCODE, &id);
		read32(F_USERCODE, &uc);
		read32(F_STATUS, &st);
		shell_print(sh, "PL pe1l quiet end id 0x%08x uc 0x%08x st 0x%08x", id, uc, st);
	}
	pl_unlock();
	return 0;
}

static int cmd_pl_drv(const struct shell *sh, size_t argc, char **argv)
{
	int p = argv[1][0] - 'a', pin = strtoul(argv[2], NULL, 0);
	uint32_t nib = pl_getnib(p, pin);
	int odr = !!(GREG(p, 0xC) & BIT(pin));

	pl_afio(sh);
	pl_setnib(p, pin, 0x2);
	for (int v = 0; v < 2; v++) {
		pl_odr(p, pin, v);
		k_busy_wait(20);
		shell_print(sh, "PL drv %s%d set %d nib %x idr %d odr %d", argv[1], pin, v, pl_getnib(p, pin),
			    !!(GREG(p, 8) & BIT(pin)), !!(GREG(p, 0xC) & BIT(pin)));
	}
	pl_odr(p, pin, odr);
	pl_setnib(p, pin, nib);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_pinlink,
	SHELL_CMD_ARG(load, NULL, "load <0 nopull|1 up|2 down>", cmd_pl_load, 2, 0),
	SHELL_CMD_ARG(idr, NULL, "idr", cmd_pl_idr, 1, 0),
	SHELL_CMD_ARG(drv, NULL, "drv <a-e> <pin>", cmd_pl_drv, 3, 0),
	SHELL_CMD_ARG(fwd, NULL, "fwd", cmd_pl_fwd, 1, 0),
	SHELL_CMD_ARG(rev, NULL, "rev <up|down> <padmask hex>", cmd_pl_rev, 3, 0),
	SHELL_CMD_ARG(pgn, NULL, "pgn <variant>", cmd_pl_pgn, 2, 0),
	SHELL_CMD_ARG(refresh, NULL, "refresh <up|down>", cmd_pl_refresh, 2, 0),
	SHELL_CMD_ARG(pe1, NULL, "pe1 <low us>", cmd_pl_pe1, 2, 0),
	SHELL_CMD_ARG(pe1l, NULL, "pe1l <low ms> <post ms>", cmd_pl_pe1l, 3, 1),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(pinlink, &sub_pinlink, "scratch MCU-FPGA continuity", NULL);

#endif
