/* SPI1 (MCU<->MachXO2) transfers: CPU-polled below AW2_SPI1_DMA_MINBYTES, DMA at or above. */
#ifndef A2K_BOARD_SPI1_H
#define A2K_BOARD_SPI1_H

#include <stdbool.h>
#include <zephyr/drivers/spi.h>

#define AW2_SPI1_DMA_MINBYTES 64

int aw2_spi1_transceive(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
			const struct spi_buf_set *rx);
/* Forced path (bench): dma selects the spi1_dma instance regardless of size */
int aw2_spi1_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		  const struct spi_buf_set *rx, bool dma);
int aw2_spi1_write(const struct spi_dt_spec *spec, const struct spi_buf_set *tx);

#endif
