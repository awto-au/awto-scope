#ifndef A2K_BOARD_PROBE_COMP_H
#define A2K_BOARD_PROBE_COMP_H

#include <errno.h>
#include <stdbool.h>
#include "a2k_board/drv.h"

/* Stock has no probe-comp pin: its probe-comp signal is the AWG at factory defaults
 * (rectangle 1 kHz, 2.0 V peak, 50 %, 0 V offset) on the Gen-Out BNC (awto-2000#385).
 * start = load those AWG settings and switch the output on; stop = AWG output off. */
#if defined(CONFIG_AW2_PROBE_COMP)
int              probe_comp_init(void);
const a2k_drv_t *probe_comp_status(void);
int              probe_comp_start(void);
int              probe_comp_stop(void);
/* True only while the AWG is on and set to the probe-comp signal. */
bool             probe_comp_active(void);
#else
static inline int  probe_comp_init(void) { return 0; }
static inline int  probe_comp_start(void) { return -ENOTSUP; }
static inline int  probe_comp_stop(void) { return -ENOTSUP; }
static inline bool probe_comp_active(void) { return false; }
#endif

#endif /* A2K_BOARD_PROBE_COMP_H */
