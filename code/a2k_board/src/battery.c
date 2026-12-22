/* Battery, supply and die temperature from ADC1, plus USB VBUS (PC1) and charge status (PB7), awto-2000#238.
 * - ADC1 driven by register here (single conversions, bounded polls); no Zephyr ADC driver.
 * - Scaling per stock fw_battery_voltage_update: Vbat = 1.8 * ch15 / VREFINT (the 1.8 already folds in
 *   VREFINT 1.2 V x divider 1.5), +103 mV when VBUS (PC1) is absent; awto-2000#344. */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_BATTERY)

#include <stdlib.h>
#include <soc.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include "a2k_board/drv.h"
#include "a2k_board/battery.h"

LOG_MODULE_REGISTER(a2k_battery, LOG_LEVEL_INF);

#define CH_BAT     15     /* PC5 */
#define CH_TEMP    16
#define CH_VREF    17
#define VREF_MV    1210   /* VREFINT typ, APM32F103xDxE DS V2.2 */
#define BAT_MV_PER_RATIO 1800   /* stock: 12.0 / 10.0 x 3.0 / 2.0 (PCB rev 3: 8.0 -> 1200) */
#define BAT_OFF_USB_MV   103    /* stock adds 0.103 V when PC1 reads no VBUS */
/* Temp sensor typ, APM32F103xDxE DS V1.6 Table 45 (dropped from DS V1.8+; uncalibrated, awto-2000#281) */
#define V25_MV     1410
#define SLOPE_UV   4200   /* uV/C */

/* fADC = PCLK/8, under the rated max. Limit = conversion time x1.25. */
#define CONV_TIMEOUT_US 27
#define TS_START_US     9   /* temp sensor tSTART max (datasheet) less the delay margin */
#define GPIO_IDR(base)  (*(volatile uint32_t *)((base) + 0x08u))

static a2k_drv_t s_status = { .name = "battery" };

#define N_AVG 8   /* single reads too noisy for 10 mV display (awto-2000#239) */

static int conv(uint8_t ch, uint16_t *out)
{
	uint32_t sum = 0;

	ADC1->SQR3 = ch;
	for (int i = 0; i < N_AVG; i++) {
		int us = 0;

		ADC1->SR = 0;
		ADC1->CR2 |= ADC_CR2_SWSTART;
		while (!(ADC1->SR & ADC_SR_EOC)) {
			if (++us > CONV_TIMEOUT_US) {
				LOG_ERR("adc ch%u: no EOC in %u us", ch, CONV_TIMEOUT_US);
				return -ETIMEDOUT;
			}
			k_busy_wait(1);
		}
		sum += ADC1->DR;
	}
	*out = (uint16_t)(sum / N_AVG);
	return 0;
}

int battery_init(void)
{
	s_status.enabled = true;
	RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_ADCPRE) | RCC_CFGR_ADCPRE_DIV8;
	RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
	unsigned int key = irq_lock();

	GPIOC->CRL &= ~(0xFu << (5 * 4));   /* PC5 analog input */
	GPIOC->CRL = (GPIOC->CRL & ~(0xFu << (1 * 4))) | (0x8u << (1 * 4));   /* PC1 in, pull-down as stock */
	GPIOC->BRR = BIT(1);
	GPIOB->CRL = (GPIOB->CRL & ~(0xFu << (7 * 4))) | (0x8u << (7 * 4));   /* PB7 in, pull-up as stock */
	GPIOB->BSRR = BIT(7);
	irq_unlock(key);
	ADC1->SMPR1 = ADC_SMPR1_SMP15 | ADC_SMPR1_SMP16 | ADC_SMPR1_SMP17;   /* 239.5 cycles */
	ADC1->CR2 = ADC_CR2_ADON | ADC_CR2_TSVREFE | ADC_CR2_EXTTRIG | ADC_CR2_EXTSEL;
	k_busy_wait(TS_START_US);   /* also covers ADC tSTAB */
	ADC1->CR2 |= ADC_CR2_RSTCAL;
	ADC1->CR2 |= ADC_CR2_CAL;   /* ADC calibration: 83 ADC cycles */
	for (int us = 0; us < CONV_TIMEOUT_US && (ADC1->CR2 & ADC_CR2_CAL); us++) {
		k_busy_wait(1);
	}
	s_status.ok = !(ADC1->CR2 & ADC_CR2_CAL);
	if (!s_status.ok) {
		LOG_ERR("adc: calibration not done in %u us", CONV_TIMEOUT_US);
	}
	return s_status.ok ? 0 : -EIO;
}

const a2k_drv_t *battery_status(void) { return &s_status; }

int battery_sample(struct battery_info *bi)
{
	uint16_t bat, ts, vref;

	bi->vbus = !!(GPIO_IDR(GPIOC_BASE) & BIT(1));
	bi->charging = bi->vbus && !(GPIO_IDR(GPIOB_BASE) & BIT(7));
	if (!s_status.ok || conv(CH_VREF, &vref) || conv(CH_BAT, &bat) || conv(CH_TEMP, &ts)) {
		return -EIO;
	}
	if (vref == 0) {
		return -ERANGE;
	}
	bi->raw_bat = bat;
	bi->raw_vref = vref;
	bi->raw_temp = ts;
	bi->vdda_mv = VREF_MV * 4095 / vref;
	bi->bat_mv = BAT_MV_PER_RATIO * bat / vref + (bi->vbus ? 0 : BAT_OFF_USB_MV);
	int32_t ts_mv = VREF_MV * ts / vref;

	bi->temp_c10 = 250 + (V25_MV - ts_mv) * 10000 / SLOPE_UV;
	return 0;
}

int battery_read_mv(uint32_t *mv)
{
	struct battery_info bi;
	int rc = battery_sample(&bi);

	if (rc == 0) {
		*mv = bi.bat_mv;
	}
	return rc;
}

#if defined(CONFIG_SHELL)
static int cmd_bat(const struct shell *sh, size_t argc, char **argv)
{
	struct battery_info bi;
	int rc = battery_sample(&bi);

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	if (rc) {
		shell_error(sh, "bat: %d (vbus %d charging %d)", rc, bi.vbus, bi.charging);
		return rc;
	}
	shell_print(sh, "bat %d mV vdda %d mV temp %s%d.%d C vbus %d charging %d raw %u/%u/%u",
		    bi.bat_mv, bi.vdda_mv, bi.temp_c10 < 0 ? "-" : "", abs(bi.temp_c10) / 10,
		    abs(bi.temp_c10) % 10, bi.vbus, bi.charging, bi.raw_bat, bi.raw_vref, bi.raw_temp);
	return 0;
}
SHELL_CMD_REGISTER(bat, NULL, "PC5 battery divider mV, VDDA, die temp, USB VBUS (PC1), charging (PB7 low)", cmd_bat);
#endif

#endif /* CONFIG_AW2_BATTERY */
