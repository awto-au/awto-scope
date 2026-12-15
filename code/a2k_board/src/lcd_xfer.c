/* LCD pixel transfer: polled stores and DMA2 M2M into the FSMC data window. */
#include "lcd_priv.h"
#include "a2k/util/hexarg.h"

#if defined(CONFIG_AW2_LCD)

LOG_MODULE_DECLARE(a2k_lcd);

/* Polled pixel pushes: 16-bit stores, 8x unrolled (the loop branch costs flash wait states).
 * 32-bit stores lose pixels at the fast write timing (awto-2000#229). */
void lcd_push_fill(uint32_t n, uint16_t c)
{
	for (; n >= 8; n -= 8) {
		lcd_dat(c); lcd_dat(c); lcd_dat(c); lcd_dat(c);
		lcd_dat(c); lcd_dat(c); lcd_dat(c); lcd_dat(c);
	}
	while (n--) {
		lcd_dat(c);
	}
}

void lcd_push_buf(const uint16_t *p, uint32_t n)
{
	for (; n >= 8; n -= 8, p += 8) {
		lcd_dat(p[0]); lcd_dat(p[1]); lcd_dat(p[2]); lcd_dat(p[3]);
		lcd_dat(p[4]); lcd_dat(p[5]); lcd_dat(p[6]); lcd_dat(p[7]);
	}
	while (n--) {
		lcd_dat(*p++);
	}
}

/* Transfer path: DMA2 M2M into the LCD data window (FSMC has no request line).
 * Below CONFIG_AW2_LCD_DMA_MINPX the CPU store loop is cheaper than DMA setup + IRQ.
 * Derivation and crossover bench: awto-2000#235. */
#define LCD_DMA_MINPX  CONFIG_AW2_LCD_DMA_MINPX

#if defined(CONFIG_AW2_LCD_DEBUG)
void lcd_fill_polled(uint32_t n, uint16_t colour)
{
	lcd_push_fill(n, colour);
}
#endif

#if defined(CONFIG_AW2_LCD_DMA)
#include <zephyr/drivers/dma.h>

/* DMA2 Ch1, as stock fw_dma_blit (DMA1 Ch1 is ADC1's request line). v2bis numbers from 1. */
#define LCD_DMA_CH      1
/* driver caps block_size at 0xFFFF bytes: the chunk loop splits longer runs */

static K_SEM_DEFINE(s_dma_done, 0, 1);
static volatile int s_dma_status;

static void dma_cb(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev); ARG_UNUSED(user_data); ARG_UNUSED(channel);
	s_dma_status = status;
	k_sem_give(&s_dma_done);
}

/* Push n pixels to the LCD data window; src_inc=false repeats *src.
 * 16-bit units only: 32-bit splits into back-to-back writes that lose pixels (#229). */
#define UNIT 2U
static int lcd_dma_xfer(const void *src, uint32_t n, bool src_inc)
{
	const struct device *dma = DEVICE_DT_GET(DT_NODELABEL(dma2));
	struct dma_config cfg = {
		.channel_direction    = MEMORY_TO_MEMORY,
		.source_data_size     = UNIT,
		.dest_data_size       = UNIT,
		.source_burst_length  = 1,
		.dest_burst_length    = 1,
		.dma_callback         = dma_cb,
		.complete_callback_en = 0,
		.block_count          = 1,
	};

	while (n) {
		uint32_t chunk = MIN(n, 0xFFFFu / UNIT);
		struct dma_block_config blk = {
			.source_address  = (uint32_t)src,
			.dest_address    = (uint32_t)LCD_DATA_ADDR,
			.block_size      = chunk * UNIT,
			.source_addr_adj = src_inc ? DMA_ADDR_ADJ_INCREMENT : DMA_ADDR_ADJ_NO_CHANGE,
			.dest_addr_adj   = DMA_ADDR_ADJ_NO_CHANGE,
		};
		cfg.head_block = &blk;
		k_sem_reset(&s_dma_done);
		int rc = dma_config(dma, LCD_DMA_CH, &cfg);

		if (rc == 0) {
			rc = dma_start(dma, LCD_DMA_CH);
		}
		if (rc) {
			LOG_ERR("lcd dma: config/start rc %d", rc);
			return rc;
		}
		/* Limit 0.2 us/px (1.25 x slowest FSMC timing, awto-2000#229) + 1 tick (100 us) of
		 * K_USEC rounding. Expiry: stop the channel, log, give up. */
		uint32_t px = chunk, limit_us = px / 5U + 100U;

		if (k_sem_take(&s_dma_done, K_USEC(limit_us)) != 0) {
			dma_stop(dma, LCD_DMA_CH);
			LOG_ERR("lcd dma: %u px not done in %u us", px, limit_us);
			return -ETIMEDOUT;
		}
		dma_stop(dma, LCD_DMA_CH);
		if (s_dma_status < 0) {
			LOG_ERR("lcd dma: transfer error %d", s_dma_status);
			return s_dma_status;
		}
		if (src_inc) {
			src = (const uint8_t *)src + chunk * UNIT;
		}
		n -= chunk;
	}
	return 0;
}

void lcd_fill_dma(uint32_t n, uint16_t colour)
{
	static uint16_t s_colour;   /* static: DMA source must outlive this frame */

	s_colour = colour;
	(void)lcd_dma_xfer(&s_colour, n, false);
}

void lcd_blit_dma(const uint16_t *src, uint32_t n)
{
	(void)lcd_dma_xfer(src, n, true);
}
#endif /* CONFIG_AW2_LCD_DMA */

/* Small runs stay polled; a DMA wait sleeps the calling thread, so the LVGL flush thread
 * (LV_Z_FLUSH_THREAD) lets the main thread render the next band meanwhile. */
void lcd_blit(const uint16_t *p, uint32_t n)
{
#if defined(CONFIG_AW2_LCD_DMA)
	if (a2k_use_dma(n, LCD_DMA_MINPX)) {
		lcd_blit_dma(p, n);
		return;
	}
#endif
	lcd_push_buf(p, n);
}

#if defined(CONFIG_AW2_LCD_DEBUG)
void lcd_fill_pixels(uint32_t n, uint16_t colour)
{
#if defined(CONFIG_AW2_LCD_DMA)
	if (a2k_use_dma(n, LCD_DMA_MINPX)) {
		lcd_fill_dma(n, colour);
		return;
	}
#endif
	lcd_fill_polled(n, colour);
}
#endif

#endif /* CONFIG_AW2_LCD */
