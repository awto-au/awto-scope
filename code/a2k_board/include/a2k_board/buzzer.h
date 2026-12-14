#ifndef A2K_BOARD_BUZZER_H
#define A2K_BOARD_BUZZER_H

#include <stdint.h>

#if defined(CONFIG_AW2_BUZZER)
/* Non-blocking: count beeps of on_ms, separated by on_ms of silence. 3030 Hz on TIM8_CH2 / PC7. */
void buzzer_beep(uint16_t on_ms, uint8_t count);
#else
static inline void buzzer_beep(uint16_t on_ms, uint8_t count) { (void)on_ms; (void)count; }
#endif

#endif /* A2K_BOARD_BUZZER_H */
