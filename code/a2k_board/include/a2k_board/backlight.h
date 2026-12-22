#ifndef A2K_BOARD_BACKLIGHT_H
#define A2K_BOARD_BACKLIGHT_H

#include <stdbool.h>
#include <stdint.h>
#include "a2k_board/drv.h"

#define BACKLIGHT_LEVEL_MAX 10
#define BACKLIGHT_DIM_PCT    5   /* idle dim; stock dims to 30/650 */

#if defined(CONFIG_AW2_BACKLIGHT)
int              backlight_init(void);
const a2k_drv_t *backlight_status(void);
void             backlight_set_percent(uint8_t pct);
/* User level 1..10 -> level * 10 percent (stock: level * 60 of 650 counts, top 600). Held while dimmed. */
void             backlight_set_level(uint8_t level);
uint8_t          backlight_level_pct(void);
void             backlight_dim(bool dim);
void             backlight_off(void);
#else
static inline void backlight_set_percent(uint8_t pct) { (void)pct; }
static inline void backlight_set_level(uint8_t level) { (void)level; }
static inline uint8_t backlight_level_pct(void) { return 100; }
static inline void backlight_dim(bool dim) { (void)dim; }
static inline void backlight_off(void) {}
#endif

#endif /* A2K_BOARD_BACKLIGHT_H */
