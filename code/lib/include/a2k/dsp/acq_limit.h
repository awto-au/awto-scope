/* Wait limits for a capture: wire time of an SPI transaction, and the bound on a fresh frame. */
#ifndef A2K_DSP_ACQ_LIMIT_H
#define A2K_DSP_ACQ_LIMIT_H

#include <stdint.h>

/* Whole milliseconds (rounded up, min 1) to clock `bytes` at `hz`. */
uint32_t a2k_spi_ms(uint32_t bytes, uint32_t hz);

/* Bound for "a capture begun after now": the in-flight one then a new one, each taking
 * `worst_ms`, x1.25 per the timeout rule. */
uint32_t a2k_acq_limit_ms(uint32_t worst_ms);

#endif
