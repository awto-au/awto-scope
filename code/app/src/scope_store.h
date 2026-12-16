#ifndef SCOPE_STORE_H
#define SCOPE_STORE_H

/* Save / recall for the scope: setups (Custom1 / Custom2) and stored waveforms. One module so the
 * backing store can change: setups go to the UFM log when built in, waveforms stay in RAM (a
 * record is 34 UFM pages, the log holds ~450 in total). */
#include <stdbool.h>
#include "scope_cfg.h"
#include "scope_acq.h"

#define SCOPE_STORE_SETUPS 2
#define SCOPE_STORE_WAVES  1   /* RAM is the limit, not the UI */

/* -ENOENT if the slot was never saved; setups: -EPERM until persist is armed. */
int scope_store_save_setup(unsigned int n, const struct scope_setup *s);
int scope_store_load_setup(unsigned int n, struct scope_setup *s);
int scope_store_save_wave(unsigned int slot, const struct scope_frame *f);
int scope_store_load_wave(unsigned int slot, struct scope_frame *f);
bool scope_store_wave_used(unsigned int slot);

#endif /* SCOPE_STORE_H */
