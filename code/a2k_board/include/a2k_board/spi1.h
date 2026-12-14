/* SPI1 (MCU<->MachXO2) transfers: register-level polled below AW2_SPI1_DMA_MINBYTES, DMA at or above. */
#ifndef A2K_BOARD_SPI1_H
#define A2K_BOARD_SPI1_H

#include <stdbool.h>
#include <zephyr/drivers/spi.h>

#define AW2_SPI1_DMA_MINBYTES 128

enum aw2_spi1_path { AW2_SPI1_FAST, AW2_SPI1_ZEPHYR, AW2_SPI1_DMA };

int aw2_spi1_transceive(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
			const struct spi_buf_set *rx);
/* Forced path (bench). FAST returns -ENOTSUP unless SPI1 CR1 already matches the spec */
int aw2_spi1_xfer(const struct spi_dt_spec *spec, const struct spi_buf_set *tx,
		  const struct spi_buf_set *rx, enum aw2_spi1_path path);
int aw2_spi1_write(const struct spi_dt_spec *spec, const struct spi_buf_set *tx);

#endif
