/* Jump into the stock bootloader's DFU branch (awto-2000#229).
 * Replays the bootloader's own reset path (SystemInit, scatterload, boot_main's init
 * calls) on its stack, then branches past the PB12 (F1) key check. Only images in
 * boot_images[] (matched by CRC32) are entered; any other is refused. */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/crc.h>
#include <soc.h>
#include "a2k_board/stock_dfu.h"

LOG_MODULE_REGISTER(a2k_stock_dfu, LOG_LEVEL_INF);

#define BOOT_BASE   0x08000000u
#define BOOT_SIZE   0x5000u

/* PC15 = USB D+ pull-up control; bootloader sets it (open-drain high) to attach */
#define USB_PULLUP_PIN 15
/* D+ held low for several 1 ms USB frames so the hub latches a disconnect */
#define USB_DETACH_MS  10
/* HSI start-up max 2 us (STM32F103 datasheet tSU(HSI)) x1.25, in 72 MHz cycles */
#define HSI_WAIT_CYCLES 180u

/* Thumb addresses (|1) from the awto-2000 bootloader disassemblies.
 * Layout is read by boot_handoff(): keep the field offsets in step. */
struct boot_image {
	uint32_t crc;        /* +0  CRC32 of 0x08000000..0x08004fff */
	uint32_t sysinit;    /* +4  reset handler's SystemInit */
	uint32_t scatter;    /* +8  __scatterload: .data copy + .bss zero */
	uint32_t init[5];    /* +12 boot_main's init calls, in order */
	uint32_t dfu;        /* +32 boot_main DFU branch, just after the PB12 test */
	const char *name;
};
BUILD_ASSERT(offsetof(struct boot_image, dfu) == 32, "boot_handoff() offsets");

static const struct boot_image boot_images[] = {
	{ /* firmware/bootloader-20260713-swd: the bench unit (read by SWD) */
		.crc = 0x9ea302fau, .sysinit = 0x08002bc9, .scatter = 0x08002e41,
		.init = { 0x08002661, 0x080026c5, 0x080027e3, 0x08002869, 0x080019c5 },
		.dfu = 0x0800254f, .name = "bootloader-20260713-swd",
	},
	{ /* firmware/bootloader */
		.crc = 0xc0d53e53u, .sysinit = 0x08002219, .scatter = 0x08002f25,
		.init = { 0x08002959, 0x080029bd, 0x08002aad, 0x08002b31, 0x080018af },
		.dfu = 0x0800284f, .name = "bootloader",
	},
};

static bool wait_bits(volatile uint32_t *reg, uint32_t mask, uint32_t want, const char *what)
{
	uint32_t t0 = DWT->CYCCNT;

	while ((*reg & mask) != want) {
		if (DWT->CYCCNT - t0 > HSI_WAIT_CYCLES) {
			LOG_ERR("dfu: %s not set after %u cycles (limit %u)", what,
				DWT->CYCCNT - t0, HSI_WAIT_CYCLES);
			return false;
		}
	}
	return true;
}

/* r0 = const struct boot_image * (flash). Runs on the bootloader's stack; never returns.
 * r4 holds the table across calls (callee-saved under AAPCS). */
__attribute__((naked, noreturn)) static void boot_handoff(const struct boot_image *img)
{
	__asm volatile(
		"mov r4, r0\n"
		"ldr r0, =0x08000000\n"
		"ldr r0, [r0]\n"
		"msr msp, r0\n"
		"movs r0, #0\n"
		"msr control, r0\n"     /* privileged thread mode on MSP */
		"isb\n"
		"ldr r0, [r4, #4]\n  blx r0\n"    /* SystemInit: 72 MHz from HSE, VTOR */
		"ldr r0, [r4, #8]\n  blx r0\n"    /* scatterload */
		"cpsie i\n"                        /* as after reset: SysTick drives its delays */
		"ldr r0, [r4, #12]\n blx r0\n"
		"ldr r0, [r4, #16]\n blx r0\n"
		"ldr r0, [r4, #20]\n blx r0\n"
		"ldr r0, [r4, #24]\n blx r0\n"
		"ldr r0, [r4, #28]\n blx r0\n"
		"ldr r0, [r4, #32]\n bx r0\n"
		".ltorg\n");
}

int a2k_stock_dfu_enter(void)
{
	uint32_t crc = crc32_ieee((const uint8_t *)BOOT_BASE, BOOT_SIZE);
	const struct boot_image *img = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(boot_images); i++) {
		if (boot_images[i].crc == crc) {
			img = &boot_images[i];
		}
	}
	if (img == NULL) {
		LOG_ERR("dfu: unknown bootloader (crc32 0x%08x); not jumping", crc);
		return -ENOTSUP;
	}
	LOG_INF("dfu: bootloader %s", img->name);

	/* SystemInit turns the PLL off: it must not be SYSCLK then, so HSI goes first */
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	RCC->CR |= RCC_CR_HSION;
	if (!wait_bits(&RCC->CR, RCC_CR_HSIRDY, RCC_CR_HSIRDY, "HSIRDY")) {
		return -ETIMEDOUT;
	}

	const struct device *gpioc = DEVICE_DT_GET(DT_NODELABEL(gpioc));

	LOG_INF("dfu: detaching USB, entering stock bootloader DFU");
	if (device_is_ready(gpioc)) {
		gpio_pin_configure(gpioc, USB_PULLUP_PIN, GPIO_OUTPUT_LOW);
	}
	k_msleep(USB_DETACH_MS);

	__disable_irq();
	__set_BASEPRI(0);
	SysTick->CTRL = 0;
	SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk | SCB_ICSR_PENDSVCLR_Msk;
	for (int i = 0; i < 8; i++) {
		NVIC->ICER[i] = 0xFFFFFFFFu;
		NVIC->ICPR[i] = 0xFFFFFFFFu;
	}

	/* stop every DMA channel: a running one would write into the bootloader's RAM */
	DMA_Channel_TypeDef *const ch[] = {
		DMA1_Channel1, DMA1_Channel2, DMA1_Channel3, DMA1_Channel4, DMA1_Channel5,
		DMA1_Channel6, DMA1_Channel7, DMA2_Channel1, DMA2_Channel2, DMA2_Channel3,
		DMA2_Channel4, DMA2_Channel5,
	};
	for (size_t i = 0; i < ARRAY_SIZE(ch); i++) {
		ch[i]->CCR = 0;
	}

	/* reset all APB1 peripherals (USB, USART2, timers) and APB2 non-GPIO ones;
	 * GPIO ports are left alone so no output (power hold, LEDs) glitches */
	RCC->APB1RSTR = 0xFFFFFFFFu;
	RCC->APB1RSTR = 0;
	const uint32_t apb2 = RCC_APB2RSTR_AFIORST | RCC_APB2RSTR_ADC1RST | RCC_APB2RSTR_ADC2RST |
			      RCC_APB2RSTR_TIM1RST | RCC_APB2RSTR_SPI1RST | RCC_APB2RSTR_TIM8RST |
			      RCC_APB2RSTR_USART1RST | RCC_APB2RSTR_ADC3RST;
	RCC->APB2RSTR = apb2;
	RCC->APB2RSTR = 0;

	RCC->CFGR &= ~RCC_CFGR_SW;
	if (!wait_bits(&RCC->CFGR, RCC_CFGR_SWS, RCC_CFGR_SWS_HSI, "SWS=HSI")) {
		NVIC_SystemReset();   /* peripherals already reset: nothing to return to */
	}
	/* APM32 USBDPSC bit 23 survives the bootloader's SystemInit: back to /1.5 for its 72 MHz.
	 * The USB clock must be off to change it. */
	RCC->APB1ENR &= ~RCC_APB1ENR_USBEN;
	RCC->CFGR &= ~(3U << 22);

	SCB->VTOR = BOOT_BASE;
	__DSB();
	__ISB();
	boot_handoff(img);
}

static int cmd_dfu(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "entering stock DFU (0483:df11)...");
	int rc = a2k_stock_dfu_enter();

	shell_error(sh, "dfu: failed (%d)", rc);
	return rc;
}
SHELL_CMD_REGISTER(dfu, NULL, "jump to the stock bootloader's USB DFU mode", cmd_dfu);
