#ifndef A2K_DSP_AUTOSET_H
#define A2K_DSP_AUTOSET_H

#include <stdbool.h>
#include <stdint.h>

/* Autoset decisions, pure so they can be host-tested. Frames are gain-corrected ADC codes. */

/* Peak excursion from the centre (codes) above which a trace counts as too tall for its range. */
#define A2K_AUTOSET_TALL_CODES 94u
/* Peak-to-peak (codes) autoset aims for: 6 of 8 divisions. */
#define A2K_AUTOSET_TARGET_PP  150u
/* Peak-to-peak (codes) below which the range is made more sensitive: 2 divisions. */
#define A2K_AUTOSET_SMALL_PP   50u

/* Next V/div step for a trace with the given min / max codes at step cur of mv[n] (ascending).
 * Returns cur if the trace already fits. Clipped (0 / 255) or tall traces step up at least one. */
int a2k_autoset_vdiv(const uint16_t *mv, int n, int cur, int min, int max);

/* Timebase step that puts about four periods of a signal across the screen; -1 if the
 * period (ns) is out of range of the table. */
int a2k_autoset_tb(double period_ns);

#endif /* A2K_DSP_AUTOSET_H */
