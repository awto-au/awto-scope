#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_LCD)

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/display.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>
#include <soc.h>
#include "a2k_board/drv.h"
#include "a2k/util/hexarg.h"
#include "a2k_board/supervisor.h"
#include "a2k/zephyr/lvgl_task.h"

LOG_MODULE_REGISTER(a2k_lcd, LOG_LEVEL_INF);

/* FSMC Bank1: cmd@0x60000000 (A16=0/RS=0), data@0x60020000 (A16=1/RS=1) */
#define LCD_CMD_ADDR   ((volatile uint16_t *)0x60000000U)
#define LCD_DATA_ADDR  ((volatile uint16_t *)0x60020000U)

#define LCD_W 320
#define LCD_H 240

static a2k_drv_t s_status = { .name = "lcd" };

static inline void lcd_cmd(uint8_t cmd)  { *LCD_CMD_ADDR  = cmd; }
static inline void lcd_dat(uint16_t dat) { *LCD_DATA_ADDR = dat; }

/* Polled pixel pushes: 16-bit stores, 8x unrolled (the loop branch costs flash wait states).
 * 32-bit stores lose pixels at the fast write timing (awto-2000#229). */
static void lcd_push_fill(uint32_t n, uint16_t c)
{
	for (; n >= 8; n -= 8) {
		lcd_dat(c); lcd_dat(c); lcd_dat(c); lcd_dat(c);
		lcd_dat(c); lcd_dat(c); lcd_dat(c); lcd_dat(c);
	}
	while (n--) {
		lcd_dat(c);
	}
}

static void lcd_push_buf(const uint16_t *p, uint32_t n)
{
	for (; n >= 8; n -= 8, p += 8) {
		lcd_dat(p[0]); lcd_dat(p[1]); lcd_dat(p[2]); lcd_dat(p[3]);
		lcd_dat(p[4]); lcd_dat(p[5]); lcd_dat(p[6]); lcd_dat(p[7]);
	}
	while (n--) {
		lcd_dat(*p++);
	}
}

/* F1 CRL/CRH nibble: MODE=11 (50 MHz) with CNF=00 push-pull out, or CNF=10 AF push-pull */
#define PIN_OUT_PP 0x3u
#define PIN_AF_PP  0xBu

static void pin_cfg(GPIO_TypeDef *port, uint16_t mask, uint32_t nibble)
{
	for (int pin = 0; pin < 16; pin++) {
		if (!(mask & BIT(pin))) {
			continue;
		}
		volatile uint32_t *cr = pin < 8 ? &port->CRL : &port->CRH;
		uint32_t sh = (pin & 7) * 4;

		*cr = (*cr & ~(0xFu << sh)) | (nibble << sh);
	}
}

/* FSMC Bank1/NE1 + bus pins, as stock fw_lcd_gpio_periph_init, fw_lcd_fsmc_gpio_init and
 * fw_fsmc_lcd_bank_init (SPL FSMC_NORSRAMInit: NOR type, 16-bit, write enable,
 * mode B, ADDSET 2, DATAST 5). Without this every LCD access reads 0 (awto-2000#229). */
static void lcd_bus_init(void)
{
	RCC->AHBENR |= RCC_AHBENR_FSMCEN;
	RCC->APB2ENR |= RCC_APB2ENR_AFIOEN | RCC_APB2ENR_IOPBEN | RCC_APB2ENR_IOPDEN |
			RCC_APB2ENR_IOPEEN;

#if !defined(CONFIG_AW2_BACKLIGHT)
	RCC->APB2ENR |= RCC_APB2ENR_IOPAEN;
	pin_cfg(GPIOA, BIT(8), PIN_OUT_PP);   /* PA8 backlight full on, as stock fw_lcd_fsmc_gpio_init */
	GPIOA->BSRR = BIT(8);
#endif
	pin_cfg(GPIOB, BIT(9), PIN_OUT_PP);   /* PB9: stock drives it high before LCD init */
	GPIOB->BSRR = BIT(9);
	/* PD0/1/8/9/10/14/15 D2/D3/D13-15/D0/D1, PD4 NOE, PD5 NWE, PD7 NE1, PD11 A16 (RS) */
	pin_cfg(GPIOD, 0xc703 | BIT(4) | BIT(5) | BIT(7) | BIT(11), PIN_AF_PP);
	pin_cfg(GPIOE, 0xff80, PIN_AF_PP);    /* PE7-15: D4-D12 */

	/* EXTMOD: reads (panel ID) on BTR, writes on BWTR. Writes at the bench-clean
	 * minimum ADDSET 0 / DATAST 1 (awto-2000#229); reads keep the slow bring-up timing. */
	FSMC_Bank1->BTCR[1] = (2u << FSMC_BTRx_ADDSET_Pos) | (8u << FSMC_BTRx_DATAST_Pos) |
			      FSMC_BTRx_ACCMOD_0;
	FSMC_Bank1E->BWTR[0] = (0u << FSMC_BWTRx_ADDSET_Pos) | (1u << FSMC_BWTRx_DATAST_Pos) |
			       FSMC_BWTRx_ACCMOD_0;
	FSMC_Bank1->BTCR[0] = FSMC_BCRx_MTYP_1 | FSMC_BCRx_MWID_0 | FSMC_BCRx_FACCEN |
			      FSMC_BCRx_WREN | FSMC_BCRx_EXTMOD | FSMC_BCRx_MBKEN;
}

static void lcd_reset_pulse(bool skip_delays)
{
	/* PD3 = ILI9341 RESET# (active-low). DT alias lcd-reset → gpiod pin 3. */
	static const struct gpio_dt_spec rst =
		GPIO_DT_SPEC_GET(DT_ALIAS(lcd_reset), gpios);
	gpio_pin_configure_dt(&rst, GPIO_OUTPUT_INACTIVE);
	gpio_pin_set_dt(&rst, 1);   /* assert reset */
	if (!skip_delays) { k_msleep(5); }
	gpio_pin_set_dt(&rst, 0);   /* release reset */
	if (!skip_delays) { k_msleep(5); }
}

static void ili9341_init_seq(bool skip_delays)
{
	/* Mandatory per datasheet: SLPOUT → wait 120ms → DISPON.
	 * Everything else: minimal, from fw_lcd_init_seq cross-checked against datasheet. */
	lcd_cmd(0x01);              /* SWRESET */
	if (!skip_delays) { k_msleep(5); }
	lcd_cmd(0x11);              /* SLPOUT */
	if (!skip_delays) { k_msleep(120); }  /* mandatory: oscillator startup */
	lcd_cmd(0x3A);              /* COLMOD pixel format */
	lcd_dat(0x55);              /* RGB565 */
	lcd_cmd(0x36);              /* MADCTL: landscape 320x240 */
	lcd_dat(0xc8);              /* MY=1 MX=1 MV=0 BGR=1: confirmed from fw_lcd_init_seq @ 0x0800c954 */
	lcd_cmd(0x29);              /* DISPON */
}

/* ST7789V: stock fw_lcd_write_init_seq variant 1 (taken when ID4 != 0x9341) */
static void st7789_init_seq(bool skip_delays)
{
	static const uint8_t seq[] = {
		/* cmd, n, data... */
		0xD0, 2, 0xA4, 0x81,                           /* PWCTRL1 */
		0x3A, 1, 0x05,                                 /* COLMOD RGB565 */
		0xBB, 1, 0x35,                                 /* VCOMS */
		0xE0, 14, 0xD0, 0x00, 0x02, 0x07, 0x0B, 0x1A, 0x31, 0x54, 0x40, 0x29,
			  0x12, 0x12, 0x12, 0x17,              /* PVGAMCTRL */
		0xE1, 14, 0xD0, 0x00, 0x02, 0x07, 0x05, 0x25, 0x2D, 0x44, 0x45, 0x1C,
			  0x18, 0x16, 0x1C, 0x1D,              /* NVGAMCTRL */
		0x36, 1, 0xA0,   /* MADCTL MY|MV: landscape, found with `lcd madctl` (stock C0 is portrait here) */
		0x2A, 4, 0x00, 0x00, 0x01, 0x3F,               /* CASET 0..319 */
		0x2B, 4, 0x00, 0x00, 0x00, 0xEF,               /* RASET 0..239 */
	};

	for (size_t i = 0; i < sizeof(seq); i += 2 + seq[i + 1]) {
		lcd_cmd(seq[i]);
		for (uint8_t k = 0; k < seq[i + 1]; k++) {
			lcd_dat(seq[i + 2 + k]);
		}
	}
	lcd_cmd(0x11);              /* SLPOUT */
	if (!skip_delays) { k_msleep(108); }  /* stock 120 ms, -10 % */
	lcd_cmd(0x29);              /* DISPON */
}

static void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
	lcd_cmd(0x2A);
	lcd_dat(x0 >> 8); lcd_dat(x0 & 0xFF);
	lcd_dat(x1 >> 8); lcd_dat(x1 & 0xFF);
	lcd_cmd(0x2B);
	lcd_dat(y0 >> 8); lcd_dat(y0 & 0xFF);
	lcd_dat(y1 >> 8); lcd_dat(y1 & 0xFF);
	lcd_cmd(0x2C);              /* RAMWR */
}

/* Transfer path: DMA2 M2M into the LCD data window (FSMC has no request line).
 * Below CONFIG_AW2_LCD_DMA_MINPX the CPU store loop is cheaper than DMA setup + IRQ.
 * Derivation and crossover bench: awto-2000#235. */
#define LCD_DMA_MINPX  CONFIG_AW2_LCD_DMA_MINPX

#if defined(CONFIG_AW2_LCD_DEBUG)
static void lcd_fill_polled(uint32_t n, uint16_t colour)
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
		/* worst case 158 ns/px (slowest bench FSMC timing, awto-2000#229) x1.25 = 0.2 us/px,
		 * + 1 tick (100 us) of K_USEC rounding. Expiry: stop the channel, log, give up. */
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

static void lcd_fill_dma(uint32_t n, uint16_t colour)
{
	static uint16_t s_colour;   /* static: DMA source must outlive this frame */

	s_colour = colour;
	(void)lcd_dma_xfer(&s_colour, n, false);
}

static void lcd_blit_dma(const uint16_t *src, uint32_t n)
{
	(void)lcd_dma_xfer(src, n, true);
}
#endif /* CONFIG_AW2_LCD_DMA */

/* Small runs stay polled; a DMA wait sleeps the calling thread, so the LVGL flush thread
 * (LV_Z_FLUSH_THREAD) lets the main thread render the next band meanwhile. */
static void lcd_blit(const uint16_t *p, uint32_t n)
{
#if defined(CONFIG_AW2_LCD_DMA)
	if (n >= LCD_DMA_MINPX) {
		lcd_blit_dma(p, n);
		return;
	}
#endif
	lcd_push_buf(p, n);
}

#if defined(CONFIG_AW2_LCD_DEBUG)
static void lcd_fill_pixels(uint32_t n, uint16_t colour)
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

/* ---- Zephyr display driver API ------------------------------------------
 * Implements struct display_driver_api so LVGL can use this device directly
 * via display_write(). Registered as DT_NODELABEL(ili9341_fsmc).
 */
static int zd_write(const struct device *dev, const uint16_t x, const uint16_t y,
		    const struct display_buffer_descriptor *desc, const void *buf)
{
	ARG_UNUSED(dev);
	if (!s_status.ok) {
		/* No panel detected at init (issue #155) — headless mode. Silently
		 * discard the write instead of dribbling pixels into a disconnected
		 * FSMC bus. LVGL still thinks it has a display and keeps rendering
		 * into its VDB; we just never push it out over FSMC. */
		return 0;
	}
	const uint16_t w = desc->width;
	const uint16_t h = desc->height;
	const uint16_t pitch = desc->pitch;   /* pixels between row starts; may exceed width */
	const uint16_t *p = (const uint16_t *)buf;

	lcd_set_window(x, y, x + w - 1, y + h - 1);   /* ends with RAMWR cmd */
	if (pitch == w) {
		/* LVGL partial-render flush: one tightly packed block per VDB buffer */
		lcd_blit(p, (uint32_t)w * h);
	} else {
		/* Stride-aligned rows — skip padding between rows */
		for (uint16_t row = 0; row < h; row++) {
			lcd_blit(p, w);
			p += pitch;
		}
	}
	return 0;
}

static int zd_blanking_on(const struct device *dev)  { ARG_UNUSED(dev); return 0; }
static int zd_blanking_off(const struct device *dev) { ARG_UNUSED(dev); return 0; }

static void zd_get_capabilities(const struct device *dev,
				struct display_capabilities *caps)
{
	ARG_UNUSED(dev);
	caps->x_resolution      = LCD_W;
	caps->y_resolution      = LCD_H;
	caps->supported_pixel_formats = PIXEL_FORMAT_RGB_565;
	caps->current_pixel_format    = PIXEL_FORMAT_RGB_565;
	caps->current_orientation     = DISPLAY_ORIENTATION_NORMAL;
}

static int zd_set_pixel_format(const struct device *dev,
				const enum display_pixel_format fmt)
{
	ARG_UNUSED(dev);
	return (fmt == PIXEL_FORMAT_RGB_565) ? 0 : -ENOTSUP;
}

static DEVICE_API(display, s_display_api) = {
	.write              = zd_write,
	.blanking_on        = zd_blanking_on,
	.blanking_off       = zd_blanking_off,
	.get_capabilities   = zd_get_capabilities,
	.set_pixel_format   = zd_set_pixel_format,
};

#if defined(CONFIG_AW2_LCD_DEBUG)
static void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t colour);
static void lcd_color_test(void);
static void lcd_transfer_bench(void);
#endif

/* ---- Zephyr device registration -----------------------------------------
 * Two-phase init: zd_init() at POST_KERNEL marks device ready (no hardware
 * work); lcd_hw_init() at APPLICATION/80 does the actual reset + sequence,
 * before LVGL auto-init at APPLICATION/90 makes the first display_write call.
 */
#define ILI9341_FSMC_NODE DT_NODELABEL(ili9341_fsmc)
#if DT_NODE_EXISTS(ILI9341_FSMC_NODE)
static int zd_init(const struct device *dev)
{
	/* POST_KERNEL init — k_msleep not available (preemption not yet enabled).
	 * Just mark the device ready so LVGL auto-init (APPLICATION/90) can bind it.
	 * Full hardware init happens in lcd_hw_init() at APPLICATION/80. */
	ARG_UNUSED(dev);
	return 0;
}

/* Read ID4 (0xD3) response: dummy, 0x00, 0x93, 0x41 on an ILI9341.
 * Each *LCD_DATA_ADDR read consumes one byte (8-bit bus, 16-bit FSMC).
 * OEM fw_lcd_read_id discards TWO reads before assembling the ID word. */
static uint16_t lcd_read_id(void)
{
	lcd_cmd(0xD3);
	(void)*LCD_DATA_ADDR;           /* dummy */
	(void)*LCD_DATA_ADDR;           /* 0x00 */
	uint16_t id = (uint16_t)((*LCD_DATA_ADDR & 0xFF) << 8);  /* 0x93 */
	id |= (uint16_t)(*LCD_DATA_ADDR & 0xFF);                  /* 0x41 */
	return id;
}

/* RDDID (0x04): dummy, then 3 ID bytes; ST7789V answers 0x85 0x85 0x52 */
static uint32_t lcd_read_rddid(void)
{
	lcd_cmd(0x04);
	(void)*LCD_DATA_ADDR;           /* dummy */
	uint32_t id = 0;

	for (int i = 0; i < 3; i++) {
		id = (id << 8) | (*LCD_DATA_ADDR & 0xFF);
	}
	return id;
}

#define ST7789_RDDID 0x858552u

static int lcd_hw_init(void)
{
	s_status.enabled = true;
	bool renode = a2k_is_renode();
	if (!renode) {
		lcd_bus_init();   /* Renode models the bus as plain memory: no FSMC registers */
	}
	/* stock order: reset, read ID, reset, init sequence for the detected controller */
	lcd_reset_pulse(renode);
	uint16_t id4 = lcd_read_id();
	uint32_t rddid = lcd_read_rddid();

	lcd_reset_pulse(renode);
	if (id4 == 0x9341) {
		ili9341_init_seq(renode);
		LOG_INF("lcd: ok, ILI9341 (ID4 0x%04x) 320x240 RGB565", id4);
	} else if (rddid == ST7789_RDDID) {
		/* ST7789V reads ID4 as 0: the old "LCD_ID=0 means no panel" rule was wrong */
		st7789_init_seq(renode);
		LOG_INF("lcd: ok, ST7789V (RDDID 0x%06x) 320x240 RGB565", rddid);
	} else {
		s_status.ok  = false;
		s_status.err = -ENODEV;
		LOG_ERR("lcd: no known panel (ID4 0x%04x, RDDID 0x%06x); continuing headless, "
			"display writes will be discarded", id4, rddid);
		return 0;   /* not a fatal boot error — keep going without a display */
	}

	s_status.ok = true;
	/* GRAM survives an MCU reset; LVGL only paints what it draws, so clear stale pixels */
	lcd_set_window(0, 0, LCD_W - 1, LCD_H - 1);
	lcd_push_fill((uint32_t)LCD_W * LCD_H, 0x0000);

#if defined(CONFIG_AW2_LCD_DEBUG)
	lcd_color_test();
	lcd_transfer_bench();
#endif
	return 0;
}
/* Priority 80 — before LVGL auto-init (priority 90) so display is ready when LVGL binds it. */
SYS_INIT(lcd_hw_init, APPLICATION, 80);
DEVICE_DT_DEFINE(ILI9341_FSMC_NODE, zd_init, NULL, NULL, NULL,
		 POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, &s_display_api);
#endif

#if defined(CONFIG_AW2_LCD_DEBUG)
static void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t colour)
{
	lcd_set_window(x, y, x + w - 1, y + h - 1);
	lcd_fill_pixels((uint32_t)w * h, colour);
}

static void lcd_color_test(void)
{
	/* Corner blocks — confirmed orientation and RGB byte order in Renode PNG
	 * before touching real hardware. 40x40 at each corner + centre. */
	lcd_fill_rect(          0,           0, 40, 40, 0xF800); /* top-left:     RED   */
	lcd_fill_rect(LCD_W - 40,           0, 40, 40, 0x07E0); /* top-right:    GREEN */
	lcd_fill_rect(          0, LCD_H - 40, 40, 40, 0x001F); /* bottom-left:  BLUE  */
	lcd_fill_rect(LCD_W - 40, LCD_H - 40, 40, 40, 0xFFFF); /* bottom-right: WHITE */
	lcd_fill_rect(LCD_W/2 - 20, LCD_H/2 - 20, 40, 40, 0xFFE0); /* centre:  YELLOW */
	LOG_INF("lcd: color test drawn");
}

static void lcd_transfer_bench(void)
{
	/* Crossover bench — issue #54. 1000 iterations each, total cycles / 1000.
	 * First row where dma_avg < polled_avg → set CONFIG_LCD_DMA_MINPX to that N. */
#define BENCH_ITERS 1000
	static const uint16_t sizes[] = {1, 2, 3, 4, 8, 16, 32, 64, 128, 256, 320, 0};
	const uint16_t colour = 0x1234;
	uint32_t t0, t1;

	LOG_INF("lcd_bench  n    polled(cy)    dma(cy)   winner  (%u iters, cy=CPU cycles)", BENCH_ITERS);
	for (int i = 0; sizes[i]; i++) {
		uint16_t n = sizes[i];
		uint32_t cy_polled, cy_dma;

		lcd_set_window(0, LCD_H - 1, n - 1, LCD_H - 1);
		t0 = k_cycle_get_32();
		for (int r = 0; r < BENCH_ITERS; r++) { lcd_fill_polled(n, colour); }
		t1 = k_cycle_get_32();
		cy_polled = (t1 - t0) / BENCH_ITERS;

#if defined(CONFIG_AW2_LCD_DMA)
		lcd_set_window(0, LCD_H - 1, n - 1, LCD_H - 1);
		t0 = k_cycle_get_32();
		for (int r = 0; r < BENCH_ITERS; r++) { lcd_fill_dma(n, colour); }
		t1 = k_cycle_get_32();
		cy_dma = (t1 - t0) / BENCH_ITERS;
		LOG_INF("           %4u  %10u  %8u   %s",
			n, cy_polled, cy_dma,
			(cy_dma < cy_polled) ? "DMA  <--" : "polled");
#else
		LOG_INF("           %4u  %10u  (no DMA)", n, cy_polled);
#endif
	}
	LOG_INF("lcd_bench  done");
}
#endif /* CONFIG_AW2_LCD_DEBUG */

const a2k_drv_t *lcd_status(void) { return &s_status; }

#endif /* CONFIG_AW2_LCD */

#if defined(CONFIG_AW2_LCD)
/* Bring-up: `lcd test` draws corner blocks (TL red, TR green, BL blue, BR white, centre
 * yellow) on black; `lcd madctl <hex>` rewrites MADCTL. Writes race LVGL: test when idle. */
static void sh_fill(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t c)
{
	lcd_set_window(x, y, x + w - 1, y + h - 1);
	lcd_push_fill((uint32_t)w * h, c);
}

static int cmd_lcd_test(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	sh_fill(0, 0, LCD_W, LCD_H, 0x0000);
	sh_fill(0, 0, 40, 40, 0xF800);
	sh_fill(LCD_W - 40, 0, 40, 40, 0x07E0);
	sh_fill(0, LCD_H - 40, 40, 40, 0x001F);
	sh_fill(LCD_W - 40, LCD_H - 40, 40, 40, 0xFFFF);
	sh_fill(LCD_W / 2 - 20, LCD_H / 2 - 20, 40, 40, 0xFFE0);
	sh_fill(0, 60, LCD_W, 4, 0xF81F);   /* magenta bar across the top third */
	shell_print(sh, "lcd: test pattern drawn");
	return 0;
}

static int cmd_lcd_madctl(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "usage: lcd madctl <hex>");
		return -EINVAL;
	}
	uint8_t v = (uint8_t)strtoul(argv[1], NULL, 16);

	lcd_cmd(0x36);
	lcd_dat(v);
	shell_print(sh, "lcd: MADCTL=0x%02x", v);
	return 0;
}

/* `lcd timing [<addset> <datast>]`: rewrite the FSMC write timing (BWTR1, mode A) live. */
static int cmd_lcd_timing(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 3) {
		uint32_t as = strtoul(argv[1], NULL, 0) & 0xF, ds = strtoul(argv[2], NULL, 0) & 0xFF;

		if (ds == 0) {
			shell_error(sh, "DATAST must be >= 1");
			return -EINVAL;
		}
		FSMC_Bank1E->BWTR[0] = (as << FSMC_BWTRx_ADDSET_Pos) | (ds << FSMC_BWTRx_DATAST_Pos) |
				       FSMC_BWTRx_ACCMOD_0;
	}
	uint32_t w = FSMC_Bank1E->BWTR[0];

	shell_print(sh, "lcd: write ADDSET=%u DATAST=%u (BWTR1=0x%08x, read BTR1=0x%08x) HCLK=%u MHz",
		    (unsigned int)((w & FSMC_BWTRx_ADDSET_Msk) >> FSMC_BWTRx_ADDSET_Pos),
		    (unsigned int)((w & FSMC_BWTRx_DATAST_Msk) >> FSMC_BWTRx_DATAST_Pos),
		    (unsigned int)w, (unsigned int)FSMC_Bank1->BTCR[1],
		    sys_clock_hw_cycles_per_sec() / 1000000U);
	return 0;
}

/* Frames of one transfer mode; returns elapsed us, or 0 on a bad mode.
 * poll/dma = constant-colour fills; pblit/blit = from flash (incrementing source, the LVGL path). */
static uint32_t bench_frames(const char *mode, uint32_t frames)
{
	static const uint16_t cols[] = { 0xF800, 0x07E0, 0x001F, 0xFFFF };
	const uint32_t px = (uint32_t)LCD_W * LCD_H;
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t f = 0; f < frames; f++) {
		if (strcmp(mode, "poll") == 0) {
			sh_fill(0, 0, LCD_W, LCD_H, cols[f % ARRAY_SIZE(cols)]);
		} else if (strcmp(mode, "pblit") == 0) {
			lcd_set_window(0, 0, LCD_W - 1, LCD_H - 1);
			lcd_push_buf((const uint16_t *)DT_REG_ADDR(DT_CHOSEN(zephyr_flash)), px);
#if defined(CONFIG_AW2_LCD_DMA)
		} else if (strcmp(mode, "dma") == 0) {
			lcd_set_window(0, 0, LCD_W - 1, LCD_H - 1);
			lcd_fill_dma(px, cols[f % ARRAY_SIZE(cols)]);
		} else if (strcmp(mode, "blit") == 0) {
			lcd_set_window(0, 0, LCD_W - 1, LCD_H - 1);
			lcd_blit_dma((const uint16_t *)DT_REG_ADDR(DT_CHOSEN(zephyr_flash)), px);
#endif
		} else {
			return 0;
		}
	}
	return k_cyc_to_us_floor32(k_cycle_get_32() - t0);
}

#if defined(CONFIG_AW2_BENCH_LOAD)
/* Counter thread below every other thread (idle level; shell, usb, acq are at <= 14), started
 * only for a run and told to exit after it. Its count rate is the CPU left over. */
static K_THREAD_STACK_DEFINE(s_cnt_stack, 384);
static struct k_thread s_cnt_thr;
static volatile uint32_t s_cnt;
static volatile bool s_cnt_stop;

static void cnt_entry(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	while (!s_cnt_stop) {
		s_cnt++;
	}
}

static void cnt_start(void)
{
	s_cnt_stop = false;
	k_thread_create(&s_cnt_thr, s_cnt_stack, K_THREAD_STACK_SIZEOF(s_cnt_stack), cnt_entry,
			NULL, NULL, NULL, K_IDLE_PRIO, 0, K_NO_WAIT);
}

/* The thread exits on its next pass once scheduled; join 10 ms, expiry: abort */
static void cnt_stop(void)
{
	s_cnt_stop = true;
	if (k_thread_join(&s_cnt_thr, K_MSEC(10)) != 0) {
		k_thread_abort(&s_cnt_thr);
	}
}

/* `lcd bench load <mode> [frames]`: counts per ms with the shell idle vs during the blits */
static int cmd_lcd_bench_load(const struct shell *sh, size_t argc, char **argv)
{
	const uint32_t frames = (argc > 2) ? strtoul(argv[2], NULL, 0) : 8;
	const uint32_t idle_ms = 100;

	a2k_lvgl_pause(true);   /* no render in the idle window or the run (LVGL also races the raw writes) */
	cnt_start();

	uint32_t c0 = s_cnt;

	k_msleep(idle_ms);
	uint32_t idle = s_cnt - c0;

	c0 = s_cnt;
	uint32_t us = bench_frames(argv[1], frames);
	uint32_t busy = s_cnt - c0;

	cnt_stop();
	a2k_lvgl_pause(false);
	if (!us) {
		shell_error(sh, "usage: lcd bench load <poll|pblit|dma|blit> [frames]");
		return -EINVAL;
	}
	/* free % = busy rate / idle rate; idle rate = idle / (idle_ms * 1000 us) */
	uint32_t free_pm = (uint32_t)((uint64_t)busy * idle_ms * 1000U * 1000U / ((uint64_t)idle * us));

	shell_print(sh, "lcd bench load %s: %u us/frame, counter idle %u / %u ms, busy %u / %u us, "
		    "CPU free %u.%u %%", argv[1], us / frames, idle, idle_ms, busy, us,
		    free_pm / 10, free_pm % 10);
	return 0;
}
#endif

/* `lcd bench [poll|pblit|dma|blit]`, or `lcd bench load <mode> [frames]` */
static int cmd_lcd_bench(const struct shell *sh, size_t argc, char **argv)
{
	const char *mode = (argc > 1) ? argv[1] : "poll";
	const uint32_t frames = 8, px = (uint32_t)LCD_W * LCD_H;

#if defined(CONFIG_AW2_BENCH_LOAD)
	if (argc > 2 && strcmp(mode, "load") == 0) {
		return cmd_lcd_bench_load(sh, argc - 1, argv + 1);
	}
#endif
	uint32_t us = bench_frames(mode, frames);

	if (!us) {
		shell_error(sh, "usage: lcd bench [poll|pblit|dma|blit]");
		return -EINVAL;
	}
	shell_print(sh, "lcd bench %s: %u us/frame, %u ns/pixel, %u Mpx/s", mode,
		    us / frames, (uint32_t)((uint64_t)us * 1000U / (frames * px)),
		    (uint32_t)((uint64_t)frames * px / us));
	sh_fill(0, 0, LCD_W, LCD_H, 0x0000);   /* blit modes leave flash bytes on screen */
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_lcd,
	SHELL_CMD(test, NULL, "draw corner test pattern", cmd_lcd_test),
	SHELL_CMD(madctl, NULL, "set MADCTL <hex>", cmd_lcd_madctl),
	SHELL_CMD(timing, NULL, "FSMC write timing [<addset> <datast>]", cmd_lcd_timing),
	SHELL_CMD(bench, NULL, "time 8 full-screen writes [poll|pblit|dma|blit]; load <mode> [n]: CPU free", cmd_lcd_bench),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(lcd, &sub_lcd, "LCD bring-up", cmd_lcd_test);
#endif /* CONFIG_AW2_LCD */
