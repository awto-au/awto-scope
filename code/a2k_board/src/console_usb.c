/* One shell, two ports: USART1 transport wrapped so TX also goes to CDC ACM 1, RX from either. */
#include "a2k_board/console_usb.h"

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell_uart.h>
#include <zephyr/usb/usb_device.h>

LOG_MODULE_REGISTER(console_usb, LOG_LEVEL_INF);

/* No-progress limit while the host holds DTR: the 64 B/ms bulk drain frees a slot within a frame; 10 ms ends a stuck host. */
#define TX_STALL_MS 10

static const struct device *const s_cdc = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart1));
static struct shell_transport_api s_api;
static shell_transport_handler_t s_handler;
static void *s_ctx;

static bool host_open(void)
{
	uint32_t dtr = 0;

	return uart_line_ctrl_get(s_cdc, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr;
}

/* Drops when no host has the port open, so a bare device never blocks the shell. */
static void cdc_put(const uint8_t *data, size_t len)
{
	bool open = host_open();
	int stall_ms = 0;

	while (len > 0) {
		int n = uart_fifo_fill(s_cdc, data, len);

		data += n;
		len -= n;
		if (len == 0 || !open) {
			break;
		}
		if (n > 0) {
			stall_ms = 0;
		} else if (++stall_ms > TX_STALL_MS) {
			break;
		} else {
			k_msleep(1);
		}
	}
}

static int mirror_write(const struct shell_transport *t, const void *data, size_t length,
			size_t *cnt)
{
	int rc = shell_uart_transport_api.write(t, data, length, cnt);

	cdc_put(data, length);
	return rc;
}

static int mirror_read(const struct shell_transport *t, void *data, size_t length, size_t *cnt)
{
	int rc = shell_uart_transport_api.read(t, data, length, cnt);

	if (rc == 0 && *cnt == 0) {
		int n = uart_fifo_read(s_cdc, data, length);

		*cnt = n > 0 ? n : 0;
	}
	return rc;
}

static void cdc_irq(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uart_irq_update(dev);
	if (uart_irq_rx_ready(dev)) {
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
	int rc = usb_enable(NULL);

	if (rc != 0 && rc != -EALREADY) {
		LOG_ERR("console_usb: usb_enable failed (%d)", rc);
		return rc;
	}
	struct shell_transport *t = (struct shell_transport *)sh->iface;
	struct shell_uart_common *common = t->ctx;

	s_handler = common->handler;
	s_ctx = common->context;
	s_api = shell_uart_transport_api;
	s_api.write = mirror_write;
	s_api.read = mirror_read;
	uart_irq_callback_set(s_cdc, cdc_irq);
	uart_irq_rx_enable(s_cdc);
	t->api = &s_api;
	LOG_INF("console_usb: shell and logs on USB CDC ACM 1");
	return 0;
}
