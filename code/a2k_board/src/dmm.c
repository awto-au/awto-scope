#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include "a2k_board/drv.h"
#include "a2k_board/dmm.h"
#include "dmm_priv.h"

LOG_MODULE_REGISTER(a2k_dmm, LOG_LEVEL_INF);

/* CS7721 TXD -> USART2 RX (PA3), 2400 8N1, one-way (docs/hantek/dmm-cs7721.md).
 * Frame layout and segment codes: FS9721_LP3 datasheet section 13. The OEM digit
 * table (fw_dmm_cs7721_decode_digits 0x0802a06c) is the same with nibbles swapped. */

static a2k_drv_t s_status = { .name = "dmm" };

static uint8_t s_work[DMM_FRAME_LEN];      /* ISR: frame being assembled */
static uint8_t s_latest[DMM_FRAME_LEN];    /* ISR: last complete frame */
static uint8_t s_next;                     /* next expected sequence number, 0 = hunting */
static uint32_t s_seq;                     /* complete frames received */
static volatile int64_t s_latest_ms;       /* uptime of the last complete frame */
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
		s_latest_ms = k_uptime_get();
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


#ifndef DMM_HAS_FRONT
static void dmm_front_start(void) { }
int64_t dmm_stale_limit_ms(void) { return 1125; }
bool dmm_frame_is_current_func(const struct dmm_reading *r) { return true; }
bool dmm_func_supported(enum dmm_func f) { return false; }
int dmm_func_set(enum dmm_func f) { return -ENOTSUP; }
enum dmm_func dmm_func_get(void) { return DMM_FN_DCV; }
int dmm_switch_wait(void) { return 0; }
bool dmm_settling(void) { return false; }
bool dmm_is_current_mode(void) { return false; }
uint32_t dmm_guard_refusals(int32_t *mv) { if (mv) { *mv = 0; } return 0; }
#endif

const char *dmm_func_name(enum dmm_func f)
{
	static const char * const names[DMM_FN_COUNT] = {
		[DMM_FN_DCV] = "DC V", [DMM_FN_ACV] = "AC V", [DMM_FN_MV] = "DC mV",
		[DMM_FN_OHM] = "Ohm", [DMM_FN_CONT] = "Continuity", [DMM_FN_DIODE] = "Diode",
		[DMM_FN_CAP] = "Capacitance", [DMM_FN_DCA] = "DC A",
		[DMM_FN_ACA] = "AC A", [DMM_FN_DCMA] = "DC mA", [DMM_FN_ACMA] = "AC mA",
	};

	return f < DMM_FN_COUNT ? names[f] : "?";
}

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
	dmm_front_start();
	s_status.ok = true;
	LOG_INF("dmm: CS7721 receiver on usart2 (2400 8N1, 14-byte frames)");
	return 0;
}

uint32_t dmm_frame_count(void) { return s_seq; }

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

int dmm_reading_fresh(struct dmm_reading *out, uint32_t *seq)
{
	int rc = dmm_reading_get(out, seq);

	if (rc == -EAGAIN) {
		return rc;
	}
	if (k_uptime_get() - s_latest_ms > dmm_stale_limit_ms()) {
		return -ETIMEDOUT;   /* the meter stopped sending: not a live reading */
	}
	if (dmm_settling() || (out->status != DMM_INVALID && !dmm_frame_is_current_func(out))) {
		return -ESTALE;      /* frame from before the function switch finished */
	}
	return rc;
}

void dmm_stats_get(struct dmm_stats *out)
{
	unsigned int key = irq_lock();

	*out = s_stats;
	irq_unlock(key);
}


#endif /* CONFIG_AW2_DMM */
