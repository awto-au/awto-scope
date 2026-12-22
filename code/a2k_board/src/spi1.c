/* Size-threshold SPI1: spi1 is polled, spi1_dma (same peripheral, hw overlay) owns DMA1 ch2/ch3.
 * Short frames take a register-level TXE/RXNE loop. The mutex serialises all three paths.
 * Threshold derivation: awto-2000#258, awto-scope#2 */
#include <soc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <a2k_board/spi1.h>

LOG_MODULE_REGISTER(aw2_spi1, LOG_LEVEL_INF);

#define SPI_NODE DT_NODELABEL(spi1)
#define DMA_NODE DT_NODELABEL(spi1_dma)
#define CR1_CFG_MASK (SPI_CR1_CPHA | SPI_CR1_CPOL | SPI_CR1_MSTR | SPI_CR1_BR | SPI_CR1_LSBFIRST | \
		      SPI_CR1_SSI | SPI_CR1_SSM | SPI_CR1_RXONLY | SPI_CR1_DFF | SPI_CR1_BIDIMODE | \
		      SPI_CR1_CRCEN)

#define RT_NODE DT_NODELABEL(fpga_spi)
#define RT_SLOTS 4

static K_MUTEX_DEFINE(s_lock);
static SPI_TypeDef *const s_regs = (SPI_TypeDef *)DT_REG_ADDR(SPI_NODE);
static const struct stm32_pclken s_pclken = STM32_CLOCK_INFO(0, SPI_NODE);

/* Runtime-link rate: one value for every fpga_spi user (the SSPI port keeps its own spec).
 * Zephyr skips reconfiguration while the config pointer is unchanged, so the spec copy rotates
 * to a slot neither device (spi1, spi1_dma) last used whenever the rate changes. */
static uint32_t s_hz = DT_PROP(RT_NODE, spi_max_frequency);
static const struct gpio_dt_spec s_rt_cs = SPI_CS_GPIOS_DT_SPEC_GET(RT_NODE);
static struct spi_dt_spec s_rt[RT_SLOTS];
static unsigned int s_cur, s_used[2];

static size_t set_len(const struct spi_buf_set *s)
{
	size_t n = 0;

	for (size_t i = 0; s && i < s->count; i++) {
		n += s->buffers[i].len;
	}
	return n;
}

static uint32_t pclk(void)
{
	uint32_t clk;

	if (clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
				   (clock_control_subsys_t)&s_pclken, &clk) < 0) {
		return 0;
	}
	return clk;
}

/* BR field for the fastest divider not above hz (as the Zephyr driver), or -1 if even /256 is too fast */
static int br_for(uint32_t clk, uint32_t hz)
{
	int br = 0;

	while (br < 7 && (clk >> (br + 1)) > hz) {
		br++;
	}
	return (clk >> (br + 1)) > hz ? -1 : br;
}

void aw2_spi1_bus_lock(void)
{
	k_mutex_lock(&s_lock, K_FOREVER);
}

void aw2_spi1_bus_unlock(void)
{
	k_mutex_unlock(&s_lock);
}

uint32_t aw2_spi1_pclk(void)
{
	return pclk();
}

uint32_t aw2_spi1_hz_get(void)
{
	return s_hz;
}

uint32_t aw2_spi1_hz_actual(uint32_t hz)
{
	uint32_t clk = pclk();
	int br = clk && hz ? br_for(clk, hz) : -1;

	return br < 0 ? 0 : clk >> (br + 1);
}

int aw2_spi1_hz_set(uint32_t hz)
{
	if (!aw2_spi1_hz_actual(hz)) {
		return -EINVAL;
	}
	unsigned int n;

	k_mutex_lock(&s_lock, K_FOREVER);
	n = s_cur;
	do {
		n = (n + 1) % RT_SLOTS;
	} while (n == s_used[0] || n == s_used[1]);
	s_cur = n;
	s_hz = hz;
	k_mutex_unlock(&s_lock);
	return 0;
}

/* CR1 config bits (SPE excluded) the Zephyr driver would program for this spec, or 0 = not eligible */
static uint32_t cr1_want(const struct spi_config *c, uint32_t *byte_cyc)
{
	static uint32_t s_freq, s_cr1, s_cyc;
	const spi_operation_t ok = SPI_OP_MODE_MASK | SPI_MODE_CPOL | SPI_MODE_CPHA | SPI_TRANSFER_LSB |
				   SPI_WORD_SIZE_MASK;

	if ((c->operation & ~ok) || SPI_WORD_SIZE_GET(c->operation) != 8 || !c->frequency ||
	    SPI_OP_MODE_GET(c->operation) != SPI_OP_MODE_CONTROLLER || !spi_cs_is_gpio(c)) {
		return 0;
	}
	if (c->frequency != s_freq) {
		uint32_t clk = pclk();
		int br = clk ? br_for(clk, c->frequency) : -1;

		if (br < 0) {
			return 0;
		}
		s_cr1 = SPI_CR1_MSTR | SPI_CR1_SSI | SPI_CR1_SSM | (br << SPI_CR1_BR_Pos);
		/* byte time in cycle-counter ticks, +25 %: 8 bits x divider / clk */
		s_cyc = (uint32_t)((uint64_t)sys_clock_hw_cycles_per_sec() * 8U * (2U << br) * 5U /
				   ((uint64_t)clk * 4U)) + 1U;
		s_freq = c->frequency;
	}
	*byte_cyc = s_cyc;
	return s_cr1 | ((c->operation & SPI_MODE_CPOL) ? SPI_CR1_CPOL : 0) |
	       ((c->operation & SPI_MODE_CPHA) ? SPI_CR1_CPHA : 0) |
	       ((c->operation & SPI_TRANSFER_LSB) ? SPI_CR1_LSBFIRST : 0);
}

/* DWT cycle counter: one register load per poll, unlike k_cycle_get_32 (SysTick + tick math) */
static bool dwt_on(void)
{
	static bool s_on;

	if (!s_on) {
		CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
		DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
		uint32_t a = DWT->CYCCNT;

		s_on = DWT->CYCCNT != a;
	}
	return s_on;
}

/* Pipelined frame, two bytes in flight, IRQs off. Deadline for byte i = (i+2) x bc, bc = 1.25 x byte time. */
static int frame(const uint8_t *tx, uint8_t *rx, size_t n, uint32_t bc, size_t *at)
{
	volatile uint8_t *dr = (volatile uint8_t *)&s_regs->DR;
	unsigned int key = irq_lock();
	uint32_t t0 = DWT->CYCCNT;
	size_t i = 0, j = 0;
	int rc = 0;

#define WAIT(flag, k) \
	while (!(s_regs->SR & (flag))) { \
		if ((int32_t)(DWT->CYCCNT - t0) > (int32_t)((k) * bc)) { \
			rc = -ETIMEDOUT; \
			goto out; \
		} \
	}
	s_regs->CR1 |= SPI_CR1_SPE;
	(void)s_regs->DR;
	(void)s_regs->SR;
	for (; j < MIN(n, 2U); j++) {
		WAIT(SPI_SR_TXE, 2);
		*dr = tx ? tx[j] : 0;
	}
	for (; i < n; i++) {
		WAIT(SPI_SR_RXNE, i + 2);
		uint8_t v = *dr;

		if (rx) {
			rx[i] = v;
		}
		if (j < n) {
			WAIT(SPI_SR_TXE, i + 2);
			*dr = tx ? tx[j] : 0;
			j++;
		}
	}
	if (s_regs->SR & SPI_SR_OVR) {
		rc = -EIO;
	}
out:
	s_regs->CR1 &= ~SPI_CR1_SPE;
	irq_unlock(key);
	*at = i;
	return rc;
}

/* Contiguous single-buffer sets only (else the per-byte bookkeeping outruns the wire) */
static bool flat(const struct spi_buf_set *s, size_t n, const uint8_t **p)
{
	if (!s || !s->count) {
		*p = NULL;
		return true;
	}
	*p = s->buffers[0].buf;
	return s->count == 1 && *p && s->buffers[0].len == n;
}

/* -ENOTSUP: not eligible (CR1 not yet programmed for this spec by the Zephyr path, odd buffers,
 * or the one-time self-check failed): caller uses the Zephyr path */
static int fast_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		     const struct spi_buf_set *rx)
{
	static int s_state; /* 0 untested, 1 self-check passed, -1 failed: fast path off */
	const struct spi_config *c = &spec->config;
	uint32_t bc, want = cr1_want(c, &bc);
	const size_t n = MAX(set_len(tx), set_len(rx));
	const uint8_t *t, *r;
	size_t at;
	int rc;

	if (s_state < 0 || !want || !n || (s_regs->CR1 & CR1_CFG_MASK) != want || s_regs->CR2 ||
	    (s_regs->CR1 & SPI_CR1_SPE) || !flat(tx, n, &t) || !flat(rx, n, &r) || !dwt_on()) {
		return -ENOTSUP;
	}
	if (!s_state) {
		/* 8 clocked bytes with CS inactive: must complete without timeout or overrun */
		uint8_t z[8] = { 0 }, zr[8];

		rc = frame(z, zr, sizeof(z), bc, &at);
		s_state = rc ? -1 : 1;
		if (rc) {
			LOG_ERR("SPI1 fast self-check rc %d at byte %u: fast path disabled", rc, (unsigned)at);
			return -ENOTSUP;
		}
	}
	gpio_pin_set_dt(&c->cs.gpio, 1);
	if (c->cs.delay) {
		k_busy_wait(c->cs.delay);
	}
	rc = frame(t, (uint8_t *)r, n, bc, &at);
	if (c->cs.delay) {
		k_busy_wait(c->cs.delay);
	}
	gpio_pin_set_dt(&c->cs.gpio, 0);
	if (rc) {
		LOG_ERR("SPI1 fast rc %d at byte %u/%u, bound (i+2) x %u cyc", rc, (unsigned)at,
			(unsigned)n, bc);
	}
	return rc;
}

int aw2_spi1_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		  const struct spi_buf_set *rx, enum aw2_spi1_path path)
{
	int rc;

	k_mutex_lock(&s_lock, K_FOREVER);
	if (spec->config.cs.gpio.port == s_rt_cs.port && spec->config.cs.gpio.pin == s_rt_cs.pin) {
		s_rt[s_cur] = *spec;
		s_rt[s_cur].config.frequency = s_hz;
		spec = &s_rt[s_cur];
	}
	if (path == AW2_SPI1_FAST) {
		rc = fast_xfer(spec, tx, rx);
	} else if (path == AW2_SPI1_DMA) {
#if DT_NODE_HAS_STATUS(DMA_NODE, okay)
		struct spi_dt_spec use = *spec;

		use.bus = DEVICE_DT_GET(DMA_NODE);
		s_used[1] = s_cur;
		rc = spi_transceive_dt(&use, tx, rx);
#else
		rc = spi_transceive_dt(spec, tx, rx);
#endif
	} else {
		s_used[0] = s_cur;
		rc = spi_transceive_dt(spec, tx, rx);
	}
	k_mutex_unlock(&s_lock);
	return rc;
}

int aw2_spi1_transceive(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
			const struct spi_buf_set *rx)
{
	if (MAX(set_len(tx), set_len(rx)) >= AW2_SPI1_DMA_MINBYTES) {
		return aw2_spi1_xfer(spec, tx, rx, AW2_SPI1_DMA);
	}
	int rc = aw2_spi1_xfer(spec, tx, rx, AW2_SPI1_FAST);

	return rc == -ENOTSUP ? aw2_spi1_xfer(spec, tx, rx, AW2_SPI1_ZEPHYR) : rc;
}

int aw2_spi1_write(const struct spi_dt_spec *spec, const struct spi_buf_set *tx)
{
	return aw2_spi1_transceive(spec, tx, NULL);
}
