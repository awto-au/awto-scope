/* APM32F103 above the STM32 clock limit: the register bits Zephyr's STM32F1 clock code can't set.
 * - FLASH wait states: STM32 LL caps at 2; APM32 UM FMC CTRL1 WS goes higher (undocumented).
 * - USB divider: APM32 USBDPSC is RCC_CFGR[23:22] (0 /1.5, 1 /1, 2 /2, 3 /2.5); ST only knows bit 22.
 * awto-2000#229, #282.
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/platform/hooks.h>
#include <soc.h>
#include <stm32_ll_utils.h>

#define SYSCLK_HZ CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC

/* USB needs PLL = 48/72/96/120 (MHz) (UM RCM CFG USBDPSC) */
#if SYSCLK_HZ == 48000000
#define APM32_USBDPSC 1U
#elif SYSCLK_HZ == 72000000
#define APM32_USBDPSC 0U
#elif SYSCLK_HZ == 96000000
#define APM32_USBDPSC 2U
#elif SYSCLK_HZ == 120000000
#define APM32_USBDPSC 3U
#else
#error "APM32 USB needs SYSCLK 48/72/96/120 MHz"
#endif

#define LIM  DT_NODELABEL(apm32_limits)
#define RCC_ DT_NODELABEL(rcc)
#define HCLK (DT_PROP(RCC_, clock_frequency) / DT_PROP(RCC_, ahb_prescaler))

/* Board clocks must stay within the SoC dtsi limits (UM p.60, DS Table 13). */
BUILD_ASSERT(HCLK <= DT_PROP(LIM, max_hclk_hz), "HCLK above APM32 limit");
BUILD_ASSERT(HCLK / DT_PROP(RCC_, apb1_prescaler) <= DT_PROP(LIM, max_pclk1_hz), "PCLK1 above APM32 limit");
BUILD_ASSERT(HCLK / DT_PROP(RCC_, apb2_prescaler) <= DT_PROP(LIM, max_pclk2_hz), "PCLK2 above APM32 limit");

ErrorStatus __real_LL_SetFlashLatency(uint32_t freq);

/* Zephyr calls this before raising HCLK, so wait states are right before the switch. */
ErrorStatus __wrap_LL_SetFlashLatency(uint32_t freq)
{
	ErrorStatus rc = __real_LL_SetFlashLatency(freq);

	if (freq > MHZ(72)) {
		MODIFY_REG(FLASH->ACR, FLASH_ACR_LATENCY, freq > MHZ(96) ? 4U : 3U);
	}
	return rc;
}

/* Runs before PRE_KERNEL_1 clock init; Zephyr later only touches bit 22 (left as set here). */
void board_early_init_hook(void)
{
	MODIFY_REG(RCC->CFGR, 3U << 22, APM32_USBDPSC << 22);
}
