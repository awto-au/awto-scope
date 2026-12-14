#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_LCD)

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/display.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <soc.h>
#include "a2k_board/drv.h"
#include "a2k_board/supervisor.h"

LOG_MODULE_REGISTER(a2k_lcd, LOG_LEVEL_INF);

/* FSMC Bank1: cmd@0x60000000 (A16=0/RS=0), data@0x60020000 (A16=1/RS=1) */
#define LCD_CMD_ADDR   ((volatile uint16_t *)0x60000000U)
#define LCD_DATA_ADDR  ((volatile uint16_t *)0x60020000U)

#define LCD_W 320
#define LCD_H 240

static a2k_drv_t s_status = { .name = "lcd" };

static inline void lcd_cmd(uint8_t cmd)  { *LCD_CMD_ADDR  = cmd; }
static inline void lcd_dat(uint16_t dat) { *LCD_DATA_ADDR = dat; }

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

/* ---- Transfer path selection --------------------------------------------
 * The caller (lcd_fill_rect, lcd_blit) does NOT choose polled vs DMA.
 * The IO layer decides based on pixel count vs LCD_DMA_MINPX threshold.
 *
 * Pattern from awto-l8 lcdts_io_xpt2046_spi_hal.c:
 *   DMA_MINSIZE = 16 — below this the DMA setup cost exceeds the transfer time.
 *   Above it, DMA frees the CPU during the transfer.
 *
 * For FSMC (memory-mapped, no SPI DMA request line): DMA1 M2M mode writes from
 * a const-colour SRAM word to LCD_DATA_ADDR repeatedly. Same threshold applies.
 * Threshold is calibrated by lcd_transfer_bench() on first boot under LCD_DEBUG.
 */
#define LCD_DMA_MINPX  16   /* pixels: below this, polled is faster */

#if defined(CONFIG_AW2_LCD_DEBUG) || (defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED))
static void lcd_fill_polled(uint32_t n, uint16_t colour)
{
	while (n--) { lcd_dat(colour); }
}
#endif

#if defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED)
#include <zephyr/drivers/dma.h>
static K_SEM_DEFINE(s_dma_done, 0, 1);

static void dma_cb(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev); ARG_UNUSED(user_data); ARG_UNUSED(channel);
	k_sem_give(&s_dma_done);
}

static void lcd_fill_dma(uint32_t n, uint16_t colour)
{
	/* DMA1 M2M: constant SRAM source → LCD_DATA_ADDR (FSMC data window).
	 * Source address held fixed (circular fill), dest fixed (always same FSMC reg).
	 * DMA1 Ch1 used for M2M on STM32F103 (no peripheral request needed). */
	static uint16_t s_colour;
	s_colour = colour;
	const struct device *dma = DEVICE_DT_GET(DT_NODELABEL(dma1));
	struct dma_config cfg = {
		.channel_direction   = MEMORY_TO_MEMORY,
		.source_data_size    = 2,
		.dest_data_size      = 2,
		.source_burst_length = 1,
		.dest_burst_length   = 1,
		.dma_callback        = dma_cb,
		.complete_callback_en = 1,
	};
	/* DMA NDTR max = 65535 per transfer — chunk if n > 65535 */
	while (n) {
		uint16_t chunk = (n > 65535) ? 65535 : (uint16_t)n;
		struct dma_block_config blk = {
			.source_address    = (uint32_t)&s_colour,
			.dest_address      = (uint32_t)LCD_DATA_ADDR,
			.block_size        = (uint32_t)chunk * 2,
			.source_addr_adj   = DMA_ADDR_ADJ_NO_CHANGE,
			.dest_addr_adj     = DMA_ADDR_ADJ_NO_CHANGE,
		};
		cfg.head_block = &blk;
		dma_config(dma, 0, &cfg);
		k_sem_reset(&s_dma_done);
		dma_start(dma, 0);
		k_sem_take(&s_dma_done, K_FOREVER);
		n -= chunk;
	}
}

/*
 * lcd_blit_dma — issue #125: DMA1 M2M flush of a real (varying-pixel) LVGL
 * partial render buffer, as opposed to lcd_fill_dma()'s constant-colour fill.
 * Source address INCREMENTS through the caller's buffer; dest stays fixed at
 * the FSMC data register (peripheral behaves like a FIFO — every 16-bit write
 * lands on the current window pixel and auto-advances the ILI9341's internal
 * GRAM cursor, so the MCU-side dest address never needs to move).
 *
 * DMA1 NDTR max = 65535 transfers; a full LV_Z_VDB_SIZE partial buffer
 * (~4600 px, see prj.conf comment) is always under that ceiling in one shot,
 * but chunk defensively anyway in case a caller ever passes a bigger blit.
 */
static void lcd_blit_dma(const uint16_t *src, uint32_t n)
{
	const struct device *dma = DEVICE_DT_GET(DT_NODELABEL(dma1));
	struct dma_config cfg = {
		.channel_direction   = MEMORY_TO_MEMORY,
		.source_data_size    = 2,
		.dest_data_size      = 2,
		.source_burst_length = 1,
		.dest_burst_length   = 1,
		.dma_callback        = dma_cb,
		.complete_callback_en = 1,
	};
	while (n) {
		uint16_t chunk = (n > 65535) ? 65535 : (uint16_t)n;
		struct dma_block_config blk = {
			.source_address  = (uint32_t)src,
			.dest_address    = (uint32_t)LCD_DATA_ADDR,
			.block_size      = (uint32_t)chunk * 2,
			.source_addr_adj = DMA_ADDR_ADJ_INCREMENT,
			.dest_addr_adj   = DMA_ADDR_ADJ_NO_CHANGE,
		};
		cfg.head_block = &blk;
		dma_config(dma, 0, &cfg);
		k_sem_reset(&s_dma_done);
		dma_start(dma, 0);
		k_sem_take(&s_dma_done, K_FOREVER);
		src += chunk;
		n   -= chunk;
	}
}
#endif /* CONFIG_DMA && CONFIG_AW2_HW_VALIDATED */

#if defined(CONFIG_AW2_LCD_DEBUG) || (defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED))
static void lcd_fill_pixels(uint32_t n, uint16_t colour)
{
#if defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED)
	if (n >= LCD_DMA_MINPX) {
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
		/* Tightly packed — single bulk transfer. This is the path LVGL's
		 * partial-render flush_cb takes (issue #125): one call per VDB
		 * buffer (~4600px/9KB, LV_Z_VDB_SIZE=6 in prj.conf), tightly
		 * packed since LVGL's own draw buffer has no row padding. */
		uint32_t n = (uint32_t)w * h;
#if defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED)
		if (n >= LCD_DMA_MINPX) {
			lcd_blit_dma(p, n);
		} else {
			while (n--) { lcd_dat(*p++); }
		}
#else
		/* Renode / not-yet-hardware-validated: polled path only. */
		while (n--) { lcd_dat(*p++); }
#endif
	} else {
		/* Stride-aligned rows — skip padding between rows */
		for (uint16_t row = 0; row < h; row++) {
			for (uint16_t col = 0; col < w; col++) {
				lcd_dat(p[col]);
			}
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

#if defined(CONFIG_DMA) && defined(CONFIG_AW2_HW_VALIDATED)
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
	for (uint32_t n = (uint32_t)w * h; n; n--) {
		lcd_dat(c);
	}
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

/* `lcd bench`: 8 full-screen polled fills (alternating colours), time per frame. */
static int cmd_lcd_bench(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc); ARG_UNUSED(argv);
	static const uint16_t cols[] = { 0xF800, 0x07E0, 0x001F, 0xFFFF };
	const uint32_t frames = 8, px = (uint32_t)LCD_W * LCD_H;
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t f = 0; f < frames; f++) {
		sh_fill(0, 0, LCD_W, LCD_H, cols[f % ARRAY_SIZE(cols)]);
	}
	uint32_t cy = k_cycle_get_32() - t0;
	uint32_t us = (uint32_t)((uint64_t)cy * 1000000U / sys_clock_hw_cycles_per_sec());

	shell_print(sh, "lcd bench: %u us/frame, %u ns/pixel, %u Mpx/s",
		    us / frames, (uint32_t)((uint64_t)us * 1000U / (frames * px)),
		    (uint32_t)((uint64_t)frames * px / us));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_lcd,
	SHELL_CMD(test, NULL, "draw corner test pattern", cmd_lcd_test),
	SHELL_CMD(madctl, NULL, "set MADCTL <hex>", cmd_lcd_madctl),
	SHELL_CMD(timing, NULL, "FSMC write timing [<addset> <datast>]", cmd_lcd_timing),
	SHELL_CMD(bench, NULL, "time 8 full-screen fills", cmd_lcd_bench),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(lcd, &sub_lcd, "LCD bring-up", cmd_lcd_test);
#endif /* CONFIG_AW2_LCD */
