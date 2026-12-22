#ifndef AW2_SCREENS_KEYS_H
#define AW2_SCREENS_KEYS_H

/* Keypad codes as printed on the panel (bench-verified key test, awto-2000#228).
 * key = phys_row * 4 + phys_col + 1; 17 is the power button's spot (not in the matrix). */
#define KEY_F1        1
#define KEY_F2        2
#define KEY_F3        3
#define KEY_F4        4
#define KEY_SCOPE     5
#define KEY_DMM       6
#define KEY_AWG       7
#define KEY_MENU      8
#define KEY_HEAD      9
#define KEY_LEFT     10
#define KEY_UP       11
#define KEY_ENTER    12
#define KEY_TRIG     13
#define KEY_DOWN     14
#define KEY_RIGHT    15
#define KEY_AUTO     16
#define KEY_CHANNEL  18
#define KEY_TIME     19
#define KEY_RUN      20

/* Virtual keys (> DIAG_KEY_SHOW, never from the panel): bench shell `ui cal <cmd>` posts these, and the cal screen's
 * own buttons run the same handlers. */
#define UI_CAL_OPEN    0xC0
#define UI_CAL_RUN     0xC1
#define UI_CAL_VERIFY  0xC2
#define UI_CAL_SHOW    0xC3
#define UI_CAL_DIFF    0xC4
#define UI_CAL_RESULT  0xC5
#define UI_CAL_ABORT   0xC6
#define UI_CAL_BACK    0xC7

/* Bench shell `ui diag <cmd>`; same handlers as the Diag screen keys. */
#define UI_DIAG_OPEN   0xC8
#define UI_DIAG_CLOSE  0xC9
#define UI_DIAG_WAVE   0xCA
#define UI_DIAG_RATE   0xCB

/* Bench shell / SCPI: same handlers as the CAN screen keys (awto-2000#391). */
#define UI_CAN_OPEN    0xCC
#define UI_CAN_CLOSE   0xCD
#define UI_CAN_PAGE    0xCE

/* Virtual keys for the bench shell `screen <scope|dmm|combined|awg|menu>`: same screen switch as the panel key, no beep. */
#define UI_SCREEN_SCOPE  0xD0
#define UI_SCREEN_DMM    0xD1
#define UI_SCREEN_COMB   0xD2
#define UI_SCREEN_AWG    0xD3
#define UI_SCREEN_MENU   0xD4

/* `screen auto|home|keytest|regs`: the pages reached only through Menu keys otherwise. */
#define UI_SCREEN_HOME    0xD5
#define UI_SCREEN_KEYTEST 0xD6
#define UI_SCREEN_REGS    0xD7
#define UI_SCREEN_AUTO    0xD8

#endif /* AW2_SCREENS_KEYS_H */
