#ifndef SCREEN_CAN_H
#define SCREEN_CAN_H

#include "a2k/ui/screen_mgr.h"

/* Push the CAN screen: loads the CAN image (Menu > CAN). No-op when already open. */
void screen_can_open(void);

extern const a2k_screen_ops_t screen_can_ops;

#endif
