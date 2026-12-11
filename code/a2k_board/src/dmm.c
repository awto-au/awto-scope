#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DMM)

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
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

/* ── decode ─────────────────────────────────────────────────────────────── */

#define SEG_L     0x68u   /* the "L" of "0L" (overload) */
#define SEG_BLANK 0x00u

static int seg_to_digit(uint8_t seg)
{
	static const uint8_t table[10] = { 0x7D, 0x05, 0x5B, 0x1F, 0x27, 0x3E, 0x7E, 0x15, 0x7F, 0x3F };

	for (int d = 0; d < 10; d++) {
		if (table[d] == seg) {
			return d;
		}
	}
	return -1;
}

#define NB(n, b) ((nib[(n)] & BIT(b)) != 0)

int dmm_decode(const uint8_t nib[DMM_FRAME_LEN], struct dmm_reading *out)
{
	struct dmm_reading r = { .status = DMM_OK };
	bool overload = false, invalid = false, seen_digit = false;
	int32_t count = 0;

	/* annunciators */
	r.flags |= NB(0, 3) ? DMM_FLAG_AC : 0;
	r.flags |= NB(0, 2) ? DMM_FLAG_DC : 0;
	r.flags |= NB(0, 1) ? DMM_FLAG_AUTO : 0;
	r.flags |= NB(9, 0) ? DMM_FLAG_DIODE : 0;
	r.flags |= NB(10, 0) ? DMM_FLAG_BEEP : 0;
	r.flags |= NB(11, 1) ? DMM_FLAG_REL : 0;
	r.flags |= NB(11, 0) ? DMM_FLAG_HOLD : 0;
	r.flags |= NB(12, 0) ? DMM_FLAG_BAT : 0;

	r.prefix_exp10 = NB(9, 2) ? -9 : NB(9, 3) ? -6 : NB(10, 3) ? -3 :
			 NB(9, 1) ? 3 : NB(10, 1) ? 6 : 0;
	r.unit = NB(12, 2) ? DMM_UNIT_VOLT : NB(12, 3) ? DMM_UNIT_AMPERE :
		 NB(11, 2) ? DMM_UNIT_OHM : NB(11, 3) ? DMM_UNIT_FARAD :
		 NB(12, 1) ? DMM_UNIT_HERTZ : NB(10, 2) ? DMM_UNIT_PERCENT : DMM_UNIT_NONE;

	/* digits: segment byte i = (nib[1+2i] & 7) << 4 | nib[2+2i]; bit 3 of nib[1+2i] is
	 * the sign (i=0) or a decimal point. Leading blanks read as 0. */
	for (int i = 0; i < DMM_DIGITS; i++) {
		uint8_t seg = (uint8_t)(((nib[1 + 2 * i] & 0x7) << 4) | (nib[2 + 2 * i] & 0xF));
		int d = seg_to_digit(seg);

		if (seg == SEG_L) {
			overload = true;
			r.digits[i] = DMM_DIGIT_BLANK;
		} else if (seg == SEG_BLANK && !seen_digit) {
			r.digits[i] = DMM_DIGIT_BLANK;
		} else if (d >= 0) {
			r.digits[i] = (uint8_t)d;
			seen_digit = true;
			count = count * 10 + d;
			continue;
		} else {
			invalid = !overload;
			r.digits[i] = DMM_DIGIT_BLANK;
		}
		count *= 10;
	}

	/* Decimal point: exactly one of these, else none. Defaults to 0 every frame
	 * (the OEM USB packer left a stale value, awto-2000#208). */
	r.frac_digits = NB(3, 3) ? 3 : NB(5, 3) ? 2 : NB(7, 3) ? 1 : 0;
	r.count = NB(1, 3) ? -count : count;
	r.exp10 = (int8_t)(r.prefix_exp10 - r.frac_digits);

	if (overload) {
		r.status = DMM_OVERLOAD;
		r.count = 0;
	} else if (invalid || !seen_digit) {
		r.status = DMM_INVALID;
	}
	*out = r;
	return r.status == DMM_OK ? 0 : r.status == DMM_OVERLOAD ? -EOVERFLOW : -EBADMSG;
}

const char *dmm_unit_name(enum dmm_unit unit)
{
	static const char * const names[] = {
		[DMM_UNIT_NONE] = "", [DMM_UNIT_VOLT] = "V", [DMM_UNIT_AMPERE] = "A",
		[DMM_UNIT_OHM] = "Ohm", [DMM_UNIT_FARAD] = "F", [DMM_UNIT_HERTZ] = "Hz",
		[DMM_UNIT_PERCENT] = "%",
	};

	return unit < ARRAY_SIZE(names) ? names[unit] : "?";
}

static const char *prefix_name(int8_t exp10)
{
	switch (exp10) {
	case -9: return "n";
	case -6: return "u";
	case -3: return "m";
	case 3:  return "k";
	case 6:  return "M";
	default: return "";
	}
}

int dmm_reading_format(const struct dmm_reading *r, char *buf, size_t len)
{
	const char *unit = dmm_unit_name(r->unit);
	const char *pre = prefix_name(r->prefix_exp10);

	if (r->status == DMM_OVERLOAD) {
		return snprintf(buf, len, "OL %s%s", pre, unit);
	}
	if (r->status != DMM_OK) {
		return snprintf(buf, len, "----");
	}
	uint32_t mag = (uint32_t)abs(r->count);
	uint32_t div = r->frac_digits == 3 ? 1000 : r->frac_digits == 2 ? 100 : r->frac_digits == 1 ? 10 : 1;

	if (div == 1) {
		return snprintf(buf, len, "%s%u %s%s", r->count < 0 ? "-" : "", mag, pre, unit);
	}
	return snprintf(buf, len, "%s%u.%0*u %s%s", r->count < 0 ? "-" : "", mag / div,
			r->frac_digits, mag % div, pre, unit);
}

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

SHELL_CMD_REGISTER(dmm, NULL, "Latest CS7721 DMM reading, flags, counters, raw frame", cmd_dmm);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_AW2_DMM */
