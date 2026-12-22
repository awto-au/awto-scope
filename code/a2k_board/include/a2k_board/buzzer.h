#ifndef A2K_BOARD_BUZZER_H
#define A2K_BOARD_BUZZER_H

#include <stdint.h>

enum buzzer_tone { BZ_PROMPT, BZ_YES, BZ_NO, BZ_DONE, BZ_ERROR, BZ_KEY };

#if defined(CONFIG_AW2_BUZZER)
/* Non-blocking (work queue). stock tone on TIM8_CH2 / PC7 = stock frequency. */
void buzzer_play(enum buzzer_tone t);
/* count beeps of on_ms, separated by on_ms of silence. */
void buzzer_beep(uint16_t on_ms, uint8_t count);
#else
static inline void buzzer_play(enum buzzer_tone t) { (void)t; }
static inline void buzzer_beep(uint16_t on_ms, uint8_t count) { (void)on_ms; (void)count; }
#endif

#endif /* A2K_BOARD_BUZZER_H */
