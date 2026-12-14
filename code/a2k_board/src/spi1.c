/* Size-threshold SPI1: spi1 is polled, spi1_dma (same peripheral, hw overlay) owns DMA1 ch2/ch3.
 * The mutex serialises the two driver instances. Threshold derivation: awto-2000#258 */
#include <zephyr/kernel.h>
#include <a2k_board/spi1.h>

#define DMA_NODE DT_NODELABEL(spi1_dma)

static K_MUTEX_DEFINE(s_lock);

static size_t set_len(const struct spi_buf_set *s)
{
	size_t n = 0;

	for (size_t i = 0; s && i < s->count; i++) {
		n += s->buffers[i].len;
	}
	return n;
}

int aw2_spi1_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		  const struct spi_buf_set *rx, bool dma)
{
	struct spi_dt_spec use = *spec;

#if DT_NODE_HAS_STATUS(DMA_NODE, okay)
	if (dma) {
		use.bus = DEVICE_DT_GET(DMA_NODE);
	}
#else
	ARG_UNUSED(dma);
#endif
	k_mutex_lock(&s_lock, K_FOREVER);
	int rc = spi_transceive_dt(&use, tx, rx);

	k_mutex_unlock(&s_lock);
	return rc;
}

int aw2_spi1_transceive(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
			const struct spi_buf_set *rx)
{
	return aw2_spi1_xfer(spec, tx, rx, MAX(set_len(tx), set_len(rx)) >= AW2_SPI1_DMA_MINBYTES);
}

int aw2_spi1_write(const struct spi_dt_spec *spec, const struct spi_buf_set *tx)
{
	return aw2_spi1_transceive(spec, tx, NULL);
}
