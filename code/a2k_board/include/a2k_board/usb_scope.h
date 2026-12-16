#ifndef A2K_BOARD_USB_SCOPE_H
#define A2K_BOARD_USB_SCOPE_H

#include <stddef.h>
#include <stdint.h>
#include "a2k_board/drv.h"

int               usb_scope_init(void);
const a2k_drv_t  *usb_scope_status(void);
int               usb_scope_poll(void);

/* Stock Hantek PC protocol transport (CONFIG_AW2_USB_HANTEK): vendor bulk interface, one
 * command in flight, as the stock firmware. The handler runs on the system workqueue; the OUT
 * endpoint NAKs until it returns. */
typedef void (*usb_scope_rx_fn)(const uint8_t *pkt, size_t n);
void usb_scope_set_handler(usb_scope_rx_fn fn);
/* Send len bytes as 64 B packets, blocking. -ENODEV not configured, -ETIMEDOUT host not reading. */
int usb_scope_tx(const uint8_t *buf, size_t len);

/* Zero length packet: ends a transfer that is an exact multiple of 64 B. */
int usb_scope_tx_zlp(void);

struct usb_scope_stats {
	uint32_t rx, tx_pkts, tx_timeouts, rx_dropped;
};
const struct usb_scope_stats *usb_scope_stats(void);

#endif /* A2K_BOARD_USB_SCOPE_H */
