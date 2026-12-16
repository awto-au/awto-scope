/* Private to lcd_panel.c / lcd_xfer.c / lcd_shell.c. Public API: a2k_board/lcd.h. */
#ifndef LCD_PRIV_H
#define LCD_PRIV_H

#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_LCD)

#include <zephyr/logging/log.h>
#include <soc.h>

/* FSMC Bank1: cmd@0x60000000 (A16=0/RS=0), data@0x60020000 (A16=1/RS=1) */
#define LCD_CMD_ADDR   ((volatile uint16_t *)0x60000000U)
#define LCD_DATA_ADDR  ((volatile uint16_t *)0x60020000U)

#define LCD_W 320
#define LCD_H 240

static inline void lcd_cmd(uint8_t cmd)  { *LCD_CMD_ADDR  = cmd; }
static inline void lcd_dat(uint16_t dat) { *LCD_DATA_ADDR = dat; }

/* lcd_xfer.c: polled / DMA pixel pushes into the LCD data window. */
void lcd_push_fill(uint32_t n, uint16_t c);
void lcd_push_buf(const uint16_t *p, uint32_t n);
void lcd_blit(const uint16_t *p, uint32_t n);
#if defined(CONFIG_AW2_LCD_DMA)
void lcd_fill_dma(uint32_t n, uint16_t colour);
void lcd_blit_dma(const uint16_t *src, uint32_t n);
/* A DMA timeout or error since the last take; false if none. */
struct lcd_dma_fault { int rc; uint32_t px, limit_us, count, total; };
bool lcd_dma_fault_take(struct lcd_dma_fault *f);
#endif
#if defined(CONFIG_AW2_LCD_DEBUG)
void lcd_fill_polled(uint32_t n, uint16_t colour);
void lcd_fill_pixels(uint32_t n, uint16_t colour);
#endif

/* lcd_panel.c */
void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1);
int lcd_read_px(uint16_t x, uint16_t y, uint16_t n, uint16_t *out);

/* lcd_shell.c: bring-up tests run from lcd_hw_init */
#if defined(CONFIG_AW2_LCD_DEBUG)
void lcd_color_test(void);
void lcd_transfer_bench(void);
#endif

#endif /* CONFIG_AW2_LCD */
#endif
