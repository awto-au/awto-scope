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

/* The SPI1 bus lock every transfer above takes; held by the stream below for its whole length. */
void aw2_spi1_bus_lock(void);
void aw2_spi1_bus_unlock(void);

/* Stream: ONE CS-low transaction fed by many puts, possibly from another thread (a host upload, one SCPI call per block).
 * The owner thread (begin / wait / release) holds the bus lock from begin to release, so all other SPI1 users wait.
 * Clock pauses between puts need CS held low; SCK idles at CPOL. */
/* Takes the bus lock; CS goes low with the first put. idle_ms: longest allowed gap between puts. */
int aw2_spi1_stream_begin(const struct spi_dt_spec *spec, uint32_t idle_ms);
/* Any thread. -ECANCELED when no stream is open (never begun, finished, aborted by idle expiry). */
int aw2_spi1_stream_put(const uint8_t *d, size_t n);
/* Putter: the stream is complete (rc 0) or failed (rc != 0). Wakes the owner. */
void aw2_spi1_stream_finish(int rc);
/* Owner: blocks until finish (its rc) or idle expiry (-ETIMEDOUT, the stream is aborted, logged). */
int aw2_spi1_stream_wait(void);
/* Owner: CS high, SPI released, bus lock dropped. Also after a failed wait. Returns the longest put gap, ms. */
uint32_t aw2_spi1_stream_release(void);

#endif
