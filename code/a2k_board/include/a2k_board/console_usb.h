#ifndef A2K_BOARD_CONSOLE_USB_H
#define A2K_BOARD_CONSOLE_USB_H

/* Mirror the USART1 shell onto USB CDC ACM port 1 (logs: zephyr,log-uart in the DTS). */
int console_usb_init(void);

#endif /* A2K_BOARD_CONSOLE_USB_H */
