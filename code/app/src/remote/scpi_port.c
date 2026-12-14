/* SCPI transports: USB CDC ACM (cdc_acm_uart0) and the `scpi` shell command. */
#include "remote/scpi_port.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/usb_cdc_stats.h"
#include "a2k_board/console_usb.h"

#include <ctype.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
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

/* Longest wait for the host to free TX space before a reply is dropped; the host's pending IN URB frees a packet per 1 ms frame, so 100 ms = host not reading. */
#define TX_STALL_MS 100
/* One FS packet: the CDC RX ring is flow-controlled by NAK, so this only needs to hold one. */
#define RX_RING_SIZE 64

static const struct device *const s_cdc = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart0));
static struct scpi_port s_usb;
static struct usb_cdc_stats s_st;
RING_BUF_DECLARE(s_rx, RX_RING_SIZE);
static K_SEM_DEFINE(s_rx_sem, 0, 1);
static K_SEM_DEFINE(s_tx_sem, 0, 1);
static volatile bool s_rx_throttled;
static K_THREAD_STACK_DEFINE(s_usb_stack, USB_STACK_SIZE);
static struct k_thread s_usb_thread;

const struct usb_cdc_stats *scpi_usb_stats(void)
{
	return &s_st;
}

/* Runs in the SCPI thread: waits for TX space so a reply is never cut short while the host reads. */
static void usb_out(void *arg, const char *data, size_t len)
{
	ARG_UNUSED(arg);
	const uint8_t *p = (const uint8_t *)data;
	uint32_t dtr = 0;

	if (uart_line_ctrl_get(s_cdc, UART_LINE_CTRL_DTR, &dtr) != 0 || !dtr) {
		s_st.tx_drop_closed += len;   /* no host: nothing drains the ring, never block */
		return;
	}

	while (len > 0) {
		int n = uart_fifo_fill(s_cdc, p, len);

		if (n > 0) {
			p += n;
			len -= n;
			s_st.tx_bytes += n;
			continue;
		}
		k_sem_reset(&s_tx_sem);
		uart_irq_tx_enable(s_cdc);
		if (k_sem_take(&s_tx_sem, K_MSEC(TX_STALL_MS)) != 0) {
			uart_irq_tx_disable(s_cdc);
			s_st.tx_drop_full += len;
			return;
		}
	}
}

static void usb_irq(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t buf[RX_RING_SIZE];

	uart_irq_update(dev);
	if (uart_irq_tx_ready(dev)) {
		uart_irq_tx_disable(dev);
		k_sem_give(&s_tx_sem);
	}
	while (uart_irq_rx_ready(dev)) {
		uint32_t space = ring_buf_space_get(&s_rx);

		if (space == 0) {   /* leave it in the CDC ring: the OUT endpoint NAKs, nothing is lost */
			s_rx_throttled = true;
			s_st.rx_throttled++;
			break;
		}
		int n = uart_fifo_read(dev, buf, MIN(sizeof(buf), space));

		if (n <= 0) {
			break;
		}
		ring_buf_put(&s_rx, buf, n);
		s_st.rx_bytes += n;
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

/* ── shell: `usb stats` ── */

static void print_port(const struct shell *sh, const char *name, const struct usb_cdc_stats *s)
{
	shell_print(sh, "%s rx=%u tx=%u tx_drop_full=%u tx_drop_closed=%u tx_hwm=%u rx_throttled=%u",
		    name, s->rx_bytes, s->tx_bytes, s->tx_drop_full, s->tx_drop_closed, s->tx_hwm,
		    s->rx_throttled);
}

static int cmd_usb_stats(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	print_port(sh, "acm0(scpi)   ", &s_st);
#if defined(CONFIG_AW2_CONSOLE_USB)
	print_port(sh, "acm1(console)", console_usb_stats());
#endif
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_usb, SHELL_CMD(stats, NULL, "CDC ACM per-port byte and drop counters", cmd_usb_stats), SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(usb, &sub_usb, "USB CDC ACM ports", NULL);
