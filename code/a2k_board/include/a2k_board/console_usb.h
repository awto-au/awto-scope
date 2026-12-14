#ifndef A2K_BOARD_CONSOLE_USB_H
#define A2K_BOARD_CONSOLE_USB_H

#include "a2k_board/usb_cdc_stats.h"

/* Mirror the USART1 shell onto USB CDC ACM port 1 (logs: log_console.c with the ring, else zephyr,log-uart). */
int console_usb_init(void);
const struct usb_cdc_stats *console_usb_stats(void);

#endif /* A2K_BOARD_CONSOLE_USB_H */
