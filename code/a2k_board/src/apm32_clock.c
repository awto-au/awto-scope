/* APM32F103 at 96 MHz: the two register bits Zephyr's STM32F1 clock code can't set.
 * - FLASH wait states: STM32 LL caps at 2; APM32 needs 3 above 72 MHz (UM: FMC CTRL1 WS).
 * - USB /2: APM32 USBDPSC is RCC_CFGR[23:22] (2 = PLL/2); ST only knows bit 22.
 * awto-2000#229.
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/platform/hooks.h>
#include <soc.h>
#include <stm32_ll_utils.h>

#define APM32_USBDPSC_DIV2 (2U << 22)
#define APM32_WS_ABOVE_72M 3U

ErrorStatus __real_LL_SetFlashLatency(uint32_t freq);

/* Zephyr calls this before raising HCLK, so wait states are right before the switch. */
ErrorStatus __wrap_LL_SetFlashLatency(uint32_t freq)
{
	ErrorStatus rc = __real_LL_SetFlashLatency(freq);

	if (freq > MHZ(72)) {
		MODIFY_REG(FLASH->ACR, FLASH_ACR_LATENCY, APM32_WS_ABOVE_72M);
	}
	return rc;
}

/* Runs before PRE_KERNEL_1 clock init; Zephyr later only touches bit 22 (left 0). */
void board_early_init_hook(void)
{
	MODIFY_REG(RCC->CFGR, 3U << 22, APM32_USBDPSC_DIV2);
}
