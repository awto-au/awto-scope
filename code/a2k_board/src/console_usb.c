/* One shell, two ports: USART1 transport wrapped so TX also goes to CDC ACM 1, RX from either. */
#include "a2k_board/console_usb.h"
#include "a2k_board/usbd_dev.h"
#include "a2k_board/shell_uart_ring.h"

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell_uart.h>
#include <zephyr/sys/ring_buffer.h>

LOG_MODULE_REGISTER(console_usb, LOG_LEVEL_INF);

/* App TX ring: with the CDC ring (256) holds ~350 B, ~10 ms of shell burst at USART wire rate (100 B/ms) vs the 64 B/ms worst-case drain. RAM-bound, awto-2000#241. */
#define TX_RING_SIZE 96

static const struct device *const s_cdc = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart1));
static struct shell_transport_api s_api;
static shell_transport_handler_t s_handler;
static void *s_ctx;
static struct usb_cdc_stats s_st;
RING_BUF_DECLARE(s_tx, TX_RING_SIZE);

const struct usb_cdc_stats *console_usb_stats(void)
{
	return &s_st;
}

static bool host_open(void)
{
	uint32_t dtr = 0;

	return uart_line_ctrl_get(s_cdc, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr;
}

/* Never blocks the shell: queue and let the TX-ready callback drain; count what does not fit. */
static void cdc_put(const uint8_t *data, size_t len)
{
	if (!host_open()) {
		s_st.tx_drop_closed += len;
		return;
	}
	uint32_t n = ring_buf_put(&s_tx, data, len);

	s_st.tx_drop_full += len - n;
	s_st.tx_hwm = MAX(s_st.tx_hwm, ring_buf_size_get(&s_tx));
	if (n > 0) {
		uart_irq_tx_enable(s_cdc);
	}
}

/* Runs in the CDC ACM work item (system workqueue, cooperative), so it cannot interleave with the CDC callbacks. */
static void cdc_tx_drain(const struct device *dev)
{
	uint8_t *p;
	uint32_t len;

	while ((len = ring_buf_get_ptr(&s_tx, &p, 0)) > 0) {
		int n = uart_fifo_fill(dev, p, len);

		ring_buf_consume(&s_tx, n > 0 ? n : 0);
		s_st.tx_bytes += n > 0 ? n : 0;
		if (n < (int)len) {
			return;
		}
	}
	uart_irq_tx_disable(dev);
	if (!ring_buf_is_empty(&s_tx)) {
		uart_irq_tx_enable(dev);   /* put raced the disable */
	}
}

static int mirror_write(const struct shell_transport *t, const void *data, size_t length,
			size_t *cnt)
{
	int rc = shell_uart_transport_api.write(t, data, length, cnt);
	unsigned int key = irq_lock(); /* the log backend also feeds s_tx, from any context */

	cdc_put(data, length);
	irq_unlock(key);
	return rc;
}

static int mirror_read(const struct shell_transport *t, void *data, size_t length, size_t *cnt)
{
	int rc = shell_uart_transport_api.read(t, data, length, cnt);

	if (rc == 0 && *cnt == 0) {
		int n = uart_fifo_read(s_cdc, data, length);

		*cnt = n > 0 ? n : 0;
		s_st.rx_bytes += *cnt;
		if (*cnt == 0) {
			uart_irq_rx_enable(s_cdc);   /* drained: let the callback signal the next chunk */
		}
	}
	return rc;
}

static void cdc_irq(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uart_irq_update(dev);
	if (uart_irq_tx_ready(dev)) {
		cdc_tx_drain(dev);
	}
	if (uart_irq_rx_ready(dev)) {
		/* device_next re-runs this callback while RX is enabled and data is pending; the shell reads later, so pause RX */
		uart_irq_rx_disable(dev);
		s_handler(SHELL_TRANSPORT_EVT_RX_RDY, s_ctx);
	}
}

int console_usb_init(void)
{
	const struct shell *sh = shell_backend_uart_get_ptr();

	if (sh == NULL || !device_is_ready(s_cdc)) {
		LOG_WRN("console_usb: no shell or cdc_acm_uart1 not ready");
		return -ENODEV;
	}
	int rc = a2k_usbd_enable();

	if (rc != 0) {
		LOG_ERR("console_usb: usbd enable failed (%d)", rc);
		return rc;
	}
	if (a2k_usbd_hantek_mode()) {
		LOG_INF("console_usb: Hantek USB mode has no console port");
		return -ENODEV;
	}
	struct shell_transport *t = (struct shell_transport *)sh->iface;
	struct shell_uart_common *common = t->ctx;

	s_handler = common->handler;
	s_ctx = common->context;
	s_api = shell_uart_transport_api;
	s_api.write = mirror_write;
	s_api.read = mirror_read;
	uart_irq_callback_set(s_cdc, cdc_irq);
#ifdef CONFIG_AW2_SHELL_UART_RING
	aw2_console_mirror_set(cdc_put); /* log bytes follow the shell onto CDC, in order */
#endif
	uart_irq_rx_enable(s_cdc);
	t->api = &s_api;
	LOG_INF("console_usb: shell and logs on USB CDC ACM 1");
	return 0;
}
