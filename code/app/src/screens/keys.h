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

#endif /* AW2_SCREENS_KEYS_H */
