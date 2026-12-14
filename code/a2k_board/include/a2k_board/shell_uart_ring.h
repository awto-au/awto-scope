/* Console UART RX ring and TX DMA counters (src/shell_uart_ring.c). */
#pragma once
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
};

void aw2_uart_stats_get(struct aw2_uart_stats *out);
