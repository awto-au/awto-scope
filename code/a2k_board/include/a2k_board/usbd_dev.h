#ifndef A2K_BOARD_USBD_DEV_H
#define A2K_BOARD_USBD_DEV_H

/* Registers descriptors and both CDC ACM classes, then enables the device. Idempotent: 0 or -errno. */
int a2k_usbd_enable(void);

#endif /* A2K_BOARD_USBD_DEV_H */
