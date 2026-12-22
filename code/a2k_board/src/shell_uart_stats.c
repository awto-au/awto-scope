/* `uart` shell: console UART ring counters. */
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/shell_uart_ring.h"

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	struct aw2_uart_stats a;

	aw2_uart_stats_get(&a);
	shell_print(sh, "ring %u B, rx_total %u, ring hwm %u", CONFIG_AW2_SHELL_UART_RING_SIZE, a.rx_total, a.hwm);
	shell_print(sh, "ovf_events %u, ovf_bytes %u", a.ovf_events, a.ovf_bytes);
	shell_print(sh, "ORE %u, FE %u, NE %u, dma_err %u", a.ore, a.fe, a.ne, a.dma_err);
	shell_print(sh, "tx_total %u, tx_dma_err %u, tx ring %u B hwm %u, tx_short %u", a.tx_total,
		    a.tx_dma_err, CONFIG_AW2_SHELL_UART_TX_SIZE, a.tx_hwm, a.tx_short);
	shell_print(sh, "log_bytes %u, log_dropped %u, log_isr_drop %u", a.log_bytes,
		    a.log_dropped, a.log_isr_drop);
	return 0;
}

static int cmd_clear(const struct shell *sh, size_t argc, char **argv)
{
	aw2_uart_stats_clear();
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(uart_cmds,
	SHELL_CMD(stats, NULL, "RX/TX ring and USART error counters", cmd_stats),
	SHELL_CMD(clear, NULL, "zero the counters", cmd_clear),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(uart, &uart_cmds, "console UART", NULL);
