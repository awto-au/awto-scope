/* LCD pixel transfer: polled stores and DMA2 M2M into the FSMC data window. */
#include "lcd_priv.h"
#include "a2k_board/lcd.h"
#include "a2k/util/hexarg.h"
#include "a2k/zephyr/lvgl_task.h"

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
/* Longest CPU stall: internal flash page erase (calibration NVS write/GC), tERASE 3.5 ms
 * (APM32F103xE DS V2.2 Table 31) x1.25. SPI1 fast path and other irq_locks are shorter. */
#define LCD_STALL_US    4375U
/* driver caps block_size at 0xFFFF bytes: the chunk loop splits longer runs */

static K_SEM_DEFINE(s_dma_done, 0, 1);
static volatile int s_dma_status;
static atomic_t s_fault_n, s_fault_total;
static volatile uint32_t s_fault_px, s_fault_limit_us;
static volatile int s_fault_rc;

/* Flush-thread stack is 512 B: no LOG_* here (awto-2000#285). Record; the supervisor logs and redraws. */
static void dma_fault(int rc, uint32_t px, uint32_t limit_us)
{
	s_fault_rc = rc;
	s_fault_px = px;
	s_fault_limit_us = limit_us;
	atomic_inc(&s_fault_total);
	atomic_inc(&s_fault_n);
}

bool lcd_dma_fault_take(struct lcd_dma_fault *f)
{
	atomic_val_t n = atomic_set(&s_fault_n, 0);

	if (n == 0) {
		return false;
	}
	f->rc = s_fault_rc;
	f->px = s_fault_px;
	f->limit_us = s_fault_limit_us;
	f->count = (uint32_t)n;
	f->total = (uint32_t)atomic_get(&s_fault_total);
	return true;
}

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
			dma_stop(dma, LCD_DMA_CH);
			dma_fault(rc, chunk, 0);
			return rc;
		}
		/* Waits for DMA done: wire 0.2 us/px (1.25 x slowest FSMC, #229) + LCD_STALL_US + 1 tick
		 * (100 us) of K_USEC rounding. Expiry: stop, clear sem, record for the supervisor (#285). */
		uint32_t px = chunk, limit_us = px / 5U + LCD_STALL_US + 100U;

		if (k_sem_take(&s_dma_done, K_USEC(limit_us)) != 0) {
			dma_stop(dma, LCD_DMA_CH);
			k_sem_reset(&s_dma_done);
			dma_fault(-ETIMEDOUT, px, limit_us);
			return -ETIMEDOUT;
		}
		dma_stop(dma, LCD_DMA_CH);
		if (s_dma_status < 0) {
			dma_fault(s_dma_status, px, limit_us);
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

/* Supervisor thread (it drives LVGL): log a recorded fault, redraw the whole screen. */
void lcd_dma_recover(void)
{
	struct lcd_dma_fault f;

	if (lcd_dma_fault_take(&f)) {
		LOG_ERR("lcd dma: rc %d, %u px, limit %u us, %u since last, %u total; full redraw",
			f.rc, f.px, f.limit_us, f.count, f.total);
		a2k_lvgl_invalidate_all();
	}
}
#else
void lcd_dma_recover(void) {}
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
