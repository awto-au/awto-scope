#ifndef SCOPE_VIEW_H
#define SCOPE_VIEW_H

/* Scope display state that is not acquisition: measurement slots, cursors, Enter-key action.
 * Touched by the UI thread only. */
#include <stdbool.h>
#include <stdint.h>

#define SCOPE_MEAS_SLOTS 4

struct scope_meas_slot {
	uint8_t item;   /* enum a2k_meas_item */
	uint8_t src;    /* 0 CH1, 1 CH2 */
};

enum scope_cur_mode { SCOPE_CUR_OFF, SCOPE_CUR_VOLT, SCOPE_CUR_TIME, SCOPE_CUR_MODES };
enum scope_mfn { SCOPE_MFN_MENU, SCOPE_MFN_SAVE_WAVE, SCOPE_MFN_CURSORS, SCOPE_MFN_FORCE, SCOPE_MFN_TRIG50,
		 SCOPE_MFN_COUNT };

struct scope_view {
	struct scope_meas_slot meas[SCOPE_MEAS_SLOTS];
	uint8_t cur_mode;     /* enum scope_cur_mode */
	uint8_t cur_src;
	uint8_t cur_sel;      /* 0 = A, 1 = B */
	uint8_t cur_pos[2][2];/* [volt, time][A, B]: 0..255 across the graticule (volt: top..bottom) */
	uint8_t mfn;          /* enum scope_mfn: what Enter does when no menu is open */
};

struct scope_cfg;
/* Cursor position (0..255 across the graticule) <-> volts or seconds for channel ch. */
float scope_view_cur_value(const struct scope_cfg *c, bool time, unsigned int ch, uint8_t pos);
/* Nearest position, or -1 if the value is off the graticule. */
int scope_view_cur_pos(const struct scope_cfg *c, bool time, unsigned int ch, float value);

struct scope_view *scope_view(void);
void scope_view_defaults(void);
const char *scope_mfn_name(unsigned int mfn);

#endif /* SCOPE_VIEW_H */
