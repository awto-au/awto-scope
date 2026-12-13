#pragma once

/* Hand the CPU to the stock Hantek bootloader's USB DFU mode (0483:df11) without the
 * F1-at-power-on key. Returns only on failure (-ENOTSUP: bootloader is not the known
 * image; -ETIMEDOUT: HSI did not start); on success it never returns. */
int a2k_stock_dfu_enter(void);
