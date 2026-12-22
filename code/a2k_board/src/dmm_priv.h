#ifndef A2K_DMM_PRIV_H
#define A2K_DMM_PRIV_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/devicetree.h>
#include "a2k_board/dmm.h"

#define DMM_NODE DT_NODELABEL(dmm)

#if DT_NODE_HAS_PROP(DMM_NODE, sr_data_gpios) && DT_NODE_HAS_PROP(DMM_NODE, pwms) && defined(CONFIG_PWM)
#define DMM_HAS_FRONT 1
#endif

#define FRAME_MS      250   /* ~4 frames/s */
#define FRAME_POLL_MS 50    /* poll step, a fraction of FRAME_MS; not a timeout */

/* Fixed settle (awto-2000#313): frame 2 after a sequence is a whole conversion with the new inputs.
 * Cap: 1 frame. Limit: slowest frame 2 x1.25. */
#define SETTLE_FLUSH_FRAMES 2
#define FLUSH_WORST_MS      1403   /* Diode, awto-2000#313 */
#define SETTLE_MAX_MS       (FLUSH_WORST_MS * 5 / 4)
#define OHM_ATTEMPTS 2

/* dmm.c */
uint32_t dmm_frame_count(void);
int64_t dmm_stale_limit_ms(void);
bool dmm_frame_is_current_func(const struct dmm_reading *r);

#ifdef DMM_HAS_FRONT
/* dmm_seq.c: register driver and the stock function sequences. */
int dmm_front_init(void);
void dmm_run_func(enum dmm_func f);
bool dmm_seq_supported(enum dmm_func f);
/* dmm_front.c: switch worker, guard, mode self-check. */
void dmm_front_start(void);
#endif

#endif
