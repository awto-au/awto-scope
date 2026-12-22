#ifndef SCOPE_AUTOSET_H
#define SCOPE_AUTOSET_H

#include <stdbool.h>
#include "scope_acq.h"

/* Autoset (stock AUTO key): runs over the next few frames, up to 4 rounds per stage.
 * Per channel V/div to fit, timebase from the measured period, trigger Auto / rising / mid-level. */
void scope_autoset_start(void);
bool scope_autoset_active(void);
/* Feed every new frame while active; no-op otherwise. */
void scope_autoset_frame(const struct scope_frame *f);

#endif /* SCOPE_AUTOSET_H */
