#ifndef A2K_BOARD_USBD_DEV_H
#define A2K_BOARD_USBD_DEV_H

#include <stdbool.h>

/* USB personality, chosen at boot from the saved setting (shell: usbmode):
 * default = 2FE3:0100, SCPI CDC if00 + console CDC;
 * hantek  = 0483:2D42, vendor bulk if00 (stock PC protocol) + SCPI CDC if01 (CONFIG_AW2_USB_HANTEK). */
bool a2k_usbd_hantek_mode(void);

/* Registers descriptors and the classes of the chosen personality, then enables the device. Idempotent: 0 or -errno. */
int a2k_usbd_enable(void);

#endif /* A2K_BOARD_USBD_DEV_H */
