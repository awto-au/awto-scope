/* LCD panel: FSMC bus, ILI9341 / ST7789V init, Zephyr display driver, device registration. */
#include "lcd_priv.h"

#if defined(CONFIG_AW2_LCD)

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/display.h>
#include <string.h>
#include "a2k_board/drv.h"
#include "a2k_board/supervisor.h"

LOG_MODULE_REGISTER(a2k_lcd, LOG_LEVEL_INF);

static a2k_drv_t s_status = { .name = "lcd" };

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

static void lcd_set_area(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
	lcd_cmd(0x2A);
	lcd_dat(x0 >> 8); lcd_dat(x0 & 0xFF);
	lcd_dat(x1 >> 8); lcd_dat(x1 & 0xFF);
	lcd_cmd(0x2B);
	lcd_dat(y0 >> 8); lcd_dat(y0 & 0xFF);
	lcd_dat(y1 >> 8); lcd_dat(y1 & 0xFF);
}

void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
	lcd_set_area(x0, y0, x1, y1);
	lcd_cmd(0x2C);              /* RAMWR */
}

/* Serialises the LVGL flush thread (zd_write) against GRAM readback */
static K_MUTEX_DEFINE(s_lcd_bus);
static uint8_t s_colmod;    /* 16 bpp COLMOD value of the detected panel, restored after a read */

/* FSMC read timing for GRAM reads: ST7789V TRDLFM 355 ns, TRDHFM 90 ns, TRCFM 450 ns
 * (ILI9341 same). Rounded up to whole HCLKs; the ID-read timing is too fast for GRAM. */
static uint32_t gram_read_btr(void)
{
	uint32_t mhz = sys_clock_hw_cycles_per_sec() / 1000000U;
	uint32_t ds = (355U * mhz + 999U) / 1000U, as = MIN((90U * mhz + 999U) / 1000U, 15U);

	return (as << FSMC_BTRx_ADDSET_Pos) | (MIN(ds, 255U) << FSMC_BTRx_DATAST_Pos) |
	       FSMC_BTRx_ACCMOD_0;
}

static inline uint16_t rgb666_to_565(uint16_t r, uint16_t g, uint16_t b)
{
	return (uint16_t)(((r & 0x3E) << 10) | ((g & 0x3F) << 5) | ((b & 0x3E) >> 1));
}

/* Read n pixels of row y from x as RGB565. RAMRD is 18-bit only and needs COLMOD 0x66
 * (ST7789V 9.1.23); on the 16-bit bus 3 words carry 2 pixels, 6-bit fields in D15..10 / D7..2. */
int lcd_read_px(uint16_t x, uint16_t y, uint16_t n, uint16_t *out)
{
	if (!s_status.ok || n == 0 || x + n > LCD_W || y >= LCD_H) {
		return -EINVAL;
	}
	bool renode = a2k_is_renode();

	k_mutex_lock(&s_lcd_bus, K_FOREVER);
	uint32_t btr = 0;

	if (!renode) {   /* Renode has no FSMC registers */
		btr = FSMC_Bank1->BTCR[1];
		FSMC_Bank1->BTCR[1] = gram_read_btr();
	}
	lcd_cmd(0x3A);
	lcd_dat(0x66);
	lcd_set_area(x, y, x + n - 1, y);
	lcd_cmd(0x2E);              /* RAMRD */
	(void)*LCD_DATA_ADDR;       /* dummy */
	for (uint16_t i = 0; i < n; i += 2) {
		uint16_t w0 = *LCD_DATA_ADDR, w1 = *LCD_DATA_ADDR;

		out[i] = rgb666_to_565(w0 >> 10, w0 >> 2, w1 >> 10);
		if (i + 1 < n) {
			uint16_t w2 = *LCD_DATA_ADDR;

			out[i + 1] = rgb666_to_565(w1 >> 2, w2 >> 10, w2 >> 2);
		}
	}
	lcd_cmd(0x3A);              /* any command ends the read */
	lcd_dat(s_colmod);
	if (!renode) {
		FSMC_Bank1->BTCR[1] = btr;
	}
	k_mutex_unlock(&s_lcd_bus);
	return 0;
}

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

	k_mutex_lock(&s_lcd_bus, K_FOREVER);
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
	k_mutex_unlock(&s_lcd_bus);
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
		s_colmod = 0x55;
		ili9341_init_seq(renode);
		LOG_INF("lcd: ok, ILI9341 (ID4 0x%04x) 320x240 RGB565", id4);
	} else if (rddid == ST7789_RDDID) {
		/* ST7789V reads ID4 as 0: the old "LCD_ID=0 means no panel" rule was wrong */
		s_colmod = 0x05;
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

const a2k_drv_t *lcd_status(void) { return &s_status; }

#endif /* CONFIG_AW2_LCD */
