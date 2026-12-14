/* Console UART RX ring counters (src/shell_uart_ring.c). */
#pragma once
#include <stdint.h>

struct aw2_uart_stats {
	uint32_t rx_total;   /* bytes the DMA wrote */
	uint32_t hwm;        /* most bytes pending at one read */
	uint32_t ovf_events; /* writer lapped the reader */
	uint32_t ovf_bytes;  /* bytes dropped by those laps */
	uint32_t ore, fe, ne; /* USART error flags seen in the ISR */
	uint32_t dma_err;
};

void aw2_uart_stats_get(struct aw2_uart_stats *out);
