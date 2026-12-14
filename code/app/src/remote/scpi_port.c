/* SCPI transports: USB CDC ACM (cdc_acm_uart0) and the `scpi` shell command. */
#include "remote/scpi_port.h"
#include "a2k_board/unit_id.h"

#include <ctype.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/usb/usb_device.h>

LOG_MODULE_REGISTER(scpi, LOG_LEVEL_INF);

BUILD_ASSERT(!IS_ENABLED(CONFIG_AW2_USB_DIAG), "usb_diag and SCPI both own cdc_acm_uart0");

#define IDN_MAKER   "awto"
#define IDN_VERSION "aw2-0.1"

static size_t port_write(scpi_t *ctx, const char *data, size_t len)
{
	struct scpi_port *p = ctx->user_context;

	p->out(p->arg, data, len);
	return len;
}

static scpi_interface_t s_iface = {
	.write = port_write,
};

void scpi_port_init(struct scpi_port *p, void (*out)(void *arg, const char *data, size_t len))
{
	SCPI_Init(&p->ctx, scpi_cmds, &s_iface, scpi_units_def, IDN_MAKER, unit_id_model(),
		  unit_id_serial(),
		  IDN_VERSION, p->in, sizeof(p->in), p->errq, ARRAY_SIZE(p->errq));
	p->ctx.user_context = p;
	p->out = out;
}

/* ── USB CDC ACM ─────────────────────────────────────────────────────── */

#define USB_STACK_SIZE 1536   /* 1.25 x measured peak, awto-2000#235 */
#define USB_PRIORITY   K_LOWEST_APPLICATION_THREAD_PRIO

static const struct device *const s_cdc = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart0));
static struct scpi_port s_usb;
RING_BUF_DECLARE(s_rx, SCPI_PORT_INPUT_LEN);
static K_SEM_DEFINE(s_rx_sem, 0, 1);
static K_THREAD_STACK_DEFINE(s_usb_stack, USB_STACK_SIZE);
static struct k_thread s_usb_thread;

/* Per write: ceil(len/64) frames at 64 B/ms bulk x1.25, +1 ms frame phase; on expiry drop, log. */
#define USB_BULK_BYTES_PER_MS 64

static void usb_out(void *arg, const char *data, size_t len)
{
	ARG_UNUSED(arg);
	uint32_t dtr = 0;

	if (uart_line_ctrl_get(s_cdc, UART_LINE_CTRL_DTR, &dtr) != 0 || !dtr) {
		return;   /* no host: nothing drains the ring, never block */
	}
	uint32_t limit_ms = ((len + USB_BULK_BYTES_PER_MS - 1) / USB_BULK_BYTES_PER_MS) * 5 / 4 + 1;
	int64_t t0 = k_uptime_get();
	size_t sent = 0;

	while (sent < len) {
		int n = uart_fifo_fill(s_cdc, (const uint8_t *)data + sent, len - sent);

		if (n > 0) {
			sent += n;
		} else if (k_uptime_get() - t0 > limit_ms) {
			LOG_WRN("scpi: usb tx stalled %zu/%zu B, limit %u ms, took %lld ms", sent, len,
				limit_ms, k_uptime_get() - t0);
			return;
		} else {
			k_msleep(1);
		}
	}
}

static void usb_irq(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t buf[64];   /* one full-speed bulk packet */

	uart_irq_update(dev);
	while (uart_irq_rx_ready(dev)) {
		int n = uart_fifo_read(dev, buf, sizeof(buf));

		if (n <= 0) {
			break;
		}
		if (ring_buf_put(&s_rx, buf, n) != (uint32_t)n) {
			LOG_WRN("scpi: rx overflow, input dropped");
		}
		k_sem_give(&s_rx_sem);
	}
}

static void usb_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	char buf[64];

	while (true) {
		k_sem_take(&s_rx_sem, K_FOREVER);
		uint32_t n;

		while ((n = ring_buf_get(&s_rx, (uint8_t *)buf, sizeof(buf))) > 0) {
			SCPI_Input(&s_usb.ctx, buf, (int)n);
		}
	}
}

int scpi_usb_init(void)
{
	if (!device_is_ready(s_cdc)) {
		LOG_WRN("scpi: cdc_acm_uart0 not ready");
		return -ENODEV;
	}
	int rc = usb_enable(NULL);

	if (rc != 0 && rc != -EALREADY) {
		LOG_ERR("scpi: usb_enable failed (%d)", rc);
		return rc;
	}
	scpi_port_init(&s_usb, usb_out);
	k_thread_create(&s_usb_thread, s_usb_stack, K_THREAD_STACK_SIZEOF(s_usb_stack), usb_thread,
			NULL, NULL, NULL, USB_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&s_usb_thread, "scpi_usb");
	uart_irq_callback_set(s_cdc, usb_irq);
	uart_irq_rx_enable(s_cdc);
	LOG_INF("scpi: listening on USB CDC ACM");
	return 0;
}

/* ── shell: `scpi <command line>` (UART, and Renode, which has no USB) ── */

static struct scpi_port s_sh;

/* Binary block bytes would garble the terminal: print them as \xNN. */
static void sh_out(void *arg, const char *data, size_t len)
{
	const struct shell *sh = arg;

	for (size_t i = 0; i < len; i++) {
		unsigned char c = data[i];

		if (isprint(c) || c == '\n') {
			shell_fprintf(sh, SHELL_NORMAL, "%c", c);
		} else if (c != '\r') {
			shell_fprintf(sh, SHELL_NORMAL, "\\x%02x", c);
		}
	}
}

static int cmd_scpi(const struct shell *sh, size_t argc, char **argv)
{
	static bool ready;

	if (!ready) {
		scpi_port_init(&s_sh, sh_out);
		ready = true;
	}
	if (argc < 2) {
		shell_error(sh, "usage: scpi <command line>");
		return -EINVAL;
	}
	s_sh.arg = (void *)sh;
	SCPI_Input(&s_sh.ctx, argv[1], (int)strlen(argv[1]));
	SCPI_Input(&s_sh.ctx, "\n", 1);
	return 0;
}

/* RAW: the whole rest of the line is argv[1], so quotes and ';' reach the parser intact. */
SHELL_CMD_ARG_REGISTER(scpi, NULL, "scpi <command>: run one SCPI line, e.g. scpi *IDN?", cmd_scpi, 1,
		       SHELL_OPT_ARG_RAW);
