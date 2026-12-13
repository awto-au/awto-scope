#ifndef A2K_BOARD_LEDS_H
#define A2K_BOARD_LEDS_H

#include <stdbool.h>
#include "a2k_board/drv.h"

/* Power-button LED green (PB8); Run/Pause key LED green PE5 / red PE3 (awto-2000#232). */
int              leds_init(void);
void             leds_run_set(bool running);   /* green = running, red = stopped */
void             leds_power_set(bool on);
const a2k_drv_t *leds_status(void);

#endif /* A2K_BOARD_LEDS_H */
