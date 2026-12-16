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
/* Runtime FPGA link (fpga_spi) SCK, shared by every user of that spec; the SSPI port keeps its own.
 * set: any rate; the divider is the fastest /2../256 not above hz, -EINVAL if none (< pclk/256). */
uint32_t aw2_spi1_pclk(void);
uint32_t aw2_spi1_hz_get(void);
int aw2_spi1_hz_set(uint32_t hz);
uint32_t aw2_spi1_hz_actual(uint32_t hz);   /* 0 = unsupported */
int aw2_spi1_write(const struct spi_dt_spec *spec, const struct spi_buf_set *tx);

#endif
