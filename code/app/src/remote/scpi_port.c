/* SCPI transports: USB CDC ACM (cdc_acm_uart0) and the `scpi` shell command. */
#include "remote/scpi_port.h"
#include "a2k_board/unit_id.h"
#include "fw_version.h"
#include "a2k_board/usb_cdc_stats.h"
#include "a2k_board/console_usb.h"
#include "a2k_board/usbd_dev.h"
#include "a2k/util/fmt_real.h"

#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/ring_buffer.h>

LOG_MODULE_REGISTER(scpi, LOG_LEVEL_INF);

BUILD_ASSERT(!IS_ENABLED(CONFIG_AW2_USB_DIAG), "usb_diag and SCPI both own cdc_acm_uart0");

/* SCPI number text: 6 significant digits, as printf("%g"). */
size_t a2k_scpi_real_to_str(float v, char *s, size_t n)
{
	return a2k_fmt_g(s, n, v, 6);
}

#define IDN_MAKER   "awto"
#define IDN_VERSION fw_ver_idn

static size_t port_write(scpi_t *ctx, const char *data, size_t len)
{
	struct scpi_port *p = ctx->user_context;

	p->out(p->arg, data, len);
	return len;
}

static scpi_interface_t s_iface = {
	.write = port_write,
};

void scpi_port_init(struct scpi_port *p, void (*out)(void *arg, const char *data, size_t len), char *in,
		    size_t in_len)
{
	SCPI_Init(&p->ctx, scpi_cmds, &s_iface, scpi_units_def, IDN_MAKER, unit_id_model(),
		  unit_id_serial(),
		  IDN_VERSION, in, in_len, p->errq, ARRAY_SIZE(p->errq));
	p->ctx.user_context = p;
	p->out = out;
}

/* ── USB CDC ACM ─────────────────────────────────────────────────────── */

#define USB_STACK_SIZE 1680   /* 1.25 x measured peak, awto-2000#292 */
/* Above capture (5) and the UI (main 6): replies never wait out a render (awto-2000#289) */
#define USB_PRIORITY   4

/* Longest wait for the host to free TX space before a reply is dropped; the host's pending IN URB frees a packet per USB frame, so expiry = host not reading. */
#define TX_STALL_MS 100
/* One FS packet: the CDC RX ring is flow-controlled by NAK, so this only needs to hold one. */
#define RX_RING_SIZE 64
/* One FS packet: usb_out blocks until it drains, so a bigger ring only costs RAM. */
#define TX_RING_SIZE 64

static const struct device *const s_cdc = DEVICE_DT_GET(DT_NODELABEL(cdc_acm_uart0));
static struct scpi_port s_usb;
static char s_usb_in[SCPI_PORT_INPUT_LEN];
static struct usb_cdc_stats s_st;
RING_BUF_DECLARE(s_rx, RX_RING_SIZE);
RING_BUF_DECLARE(s_scpi_tx, TX_RING_SIZE);
static K_SEM_DEFINE(s_rx_sem, 0, 1);
static K_SEM_DEFINE(s_tx_sem, 0, 1);
static volatile bool s_rx_throttled;
static K_THREAD_STACK_DEFINE(s_usb_stack, USB_STACK_SIZE);
static struct k_thread s_usb_thread;

const struct usb_cdc_stats *scpi_usb_stats(void)
{
	return &s_st;
}

/* Runs in the SCPI thread (sole writer of s_scpi_tx): waits for ring space so a reply is never cut short while the host reads. */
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
		k_sem_reset(&s_tx_sem);
		uint32_t n = ring_buf_put(&s_scpi_tx, p, len);

		p += n;
		len -= n;
		s_st.tx_hwm = MAX(s_st.tx_hwm, ring_buf_size_get(&s_scpi_tx));
		uart_irq_tx_enable(s_cdc);
		if (len > 0 && k_sem_take(&s_tx_sem, K_MSEC(TX_STALL_MS)) != 0) {
			s_st.tx_drop_full += len;
			return;
		}
	}
}

/* device_next CDC ACM: uart_fifo_fill only from this callback, which sends what was filled on return. */
static void usb_tx_drain(const struct device *dev)
{
	uint8_t *p;
	uint32_t len;

	while ((len = ring_buf_get_ptr(&s_scpi_tx, &p, 0)) > 0) {
		int n = uart_fifo_fill(dev, p, len);

		ring_buf_consume(&s_scpi_tx, n > 0 ? n : 0);
		s_st.tx_bytes += n > 0 ? n : 0;
		if (n < (int)len) {
			k_sem_give(&s_tx_sem);
			return;
		}
	}
	uart_irq_tx_disable(dev);
	if (!ring_buf_is_empty(&s_scpi_tx)) {
		uart_irq_tx_enable(dev);   /* put raced the disable */
	}
	k_sem_give(&s_tx_sem);
}

static void usb_irq(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t buf[RX_RING_SIZE];

	uart_irq_update(dev);
	if (uart_irq_tx_ready(dev)) {
		usb_tx_drain(dev);
	}
	while (uart_irq_rx_ready(dev)) {
		uint32_t space = ring_buf_space_get(&s_rx);

		if (space == 0) {   /* leave it in the CDC ring: the OUT endpoint NAKs, nothing is lost */
			/* device_next re-runs this callback while RX is enabled and data is pending: disable, or sysworkq spins */
			uart_irq_rx_disable(dev);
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

/* After an input-buffer overrun the parser has lost the line start: drop input up to the next LF
 * so the tail is not parsed as commands (-101 / -350 cascade). */
static void feed_usb(char *buf, uint32_t n)
{
	static bool discard;
	scpi_buffer_t *b = &s_usb.ctx.buffer;

	if (discard) {
		char *lf = memchr(buf, '\n', n);

		if (!lf) {
			return;
		}
		n -= lf + 1 - buf;
		buf = lf + 1;
		discard = false;
	}
	if (n > 0) {
		discard = n > b->length - b->position - 1;   /* SCPI_Input pushes -363 and resets */
		SCPI_Input(&s_usb.ctx, buf, (int)n);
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
			feed_usb(buf, n);
			if (s_rx_throttled) {   /* ring has room again: resume, the callback picks up what the CDC ring held */
				s_rx_throttled = false;
				uart_irq_rx_enable(s_cdc);
			}
		}
	}
}

int scpi_usb_init(void)
{
	if (!device_is_ready(s_cdc)) {
		LOG_WRN("scpi: cdc_acm_uart0 not ready");
		return -ENODEV;
	}
	int rc = a2k_usbd_enable();

	if (rc != 0) {
		LOG_ERR("scpi: usbd enable failed (%d)", rc);
		return rc;
	}
	scpi_port_init(&s_usb, usb_out, s_usb_in, sizeof(s_usb_in));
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
static char s_sh_in[CONFIG_SHELL_CMD_BUFF_SIZE];   /* the longest line the shell hands over */

struct scope_frame *scpi_shell_frame(void)
{
	return &s_sh.frame;
}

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
		scpi_port_init(&s_sh, sh_out, s_sh_in, sizeof(s_sh_in));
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
