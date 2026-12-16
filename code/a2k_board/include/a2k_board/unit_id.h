#ifndef A2K_UNIT_ID_H
#define A2K_UNIT_ID_H

#include <stdbool.h>
#include <stdint.h>

#define UNIT_SERIAL_LEN 32   /* UFM offset 0x2B0, NUL-terminated within 32 B */
#define UNIT_UID_LEN    12   /* APM32F103 96-bit UID (STM32F1 layout) */
#define UNIT_ID_STR_LEN 33

/* Read once at boot (UID, UFM serial, AWG flag). Never blocks past the SSPI bounds, never writes. */
void unit_id_init(void);

bool unit_id_serial_valid(void);
/* Hantek serial if valid, else UID hex. Stable pointer, set by unit_id_init(). */
const char *unit_id_serial(void);
/* USB iSerial text: UNIT_SERIAL_LEN chars, space padded, valid before unit_id_init(). */
extern char unit_id_usb_sn[UNIT_SERIAL_LEN + 1];
/* Raw Hantek serial or "" when none/invalid. */
const char *unit_id_hantek_serial(void);
const uint8_t *unit_id_uid(void);
/* 1 = AWG fitted, 0 = absent, -1 = not determined (stock design not reachable). */
int unit_id_awg_present(void);
/* "2D82AUTO" / "2C82AUTO"; 2D when AWG not determined. */
const char *unit_id_model(void);

#endif
