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

static K_MUTEX_DEFINE(s_lock);
static SPI_TypeDef *const s_regs = (SPI_TypeDef *)DT_REG_ADDR(SPI_NODE);
static const struct stm32_pclken s_pclken = STM32_CLOCK_INFO(0, SPI_NODE);

static size_t set_len(const struct spi_buf_set *s)
{
	size_t n = 0;

	for (size_t i = 0; s && i < s->count; i++) {
		n += s->buffers[i].len;
	}
	return n;
}

/* Cursor over a buffer set: next byte pointer, or NULL past the end / for a NULL buf */
struct cur {
	const struct spi_buf_set *set;
	size_t buf, off;
};

static uint8_t *cur_next(struct cur *c)
{
	while (c->set && c->buf < c->set->count) {
		const struct spi_buf *b = &c->set->buffers[c->buf];

		if (c->off < b->len) {
			return b->buf ? (uint8_t *)b->buf + c->off++ : (c->off++, NULL);
		}
		c->buf++;
		c->off = 0;
	}
	return NULL;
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
		uint32_t clk;
		int br = 0;

		if (clock_control_get_rate(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
					   (clock_control_subsys_t)&s_pclken, &clk) < 0) {
			return 0;
		}
		while (br < 7 && (clk >> (br + 1)) > c->frequency) {
			br++;
		}
		if ((clk >> (br + 1)) > c->frequency) {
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

/* Spin count for 1.25x the byte time: cycles per poll iteration measured once (never-set flag) */
static uint32_t spins_for(uint32_t byte_cyc)
{
	static uint32_t s_cost16;

	if (!s_cost16) {
		unsigned int key = irq_lock();
		uint32_t t0 = k_cycle_get_32();

		for (uint32_t i = 0; i < 256; i++) {
			if (s_regs->SR & SPI_SR_CRCERR) {
				break;
			}
		}
		s_cost16 = MAX(1U, (k_cycle_get_32() - t0) * 16U / 256U);
		irq_unlock(key);
	}
	return byte_cyc * 16U / s_cost16 + 1U;
}

static bool wait_sr(uint32_t flag, uint32_t spins)
{
	while (!(s_regs->SR & flag)) {
		if (!spins--) {
			return false;
		}
	}
	return true;
}

/* -ENOTSUP: peripheral not already configured for this spec; caller uses the Zephyr path */
static int fast_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		     const struct spi_buf_set *rx)
{
	const struct spi_config *c = &spec->config;
	uint32_t cyc, want = cr1_want(c, &cyc);

	if (!want || (s_regs->CR1 & CR1_CFG_MASK) != want || s_regs->CR2 || (s_regs->CR1 & SPI_CR1_SPE)) {
		return -ENOTSUP;
	}
	const size_t n = MAX(set_len(tx), set_len(rx));
	const uint32_t spins = spins_for(cyc);
	struct cur ct = { tx }, cr = { rx };
	volatile uint8_t *dr = (volatile uint8_t *)&s_regs->DR;
	int rc = 0;

	gpio_pin_set_dt(&c->cs.gpio, 1);
	if (c->cs.delay) {
		k_busy_wait(c->cs.delay);
	}
	/* IRQs off for the frame (<= MINBYTES x byte time) so the pipelined DR writes never gap or overrun */
	unsigned int key = irq_lock();
	uint32_t t0 = k_cycle_get_32();
	size_t i = 0;

	s_regs->CR1 |= SPI_CR1_SPE;
	(void)s_regs->DR;
	(void)s_regs->SR;
	for (size_t sent = 0; sent < MIN(n, 2U); sent++) {
		const uint8_t *t = cur_next(&ct);

		if (!wait_sr(SPI_SR_TXE, spins)) {
			rc = -ETIMEDOUT;
			break;
		}
		*dr = t ? *t : 0;
	}
	for (; !rc && i < n; i++) {
		uint8_t *r = cur_next(&cr);

		if (!wait_sr(SPI_SR_RXNE, spins)) {
			rc = -ETIMEDOUT;
			break;
		}
		uint8_t v = *dr;

		if (r) {
			*r = v;
		}
		if (i + 2 < n) {
			const uint8_t *t = cur_next(&ct);

			if (!wait_sr(SPI_SR_TXE, spins)) {
				rc = -ETIMEDOUT;
				break;
			}
			*dr = t ? *t : 0;
		}
	}
	if (!rc && (s_regs->SR & SPI_SR_OVR)) {
		rc = -EIO;
	}
	s_regs->CR1 &= ~SPI_CR1_SPE;
	uint32_t el = k_cycle_get_32() - t0;

	irq_unlock(key);
	if (rc) {
		LOG_ERR("SPI1 fast rc %d at byte %u/%u: %u polls/byte limit, %u cyc elapsed", rc,
			(unsigned)i, (unsigned)n, spins, el);
	}
	if (c->cs.delay) {
		k_busy_wait(c->cs.delay);
	}
	gpio_pin_set_dt(&c->cs.gpio, 0);
	return rc;
}

int aw2_spi1_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		  const struct spi_buf_set *rx, enum aw2_spi1_path path)
{
	int rc;

	k_mutex_lock(&s_lock, K_FOREVER);
	if (path == AW2_SPI1_FAST) {
		rc = fast_xfer(spec, tx, rx);
	} else if (path == AW2_SPI1_DMA) {
#if DT_NODE_HAS_STATUS(DMA_NODE, okay)
		struct spi_dt_spec use = *spec;

		use.bus = DEVICE_DT_GET(DMA_NODE);
		rc = spi_transceive_dt(&use, tx, rx);
#else
		rc = spi_transceive_dt(spec, tx, rx);
#endif
	} else {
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
