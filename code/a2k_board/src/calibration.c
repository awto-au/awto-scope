#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_CALIBRATION)

#include <zephyr/fs/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/logging/log.h>
#include "a2k_board/drv.h"
#include "a2k_board/calibration.h"
#ifdef CONFIG_AW2_UFM
#include <zephyr/sys/crc.h>
#include <string.h>
#include "a2k_board/ufm.h"
#endif

LOG_MODULE_REGISTER(a2k_calibration, LOG_LEVEL_INF);

#define NVS_PARTITION_LABEL "nvs"

static struct nvs_fs   s_nvs;
static a2k_drv_t       s_status = { .name = "calibration" };

#ifdef CONFIG_AW2_UFM
/* Stock UFM image copy: 6 x 128 B entries + a crc32 entry written last. Not valid until that lands. */
#define BK_KEY0   0x20
#define BK_CHUNK  128
#define BK_N      (UFM_STOCK_BYTES / BK_CHUNK)
#define BK_CRC    (BK_KEY0 + BK_N)
BUILD_ASSERT(UFM_STOCK_BYTES % BK_CHUNK == 0);

/* Read-back compare (img != NULL) or copy (copy != NULL); returns crc32 of the stored chunks. */
static int bk_read(const uint8_t *cmp, uint8_t *copy, uint32_t *crc)
{
	uint8_t c[BK_CHUNK];

	*crc = 0;
	for (int i = 0; i < BK_N; i++) {
		if (nvs_read(&s_nvs, BK_KEY0 + i, c, BK_CHUNK) != BK_CHUNK) {
			return -ENOENT;
		}
		if (cmp && memcmp(c, cmp + i * BK_CHUNK, BK_CHUNK)) {
			return -EIO;
		}
		if (copy) {
			memcpy(copy + i * BK_CHUNK, c, BK_CHUNK);
		}
		*crc = crc32_ieee_update(*crc, c, BK_CHUNK);
	}
	return 0;
}

static int bk_load(uint8_t *img)
{
	uint32_t crc, want;
	int rc = s_status.ok ? bk_read(NULL, img, &crc) : -ENODEV;

	if (!rc && nvs_read(&s_nvs, BK_CRC, &want, 4) != 4) {
		rc = -ENOENT;
	}
	return rc ? rc : (crc == want ? 0 : -ENOENT);
}

static bool bk_valid(void)
{
	uint32_t crc, want;

	return s_status.ok && !bk_read(NULL, NULL, &crc) &&
	       nvs_read(&s_nvs, BK_CRC, &want, 4) == 4 && crc == want;
}

static int bk_save(const uint8_t *img)
{
	uint32_t crc, rd;
	int rc = s_status.ok ? 0 : -ENODEV;

	for (int i = 0; !rc && i < BK_N; i++) {
		int w = nvs_write(&s_nvs, BK_KEY0 + i, img + i * BK_CHUNK, BK_CHUNK);

		rc = w < 0 ? w : 0;
	}
	if (!rc) {
		rc = bk_read(img, NULL, &rd);
	}
	if (!rc) {
		crc = crc32_ieee(img, UFM_STOCK_BYTES);
		rc = nvs_write(&s_nvs, BK_CRC, &crc, 4);
		rc = rc < 0 ? rc : 0;
	}
	return rc;
}

static const struct ufm_backup_ops s_stock_bk = { bk_save, bk_load, bk_valid };
#endif

int calibration_init(void)
{
	s_status.enabled = true;

	const struct flash_area *fa;
	int rc = flash_area_open(FIXED_PARTITION_ID(nvs_partition), &fa);
	if (rc) {
		LOG_ERR("calibration: flash_area_open failed: %d", rc);
		s_status.err = rc;
		return rc;
	}

	s_nvs.flash_device = flash_area_get_device(fa);
	s_nvs.offset       = FIXED_PARTITION_OFFSET(nvs_partition);
	s_nvs.sector_size  = 2048;   /* STM32F103 flash page = 2 KB */
	s_nvs.sector_count = FIXED_PARTITION_SIZE(nvs_partition) / 2048;
	flash_area_close(fa);

	rc = nvs_mount(&s_nvs);
	if (rc) {
		LOG_ERR("calibration: nvs_mount failed: %d", rc);
		s_status.err = rc;
		return rc;
	}

	s_status.ok = true;
#ifdef CONFIG_AW2_UFM
	ufm_set_backup(&s_stock_bk);
#endif
	LOG_INF("calibration: NVS mounted, sector_size=%u sector_count=%u",
		s_nvs.sector_size, s_nvs.sector_count);
	return 0;
}

int calibration_kv_get(uint16_t id, void *buf, size_t len)
{
	if (!s_status.ok) {
		return -ENODEV;
	}
	return nvs_read(&s_nvs, id, buf, len) == (ssize_t)len ? 0 : -ENOENT;
}

int calibration_kv_set(uint16_t id, const void *buf, size_t len)
{
	if (!s_status.ok) {
		return -ENODEV;
	}
	return nvs_write(&s_nvs, id, buf, len) < 0 ? -EIO : 0;
}

const a2k_drv_t *calibration_status(void) { return &s_status; }

#endif /* CONFIG_AW2_CALIBRATION */
