/* Shell transport on USART1: circular RX DMA ring (IDLE/HT/TC advance the write index),
 * normal-mode TX DMA fed from a ring_buf. Replaces the stock shell_uart backend (awto-2000#250). */
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/dma/dma_stm32.h>
#include <zephyr/dt-bindings/dma/stm32_dma.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_uart.h>
#include "a2k_board/shell_uart_ring.h"
#include <zephyr/sys/ring_buffer.h>
#include <stm32_ll_usart.h>

#define SH_NODE DT_CHOSEN(zephyr_shell_uart)
#define DMA_DEV DEVICE_DT_GET(DT_DMAS_CTLR_BY_NAME(SH_NODE, rx))
#define DMA_CH  DT_DMAS_CELL_BY_NAME(SH_NODE, rx, channel)
#define DMA_CFG DT_DMAS_CELL_BY_NAME(SH_NODE, rx, channel_config)
#define TX_CH   DT_DMAS_CELL_BY_NAME(SH_NODE, tx, channel)
#define TX_CFG  DT_DMAS_CELL_BY_NAME(SH_NODE, tx, channel_config)
#define USART   ((USART_TypeDef *)DT_REG_ADDR(SH_NODE))

/* Blocking-path wait for a full ring plus the DR and shifter bytes: (size + 1) * 10 bit times * 1.25 */
#define TX_LIMIT_US ((uint32_t)(((uint64_t)(CONFIG_AW2_SHELL_UART_TX_SIZE + 1) * 10 * 5 * 1000000ULL) / \
				(4ULL * DT_PROP(SH_NODE, current_speed)) + 1))

/* Log writer wait for one TX chunk to free space. Worst case 96 B x 10 bit / 6 Mbaud = 160 us,
 * tick granularity is 1 ms. On expiry the rest of the line is dropped and counted. */
#define LOG_WAIT_MS 2

#define RING_SIZE CONFIG_AW2_SHELL_UART_RING_SIZE
#define RING_MASK (RING_SIZE - 1)
BUILD_ASSERT(IS_POWER_OF_TWO(RING_SIZE), "ring size must be a power of two");

static struct {
	struct shell_uart_common common; /* first: console_usb.c casts ctx to this */
	struct ring_buf tx_rb;
	uint32_t tx_len;   /* bytes claimed by the DMA transfer in flight */
	uint32_t tx_total; /* bytes the TX DMA has sent */
	bool tx_busy;
	struct k_sem tx_space; /* given when a TX chunk frees ring space; log writers only wait on it */
	uint8_t tx_buf[CONFIG_AW2_SHELL_UART_TX_SIZE];
	uint8_t rx[RING_SIZE] __aligned(4);
	void (*mirror)(const uint8_t *data, size_t len); /* USB CDC copy of the log bytes */
	bool ready; /* sh_init done: TX DMA usable */
	bool panic; /* fatal error: no DMA, no mirror */
	uint32_t last_idx; /* DMA write index at the last sync */
	uint32_t wr_total; /* bytes the DMA has written, unwrapped */
	uint32_t rd_total; /* bytes the shell has consumed, unwrapped */
	struct aw2_uart_stats st;
} s;

static uint32_t ring_sync(void)
{
	struct dma_status ds;
	unsigned int key = irq_lock();
	uint32_t delta = 0;

	if (dma_get_status(DMA_DEV, DMA_CH, &ds) == 0) {
		uint32_t idx = (RING_SIZE - ds.pending_length) & RING_MASK;

		delta = (idx - s.last_idx) & RING_MASK;
		s.last_idx = idx;
		s.wr_total += delta;
	}
	irq_unlock(key);
	return delta;
}

static void rx_signal(void)
{
	if (ring_sync() != 0 && s.common.handler != NULL) {
		s.common.handler(SHELL_TRANSPORT_EVT_RX_RDY, s.common.context);
	}
}

static void dma_cb(const struct device *dev, void *user, uint32_t ch, int status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user);
	ARG_UNUSED(ch);
	if (status < 0) {
		s.st.dma_err++;
	}
	rx_signal();
}

static void tx_done(bool ok)
{
	ring_buf_get_finish(&s.tx_rb, s.tx_len);
	if (ok) {
		s.tx_total += s.tx_len;
	} else {
		s.st.tx_dma_err++;
	}
	s.tx_len = 0;
	s.tx_busy = false;
	k_sem_give(&s.tx_space);
}

/* Starts the largest contiguous chunk if the channel is idle; any context. */
static void tx_kick(void)
{
	unsigned int key = irq_lock();
	uint8_t *p;
	uint32_t len;

	while (!s.tx_busy && !ring_buf_is_empty(&s.tx_rb)) {
		len = ring_buf_get_claim(&s.tx_rb, &p, UINT32_MAX);
		s.tx_len = len;
		s.tx_busy = true;
		if (dma_reload(DMA_DEV, TX_CH, (uint32_t)p, (uint32_t)&USART->DR, len) == 0) {
			break;
		}
		tx_done(false);
	}
	irq_unlock(key);
}

static void tx_dma_cb(const struct device *dev, void *user, uint32_t ch, int status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user);
	ARG_UNUSED(ch);
	if (status > 0 || !s.tx_busy) {
		return;
	}
	tx_done(status == 0);
	tx_kick();
	s.common.handler(SHELL_TRANSPORT_EVT_TX_RDY, s.common.context);
}

/* Panic/blocking path: finish the in-flight DMA with IRQs off, then flush the ring byte-wise. */
static void tx_drain_blocking(void)
{
	unsigned int key = irq_lock();
	struct dma_status ds;
	uint32_t waited = 0;
	uint8_t *p;
	uint32_t len;

	if (s.tx_busy) {
		while (waited < TX_LIMIT_US && dma_get_status(DMA_DEV, TX_CH, &ds) == 0 &&
		       ds.pending_length != 0) {
			k_busy_wait(1);
			waited++;
		}
		(void)dma_stop(DMA_DEV, TX_CH);
		tx_done(waited < TX_LIMIT_US);
	}
	while ((len = ring_buf_get_claim(&s.tx_rb, &p, UINT32_MAX)) != 0) {
		for (uint32_t i = 0; i < len; i++) {
			uart_poll_out(s.common.dev, p[i]);
		}
		s.tx_total += len;
		ring_buf_get_finish(&s.tx_rb, len);
	}
	irq_unlock(key);
}

/* IRQs off for the whole call so no DMA chunk can start between the drain and the bytes. */
static void tx_blocking_put(const uint8_t *data, size_t len)
{
	const struct device *dev = DEVICE_DT_GET(SH_NODE);
	unsigned int key = irq_lock();

	if (s.ready) {
		tx_drain_blocking();
	}
	for (size_t i = 0; i < len; i++) {
		uart_poll_out(dev, data[i]);
	}
	s.tx_total += len;
	irq_unlock(key);
}

/* A waiting log writer needs the DMA IRQ and the scheduler: thread context, IRQs unmasked. */
bool aw2_console_log_can_wait(void)
{
	unsigned int key = irq_lock();
	bool unlocked = arch_irq_unlocked(key);

	irq_unlock(key);
	return unlocked && !k_is_in_isr() && !k_is_pre_kernel() && s.ready && !s.panic &&
	       !s.common.blocking_tx;
}

/* Log path: same TX ring as the shell, so a log line never lands inside a DMA chunk. */
void aw2_console_log_write(const uint8_t *data, size_t len)
{
	size_t off = 0;
	unsigned int key;

	if (!s.ready || s.panic || s.common.blocking_tx) {
		key = irq_lock();
		tx_blocking_put(data, len);
		s.st.log_bytes += len;
		irq_unlock(key);
		return;
	}
	while (true) {
		key = irq_lock();
		off += ring_buf_put(&s.tx_rb, data + off, len - off);
		tx_kick();
		irq_unlock(key);
		if (off == len) {
			break;
		}
		/* Never drain the DMA from here: it eats the shell's TX_RDY. Wait for the IRQ instead. */
		if (!aw2_console_log_can_wait() || k_sem_take(&s.tx_space, K_MSEC(LOG_WAIT_MS)) != 0) {
			s.st.log_dropped += len - off;
			break;
		}
	}
	key = irq_lock();
	if (s.mirror != NULL) {
		s.mirror(data, len);
	}
	s.st.log_bytes += len;
	irq_unlock(key);
}

bool aw2_console_log_isr_drop(void)
{
	if (s.panic) {
		return false;
	}
	s.st.log_isr_drop++;
	return true;
}

void aw2_console_log_panic(void)
{
	if (s.ready && !s.panic) {
		tx_drain_blocking();
	}
	s.panic = true;
}

void aw2_console_mirror_set(void (*fn)(const uint8_t *data, size_t len))
{
	s.mirror = fn;
}

static void uart_isr(const struct device *dev, void *user)
{
	uint32_t sr = USART->SR;

	ARG_UNUSED(dev);
	ARG_UNUSED(user);
	s.st.ore += !!(sr & USART_SR_ORE);
	s.st.fe += !!(sr & USART_SR_FE);
	s.st.ne += !!(sr & USART_SR_NE);
	if (sr & USART_SR_IDLE) {
		/* SR then DR clears IDLE; if RXNE is set the DMA's DR read completes it */
		if (!(sr & USART_SR_RXNE)) {
			(void)USART->DR;
		}
		rx_signal();
	}
}

static int rx_start(void)
{
	struct dma_block_config blk = {
		.source_address = (uint32_t)&USART->DR,
		.dest_address = (uint32_t)s.rx,
		.block_size = RING_SIZE,
		.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.source_reload_en = 1,
		.dest_reload_en = 1,
	};
	struct dma_config cfg = {
		.channel_direction = PERIPHERAL_TO_MEMORY,
		.source_data_size = 1,
		.dest_data_size = 1,
		.source_burst_length = 1,
		.dest_burst_length = 1,
		.block_count = 1,
		.head_block = &blk,
		.dma_callback = dma_cb,
		.channel_priority = STM32_DMA_CONFIG_PRIORITY(DMA_CFG),
	};
	int rc;

	if (!device_is_ready(DMA_DEV)) {
		return -ENODEV;
	}
	rc = dma_config(DMA_DEV, DMA_CH, &cfg);
	if (rc == 0) {
		(void)USART->SR;
		(void)USART->DR;
		LL_USART_EnableDMAReq_RX(USART);
		LL_USART_EnableIT_ERROR(USART);
		LL_USART_EnableIT_IDLE(USART);
		rc = dma_start(DMA_DEV, DMA_CH);
	}
	return rc;
}

static int tx_start(void)
{
	struct dma_block_config blk = {
		.source_address = (uint32_t)s.tx_buf,
		.dest_address = (uint32_t)&USART->DR,
		.block_size = 1,
		.source_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config cfg = {
		.channel_direction = MEMORY_TO_PERIPHERAL,
		.source_data_size = 1,
		.dest_data_size = 1,
		.source_burst_length = 1,
		.dest_burst_length = 1,
		.block_count = 1,
		.head_block = &blk,
		.dma_callback = tx_dma_cb,
		.channel_priority = STM32_DMA_CONFIG_PRIORITY(TX_CFG),
	};
	int rc = dma_config(DMA_DEV, TX_CH, &cfg);

	if (rc == 0) {
		LL_USART_EnableDMAReq_TX(USART);
	}
	return rc;
}

static int sh_init(const struct shell_transport *t, const void *config,
		   shell_transport_handler_t handler, void *context)
{
	const struct device *dev = config;

	s.common.dev = dev;
	s.common.handler = handler;
	s.common.context = context;
	ring_buf_init(&s.tx_rb, sizeof(s.tx_buf), s.tx_buf);
	k_sem_init(&s.tx_space, 0, 1);
	s.tx_busy = false;
	s.tx_len = 0;
	uart_irq_callback_user_data_set(dev, uart_isr, NULL);
	int rc = tx_start();

	rc = rc != 0 ? rc : rx_start();
	s.ready = rc == 0;
	return rc;
}

static int sh_uninit(const struct shell_transport *t)
{
	tx_drain_blocking();
	s.ready = false;
	/* shifter empty before the caller changes baud or power; bounded by one byte time x1.25 */
	for (uint32_t us = 0; !(USART->SR & USART_SR_TC) && us < TX_LIMIT_US; us++) {
		k_busy_wait(1);
	}
	LL_USART_DisableDMAReq_TX(USART);
	LL_USART_DisableIT_IDLE(USART);
	LL_USART_DisableIT_ERROR(USART);
	LL_USART_DisableDMAReq_RX(USART);
	return dma_stop(DMA_DEV, DMA_CH);
}

static int sh_enable(const struct shell_transport *t, bool blocking)
{
	s.common.blocking_tx = blocking;
	return 0;
}

static int sh_write(const struct shell_transport *t, const void *data, size_t len, size_t *cnt)
{
	uint32_t used;
	unsigned int key;

	if (s.common.blocking_tx || s.panic) {
		tx_blocking_put(data, len);
		*cnt = len;
		s.common.handler(SHELL_TRANSPORT_EVT_TX_RDY, s.common.context);
		return 0;
	}
	key = irq_lock(); /* log writers share the ring */
	*cnt = ring_buf_put(&s.tx_rb, data, len);
	irq_unlock(key);
	if (*cnt < len) {
		s.st.tx_short++;
	}
	used = ring_buf_size_get(&s.tx_rb);
	if (used > s.st.tx_hwm) {
		s.st.tx_hwm = used;
	}
	tx_kick();
	return 0;
}

static int sh_read(const struct shell_transport *t, void *data, size_t len, size_t *cnt)
{
	uint8_t *out = data;
	unsigned int key;
	uint32_t wr, rd, avail, n, pos;

	ring_sync();
	key = irq_lock();
	wr = s.wr_total;
	rd = s.rd_total;
	irq_unlock(key);

	avail = wr - rd;
	if (avail > RING_SIZE) {
		/* writer lapped the reader: keep the newest half, clear of the writer */
		s.st.ovf_events++;
		s.st.ovf_bytes += avail - RING_SIZE / 2;
		rd = wr - RING_SIZE / 2;
		avail = RING_SIZE / 2;
	}
	if (avail > s.st.hwm) {
		s.st.hwm = avail;
	}
	n = MIN(avail, len);
	pos = rd & RING_MASK;
	for (uint32_t i = 0; i < n; i++) {
		out[i] = s.rx[(pos + i) & RING_MASK];
	}
	ring_sync();
	if (s.wr_total - rd > RING_SIZE) {
		s.st.ovf_events++; /* writer lapped during the copy: the copy may be torn */
	}
	s.rd_total = rd + n;
	*cnt = n;
	return 0;
}

const struct shell_transport_api shell_uart_transport_api = {
	.init = sh_init,
	.uninit = sh_uninit,
	.enable = sh_enable,
	.write = sh_write,
	.read = sh_read,
};

static struct shell_transport transport = {
	.api = &shell_uart_transport_api,
	.ctx = &s,
};

SHELL_DEFINE(shell_uart, "uart:~$ ", &transport, 0, 0, SHELL_FLAG_OLF_CRLF);

static int enable_shell(void)
{
	static const struct shell_backend_config_flags flags = SHELL_DEFAULT_BACKEND_CONFIG_FLAGS;
	const struct device *dev = DEVICE_DT_GET(SH_NODE);

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	return shell_init(&shell_uart, dev, flags, false, 0);
}
SYS_INIT(enable_shell, POST_KERNEL, CONFIG_AW2_SHELL_UART_RING_INIT_PRIORITY);

const struct shell *shell_backend_uart_get_ptr(void)
{
	return &shell_uart;
}

void aw2_uart_stats_get(struct aw2_uart_stats *out)
{
	ring_sync();
	*out = s.st;
	out->rx_total = s.wr_total;
	out->tx_total = s.tx_total;
}

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	struct aw2_uart_stats a;

	aw2_uart_stats_get(&a);
	shell_print(sh, "ring %u B, rx_total %u, ring hwm %u", RING_SIZE, a.rx_total, a.hwm);
	shell_print(sh, "ovf_events %u, ovf_bytes %u", a.ovf_events, a.ovf_bytes);
	shell_print(sh, "ORE %u, FE %u, NE %u, dma_err %u", a.ore, a.fe, a.ne, a.dma_err);
	shell_print(sh, "tx_total %u, tx_dma_err %u, tx ring %u B hwm %u, tx_short %u", a.tx_total,
		    a.tx_dma_err, ring_buf_capacity_get(&s.tx_rb), a.tx_hwm, a.tx_short);
	shell_print(sh, "log_bytes %u, log_dropped %u, log_isr_drop %u", a.log_bytes,
		    a.log_dropped, a.log_isr_drop);
	return 0;
}

static int cmd_clear(const struct shell *sh, size_t argc, char **argv)
{
	unsigned int key = irq_lock();

	memset(&s.st, 0, sizeof(s.st));
	irq_unlock(key);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(uart_cmds,
	SHELL_CMD(stats, NULL, "RX/TX ring and USART error counters", cmd_stats),
	SHELL_CMD(clear, NULL, "zero the counters", cmd_clear),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(uart, &uart_cmds, "console UART", NULL);
