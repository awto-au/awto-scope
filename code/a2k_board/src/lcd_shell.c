/* LCD bring-up shell (`lcd test|madctl|timing|bench`) and LCD_DEBUG boot tests. */
#include "lcd_priv.h"

#if defined(CONFIG_AW2_LCD)

#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include "a2k/zephyr/lvgl_task.h"

LOG_MODULE_DECLARE(a2k_lcd);

#if defined(CONFIG_AW2_LCD_DEBUG)
static void lcd_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t colour)
{
	lcd_set_window(x, y, x + w - 1, y + h - 1);
	lcd_fill_pixels((uint32_t)w * h, colour);
}

void lcd_color_test(void)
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

void lcd_transfer_bench(void)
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

/* The thread exits on its next pass once scheduled; join with a short limit, expiry: abort */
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
	/* free % = busy rate / idle rate; idle rate = idle / idle time */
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

/* `lcd dump [x y w h]`: GRAM readback as "LCDD <y> <x> <RGB565 hex>" lines, then
 * "LCDD END <crc32>" over the pixels (LE). Host side: code/scripts/lcd_dump.py writes the BMP. */
#define DUMP_PX 32
static int cmd_lcd_dump(const struct shell *sh, size_t argc, char **argv)
{
	unsigned long a[4] = { 0, 0, LCD_W, LCD_H };

	for (size_t i = 1; i < argc; i++) {
		a[i - 1] = strtoul(argv[i], NULL, 10);
	}
	if ((argc != 1 && argc != 5) || a[2] == 0 || a[3] == 0 || a[0] + a[2] > LCD_W || a[1] + a[3] > LCD_H) {
		shell_error(sh, "usage: lcd dump [x y w h dec], inside %ux%u", LCD_W, LCD_H);
		return -EINVAL;
	}
	uint16_t px[DUMP_PX];
	char hex[DUMP_PX * 4 + 1];
	uint32_t crc = 0;
	int rc = a2k_lvgl_pause(true);   /* a render mid-dump would tear the image */

	shell_print(sh, "LCDD BEGIN %lu %lu %lu %lu", a[0], a[1], a[2], a[3]);
	for (unsigned long y = a[1]; rc == 0 && y < a[1] + a[3]; y++) {
		for (unsigned long x = a[0]; x < a[0] + a[2]; x += DUMP_PX) {
			uint16_t n = MIN(DUMP_PX, a[0] + a[2] - x);

			rc = lcd_read_px((uint16_t)x, (uint16_t)y, n, px);
			if (rc) {
				break;
			}
			crc = crc32_ieee_update(crc, (const uint8_t *)px, n * 2U);
			for (uint16_t i = 0; i < n; i++) {
				snprintk(&hex[i * 4], 5, "%04x", px[i]);
			}
			shell_print(sh, "LCDD %lu %lu %s", y, x, hex);
		}
	}
	a2k_lvgl_pause(false);
	if (rc) {
		shell_error(sh, "LCDD FAIL %d", rc);
		return rc;
	}
	shell_print(sh, "LCDD END %08x", crc);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_lcd,
	SHELL_CMD(test, NULL, "draw corner test pattern", cmd_lcd_test),
	SHELL_CMD_ARG(dump, NULL, "dump [x y w h dec]: GRAM as LCDD hex lines (code/scripts/lcd_dump.py)",
		      cmd_lcd_dump, 1, 4),
	SHELL_CMD(madctl, NULL, "set MADCTL <hex>", cmd_lcd_madctl),
	SHELL_CMD(timing, NULL, "FSMC write timing [<addset> <datast>]", cmd_lcd_timing),
	SHELL_CMD(bench, NULL, "time 8 full-screen writes [poll|pblit|dma|blit]; load <mode> [n]: CPU free", cmd_lcd_bench),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(lcd, &sub_lcd, "LCD bring-up", cmd_lcd_test);
#endif /* CONFIG_AW2_LCD */
