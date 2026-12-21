/*
 * IRQs off around each flash half-word program and each page erase (MCU and MCUboot images).
 * An IRQ vector fetch during programming reads 0 on this APM32: awto-2000#378.
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>

int __real_flash_stm32_write_range(const struct device *dev, unsigned int offset,
				   const void *data, unsigned int len);
int __real_flash_stm32_block_erase_loop(const struct device *dev, unsigned int offset,
					unsigned int len);

int __wrap_flash_stm32_write_range(const struct device *dev, unsigned int offset,
				   const void *data, unsigned int len)
{
	for (unsigned int i = 0; i + 2 <= len; i += 2) {
		unsigned int key = irq_lock();
		int rc = __real_flash_stm32_write_range(dev, offset + i, (const uint8_t *)data + i, 2);

		irq_unlock(key);
		if (rc < 0) {
			return rc;
		}
	}
	return 0;
}

int __wrap_flash_stm32_block_erase_loop(const struct device *dev, unsigned int offset,
					unsigned int len)
{
	unsigned int end = offset + len;

	while (offset < end) {
		struct flash_pages_info pg;
		int rc = flash_get_page_info_by_offs(dev, offset, &pg);

		if (rc < 0) {
			return rc;
		}
		unsigned int key = irq_lock();

		rc = __real_flash_stm32_block_erase_loop(dev, pg.start_offset, pg.size);
		irq_unlock(key);
		if (rc < 0) {
			return rc;
		}
		offset = pg.start_offset + pg.size;
	}
	return 0;
}
