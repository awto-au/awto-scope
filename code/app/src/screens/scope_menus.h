#ifndef SCOPE_MENUS_H
#define SCOPE_MENUS_H

/* Softkey menus of the scope screen: CHANNEL, TIME, TRIG keys and Enter (scope menu). F1..F4 act on
 * the four cells; arrows act on the open page. Cells replace the measurement bar while open. */
#include <lvgl.h>
#include <stdbool.h>
#include <stdint.h>
#include "scope_acq.h"

void scope_menus_create(lv_obj_t *parent, int y, int h);
void scope_menus_destroy(void);
/* The screen's current frame, for Save. */
void scope_menus_set_frame(const struct scope_frame *f);
bool scope_menus_visible(void);
/* True if the key was used. */
bool scope_menus_key(uint8_t key);
/* Call every render: refreshes cell text, hides an idle menu. */
void scope_menus_tick(void);
/* A stored waveform was recalled: copies it to dst once. */
bool scope_menus_take_recall(struct scope_frame *dst);

#endif /* SCOPE_MENUS_H */
