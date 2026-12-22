#ifndef A2K_BOARD_POWER_H
#define A2K_BOARD_POWER_H

#include <stdbool.h>
#include <stdint.h>

#define POWER_LEVELS 5   /* battery gauge bars */

enum power_why { POWER_WHY_NONE, POWER_WHY_LOW, POWER_WHY_IDLE, POWER_WHY_BUTTON };

struct power_state {
	uint8_t level;        /* 0..POWER_LEVELS bars */
	bool    valid;        /* a battery is connected and its level has been measured */
	bool    absent;       /* VBUS present and the charger status flaps: no battery (awto-2000#376) */
	bool    usb;          /* VBUS present: dim and auto-off are off */
	bool    charging;     /* VBUS and charger active */
	int32_t bat_mv;
	uint8_t off_in_s;     /* >0: shutdown countdown, seconds left */
	enum power_why why;
};

/* From the supervisor loop (period bound: code-facts-board.md): battery, idle dim, auto-off, power button, shutdown countdown. */
void power_poll(void);
/* Any key or user action: restarts the idle timers, wakes the backlight, cancels an idle shutdown. */
void power_activity(void);
/* Starts the 5 s countdown, then standby. Idle shutdown is cancelled by a key; low battery is not. */
void power_shutdown_begin(enum power_why why);
const struct power_state *power_state(void);
/* Called at the end of every power_poll(), on the supervisor thread (UI overlay refresh). */
void power_set_hook(void (*fn)(void));
/* Standby, wake on the power button (PA0). Does not return on hardware. */
void power_off(void);

#endif /* A2K_BOARD_POWER_H */
