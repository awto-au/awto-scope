#ifndef A2K_UNIT_ID_H
#define A2K_UNIT_ID_H

#include <stdbool.h>
#include <stdint.h>

#define UNIT_SERIAL_LEN 32   /* UFM_ID_SERIAL record, text without NUL, at most 31 chars */
#define UNIT_UID_LEN    12   /* APM32F103 96-bit UID (STM32F1 layout) */
#define UNIT_ID_STR_LEN 33

/* Read once at boot (UID, UFM serial, AWG flag). Never writes. */
void unit_id_init(void);

bool unit_id_serial_valid(void);
/* Store the Hantek serial as UFM record (appends; arms writes for the call). -EINVAL if malformed. */
int unit_id_serial_set(const char *sn);
/* Hantek serial if valid, else UID hex. Stable pointer, set by unit_id_init(). */
const char *unit_id_serial(void);
/* USB iSerial text: UNIT_SERIAL_LEN chars, space padded, valid before unit_id_init(). */
extern char unit_id_usb_sn[UNIT_SERIAL_LEN + 1];
/* Raw Hantek serial or "" when none/invalid. */
const char *unit_id_hantek_serial(void);
const uint8_t *unit_id_uid(void);
/* 1 = AWG fitted, 0 = absent, -1 = not determined: FPGA STATUS bit 6 (DAC_PD pad readback, as stock) read once at
 * boot with the AWG stopped; images before version 10 have no such bit and stay -1. */
int unit_id_awg_present(void);
/* "2D82AUTO" / "2C82AUTO" from the AWG flag, "2?82AUTO" while it is not determined. */
const char *unit_id_model(void);

#endif
