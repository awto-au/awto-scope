/* Burst timing report for the SRAM load (shell only). */
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <stm32_ll_spi.h>
#include "machxo2_priv.h"

#ifdef MX2_LOAD_ACTIVE

void burst_probe_report(const struct shell *sh, const struct burst_probe *bp, uint32_t bytes,
			uint32_t burst_us)
{
	static const struct stm32_pclken pclk = STM32_CLOCK_INFO(0, DT_NODELABEL(spi1));
	if (!sh) {
		return;
	}
	SPI_TypeDef *spi = (SPI_TypeDef *)DT_REG_ADDR(DT_NODELABEL(spi1));
	uint32_t apb = 0, div = 2U << ((spi->CR1 & SPI_CR1_BR_Msk) >> SPI_CR1_BR_Pos);
	uint32_t wire_us;

	(void)clock_control_get_rate(DEVICE_DT_GET(DT_NODELABEL(rcc)), (clock_control_subsys_t)&pclk, &apb);
	wire_us = apb ? (uint32_t)(((uint64_t)bytes * 8 * div * 1000000ULL) / apb) : 0;
	shell_print(sh, "fpga: burst spi1 %u Hz (APB %u / %u, dma %s), wire %u us, measured %u us, prio %d",
		    apb / div, apb, div, IS_ENABLED(CONFIG_SPI_STM32_DMA) ? "cfg" : "off", wire_us, burst_us,
		    k_thread_priority_get(k_current_get()));
#ifdef CONFIG_SCHED_THREAD_USAGE
	k_thread_runtime_stats_t me, all;

	k_thread_runtime_stats_get(k_current_get(), &me);
	k_thread_runtime_stats_all_get(&all);
	uint32_t own = k_cyc_to_us_ceil32(me.execution_cycles - bp->me.execution_cycles);
	uint32_t idle = k_cyc_to_us_ceil32(all.idle_cycles - bp->all.idle_cycles);

	shell_print(sh, "fpga: burst own cpu %u us, idle %u us, other threads/ISR/lock wait %u us",
		    own, idle, burst_us > own + idle ? burst_us - own - idle : 0);
#else
	ARG_UNUSED(bp);
#endif
}

#endif
