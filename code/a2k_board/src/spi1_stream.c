/* SPI1 stream: one CS-low transaction across many puts and threads (awto-2000#391); API in a2k_board/spi1.h. */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <a2k_board/spi1.h>

LOG_MODULE_REGISTER(aw2_spi1_stream, LOG_LEVEL_INF);

#define DMA_NODE DT_NODELABEL(spi1_dma)

/* Two config copies, alternated per stream: Zephyr skips reconfiguration while a device's config pointer is
 * unchanged, and the polled device may have reprogrammed the shared peripheral since the DMA device last ran. */
static struct spi_dt_spec s_spec[2];
static unsigned int s_slot;
static K_MUTEX_DEFINE(s_m);   /* a put in flight vs an abort */
static K_SEM_DEFINE(s_fin, 0, 1);
static bool s_open;
static int s_rc;
static uint32_t s_idle_ms, s_last, s_gap;

int aw2_spi1_stream_begin(const struct spi_dt_spec *spec, uint32_t idle_ms)
{
	aw2_spi1_bus_lock();
	k_sem_reset(&s_fin);
	s_slot ^= 1;
	s_spec[s_slot] = *spec;
	s_spec[s_slot].config.operation |= SPI_HOLD_ON_CS | SPI_LOCK_ON;
#if DT_NODE_HAS_STATUS(DMA_NODE, okay)
	s_spec[s_slot].bus = DEVICE_DT_GET(DMA_NODE);
#endif
	s_idle_ms = idle_ms;
	s_last = k_uptime_get_32();
	s_gap = 0;
	s_rc = 0;
	s_open = true;
	return 0;
}

int aw2_spi1_stream_put(const uint8_t *d, size_t n)
{
	const struct spi_buf b = { .buf = (void *)d, .len = n };
	const struct spi_buf_set txs = { .buffers = &b, .count = 1 };
	int rc = -ECANCELED;

	k_mutex_lock(&s_m, K_FOREVER);
	if (s_open) {
		const uint32_t now = k_uptime_get_32();

		s_gap = MAX(s_gap, now - s_last);
		rc = spi_write_dt(&s_spec[s_slot], &txs);
		s_last = k_uptime_get_32();
	}
	k_mutex_unlock(&s_m);
	return rc;
}

void aw2_spi1_stream_finish(int rc)
{
	s_rc = rc;
	k_sem_give(&s_fin);
}

int aw2_spi1_stream_wait(void)
{
	for (;;) {
		const int32_t left = (int32_t)(s_idle_ms - (k_uptime_get_32() - s_last));

		if (left <= 0) {
			LOG_ERR("stream idle %u ms: aborted", s_idle_ms);
			return -ETIMEDOUT;
		}
		if (k_sem_take(&s_fin, K_MSEC(left)) == 0) {
			return s_rc;
		}
	}
}

uint32_t aw2_spi1_stream_release(void)
{
	k_mutex_lock(&s_m, K_FOREVER);
	if (s_open) {
		s_open = false;
		spi_release_dt(&s_spec[s_slot]);
	}
	k_mutex_unlock(&s_m);
	aw2_spi1_bus_unlock();
	return s_gap;
}
