#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/drv.h"
#include "a2k_board/dmm.h"

LOG_MODULE_REGISTER(a2k_dmm, LOG_LEVEL_INF);

/* CS7721 TXD -> USART2 RX (PA3), 2400 8N1, one-way (docs/hantek/dmm-cs7721.md).
 * Frame layout and segment codes: FS9721_LP3 datasheet section 13. The OEM digit
 * table (fw_dmm_cs7721_decode_digits 0x0802a06c) is the same with nibbles swapped. */

static a2k_drv_t s_status = { .name = "dmm" };

static uint8_t s_work[DMM_FRAME_LEN];      /* ISR: frame being assembled */
static uint8_t s_latest[DMM_FRAME_LEN];    /* ISR: last complete frame */
static uint8_t s_next;                     /* next expected sequence number, 0 = hunting */
static uint32_t s_seq;                     /* complete frames received */
static struct dmm_stats s_stats;

/* ── USART2 receive ─────────────────────────────────────────────────────── */

static void rx_byte(uint8_t b)
{
	uint8_t seq = b >> 4;

	if (seq == 1) {
		s_next = 1;   /* frame start always resyncs */
	} else if (seq != s_next) {
		if (s_next != 0) {
			s_stats.frames_bad_seq++;
		}
		s_next = 0;
		return;
	}
	if (s_next == 0) {
		return;
	}
	s_work[seq - 1] = b & 0x0F;
	if (seq == DMM_FRAME_LEN) {
		memcpy(s_latest, s_work, sizeof(s_latest));
		s_seq++;
		s_stats.frames_ok++;
		s_next = 0;
	} else {
		s_next = seq + 1;
	}
}

static void uart_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t buf[16];

	uart_irq_update(dev);
	while (uart_irq_rx_ready(dev)) {
		int n = uart_fifo_read(dev, buf, sizeof(buf));

		for (int i = 0; i < n; i++) {
			rx_byte(buf[i]);
		}
	}
}

/* ── front end: isolated-side drive + 74HC595 function/range registers ──────────
 * Stock bring-up on first DMM entry (fw_dmm_tim4_tone_init, fw_dmm_pulse_bit7,
 * fw_dmm_range_set; awto-2000#239). No CS7721 frames arrive without it. */

#define DMM_NODE DT_NODELABEL(dmm)

#if DT_NODE_HAS_PROP(DMM_NODE, sr_data_gpios) && DT_NODE_HAS_PROP(DMM_NODE, pwms) && defined(CONFIG_PWM)
static const struct gpio_dt_spec s_sr_d = GPIO_DT_SPEC_GET(DMM_NODE, sr_data_gpios);
static const struct gpio_dt_spec s_sr_c = GPIO_DT_SPEC_GET(DMM_NODE, sr_clk_gpios);
static const struct gpio_dt_spec s_sr_l[2] = {
	GPIO_DT_SPEC_GET(DMM_NODE, sr1_latch_gpios), GPIO_DT_SPEC_GET(DMM_NODE, sr2_latch_gpios),
};
static const struct pwm_dt_spec s_drive = PWM_DT_SPEC_GET(DMM_NODE);
static uint8_t s_sr[2] = { 0xFF, 0xFF };   /* stock shadows start 0xFF (.data) */

/* Stock waits between register writes; the analog reason is unknown, so keep them. */
#define STEP_MS   50
#define SETTLE_MS 300
/* Stock pace: 100 us per clock phase, 200 us latch pulse. At 1 us no frames arrive
 * (bench 2026-12-14); the 595s likely sit behind slow optocouplers (U600). */
#define SR_PHASE_US 100
#define SR_LATCH_US 200

/* MSB first; data taken on the clock's rising edge (clock idles high); latch = high pulse. */
void dmm_sr_write(unsigned int n, uint8_t v)
{
	if (n > 1) {
		return;
	}
	for (int b = 7; b >= 0; b--) {
		gpio_pin_set_dt(&s_sr_d, (v >> b) & 1);
		gpio_pin_set_dt(&s_sr_c, 0);
		k_busy_wait(SR_PHASE_US);
		gpio_pin_set_dt(&s_sr_c, 1);
		k_busy_wait(SR_PHASE_US);
	}
	gpio_pin_set_dt(&s_sr_l[n], 1);
	k_busy_wait(SR_LATCH_US);
	gpio_pin_set_dt(&s_sr_l[n], 0);
	s_sr[n] = v;
}

uint8_t dmm_sr_get(unsigned int n) { return n > 1 ? 0 : s_sr[n]; }

static int front_init(void)
{
	const struct gpio_dt_spec *pins[] = { &s_sr_d, &s_sr_c, &s_sr_l[0], &s_sr_l[1] };

	for (int i = 0; i < ARRAY_SIZE(pins); i++) {
		int rc = gpio_pin_configure_dt(pins[i], GPIO_OUTPUT_INACTIVE);   /* stock: all low */

		if (rc) {
			return rc;
		}
	}
	if (!pwm_is_ready_dt(&s_drive)) {
		return -ENODEV;
	}
	/* 54 % high: stock CCR3 = 300 of ARR 650 in PWM2 mode -> high for 351 / 651 counts */
	int rc = pwm_set_dt(&s_drive, s_drive.period, s_drive.period / 651 * 351);

	if (rc) {
		return rc;
	}
	k_msleep(SETTLE_MS);
	dmm_sr_write(0, 0xFF); k_msleep(STEP_MS);   /* fw_dmm_pulse_bit7 */
	dmm_sr_write(0, 0x7F); k_msleep(STEP_MS);
	dmm_sr_write(0, 0xFF); k_msleep(STEP_MS);
	k_msleep(SETTLE_MS);
	dmm_dc_volts();
	return 0;
}

/* fw_dmm_range_set: DC volts, auto-ranging (stock power-on default) */
void dmm_dc_volts(void)
{
	dmm_sr_write(0, 0xF5); k_msleep(STEP_MS);
	dmm_sr_write(1, 0xCF); k_msleep(STEP_MS);
	dmm_sr_write(1, 0xC1); k_msleep(STEP_MS);
}

static void front_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	int rc = front_init();

	if (rc) {
		LOG_ERR("dmm: front end bring-up failed (%d)", rc);
	} else {
		LOG_INF("dmm: front end up, DC volts (SR1 0x%02x SR2 0x%02x)", s_sr[0], s_sr[1]);
	}
}
static K_WORK_DEFINE(s_front_work, front_work_fn);
#define FRONT_START() k_work_submit(&s_front_work)   /* ~1 s of stock waits: off the boot path */
#else
#define FRONT_START() do { } while (0)
#endif

int dmm_init(void)
{
	const struct device *uart = DEVICE_DT_GET(DT_NODELABEL(usart2));

	s_status.enabled = true;
	if (!device_is_ready(uart)) {
		LOG_ERR("dmm: usart2 not ready");
		return s_status.err = -ENODEV;
	}
	int rc = uart_irq_callback_user_data_set(uart, uart_isr, NULL);

	if (rc < 0) {
		LOG_ERR("dmm: usart2 irq callback: %d", rc);
		return s_status.err = rc;
	}
	uart_irq_rx_enable(uart);
	FRONT_START();
	s_status.ok = true;
	LOG_INF("dmm: CS7721 receiver on usart2 (2400 8N1, 14-byte frames)");
	return 0;
}

const a2k_drv_t *dmm_status(void) { return &s_status; }

static bool copy_latest(uint8_t out[DMM_FRAME_LEN], uint32_t *seq)
{
	unsigned int key = irq_lock();
	uint32_t n = s_seq;

	memcpy(out, s_latest, DMM_FRAME_LEN);
	irq_unlock(key);
	if (seq) {
		*seq = n;
	}
	return n != 0;
}

int dmm_frame_get(uint8_t out[DMM_FRAME_LEN])
{
	return copy_latest(out, NULL) ? 0 : -EAGAIN;
}

int dmm_reading_get(struct dmm_reading *out, uint32_t *seq)
{
	uint8_t nib[DMM_FRAME_LEN];

	if (!copy_latest(nib, seq)) {
		return -EAGAIN;
	}
	return dmm_decode(nib, out);
}

void dmm_stats_get(struct dmm_stats *out)
{
	unsigned int key = irq_lock();

	*out = s_stats;
	irq_unlock(key);
}

#if defined(CONFIG_SHELL)

static int cmd_dmm(const struct shell *sh, size_t argc, char **argv)
{
	static const char * const flag_names[] = {
		"AC", "DC", "AUTO", "DIODE", "BEEP", "HOLD", "REL", "BAT",
	};
	struct dmm_reading r;
	struct dmm_stats st;
	uint8_t nib[DMM_FRAME_LEN];
	uint32_t seq;
	char text[24];

	dmm_stats_get(&st);
	shell_print(sh, "frames ok %u, resyncs %u", st.frames_ok, st.frames_bad_seq);
	int rc = dmm_reading_get(&r, &seq);

	if (rc == -EAGAIN) {
		shell_print(sh, "no frame received yet");
		return 0;
	}
	dmm_reading_format(&r, text, sizeof(text));
	shell_fprintf(sh, SHELL_NORMAL, "frame %u: %s  (count %d e%d)", seq, text, r.count, r.exp10);
	for (int i = 0; i < ARRAY_SIZE(flag_names); i++) {
		if (r.flags & BIT(i)) {
			shell_fprintf(sh, SHELL_NORMAL, " %s", flag_names[i]);
		}
	}
	shell_print(sh, "");
	dmm_frame_get(nib);
	shell_hexdump(sh, nib, sizeof(nib));
	return 0;
}

#if DT_NODE_HAS_PROP(DMM_NODE, sr_data_gpios) && DT_NODE_HAS_PROP(DMM_NODE, pwms) && defined(CONFIG_PWM)
/* dmm sr [<1|2> <byte>]: show or write a 74HC595 function/range register */
static int cmd_sr(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 3) {
		dmm_sr_write(strtoul(argv[1], NULL, 0) - 1, strtoul(argv[2], NULL, 16));
	}
	shell_print(sh, "SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

static int cmd_dcv(const struct shell *sh, size_t argc, char **argv)
{
	dmm_dc_volts();
	shell_print(sh, "DC volts: SR1 0x%02x  SR2 0x%02x", dmm_sr_get(0), dmm_sr_get(1));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_dmm,
	SHELL_CMD_ARG(sr, NULL, "sr [<1|2> <hex>]: show/write 74HC595 register", cmd_sr, 1, 2),
	SHELL_CMD(dcv, NULL, "select DC volts (stock fw_dmm_range_set)", cmd_dcv),
	SHELL_SUBCMD_SET_END);
#define DMM_SUB &sub_dmm
#else
#define DMM_SUB NULL
#endif
SHELL_CMD_REGISTER(dmm, DMM_SUB, "Latest CS7721 DMM reading, flags, counters, raw frame", cmd_dmm);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_DMM */
