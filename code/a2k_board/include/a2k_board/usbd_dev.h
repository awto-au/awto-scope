#ifndef A2K_BOARD_USBD_DEV_H
#define A2K_BOARD_USBD_DEV_H

#include <stdbool.h>

/* USB mode, chosen at boot from the saved setting (Menu > USB mode, shell: usbmode):
 * scpi    = 2FE3:0100, SCPI CDC if00 + console CDC if02 (default);
 * hantek  = 0483:2D42, vendor bulk if00 (stock PC protocol) + SCPI CDC if01 (CONFIG_AW2_USB_HANTEK). */
bool a2k_usbd_hantek_mode(void);
/* 1 = the running device is the Hantek one (what the boot-time setting selected), else 0. */
static inline int a2k_usbd_mode(void) { return a2k_usbd_hantek_mode() ? 1 : 0; }

/* Registers descriptors and the classes of the chosen personality, then enables the device. Idempotent: 0 or -errno. */
int a2k_usbd_enable(void);

#endif /* A2K_BOARD_USBD_DEV_H */
