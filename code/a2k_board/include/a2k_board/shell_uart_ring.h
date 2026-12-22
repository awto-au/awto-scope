/* Console UART RX ring and TX DMA counters (src/shell_uart_ring.c). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct aw2_uart_stats {
	uint32_t rx_total;   /* bytes the DMA wrote */
	uint32_t hwm;        /* most bytes pending at one read */
	uint32_t ovf_events; /* writer lapped the reader */
	uint32_t ovf_bytes;  /* bytes dropped by those laps */
	uint32_t ore, fe, ne; /* USART error flags seen in the ISR */
	uint32_t dma_err;
	uint32_t tx_total;   /* bytes sent (DMA + blocking path) */
	uint32_t tx_dma_err; /* TX DMA errors or blocking-path timeouts */
	uint32_t tx_hwm;     /* most bytes queued in the TX ring */
	uint32_t tx_short;   /* writes the ring only partly took (shell retries) */
	uint32_t log_bytes;   /* bytes the log backend wrote */
	uint32_t log_dropped; /* log bytes the TX ring could not hold (dropped) */
	uint32_t log_isr_drop; /* log messages raised in an ISR and dropped (no stack to format) */
};

void aw2_uart_stats_get(struct aw2_uart_stats *out);
void aw2_uart_stats_clear(void);

/* Log backend entry points (src/log_console.c): same TX ring and USB mirror as the shell. */
void aw2_console_log_write(const uint8_t *data, size_t len);
void aw2_console_log_panic(void);
bool aw2_console_log_can_wait(void); /* thread context, IRQs on, ring live: a log write may block */
bool aw2_console_log_isr_drop(void); /* true: drop this ISR-context message (not after panic) */
void aw2_console_mirror_set(void (*fn)(const uint8_t *data, size_t len));
