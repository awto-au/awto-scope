#include "fw_version.h"

#include <stdint.h>
#include <string.h>
#include <zephyr/devicetree.h>
#include <scpi/scpi.h>
#include "remote/scpi_misc.h"
#include <zephyr/shell/shell.h>
#include "aw2_version.h"

const char fw_ver_git[] = AW2_GIT;
const char fw_ver_idn[] = "aw2-" AW2_GIT;
const char fw_ver_date[] = AW2_BUILD_DATE;
const char fw_ver_str[] = "aw2 " AW2_GIT " " AW2_BUILD_DATE;

#define IMG_MAGIC      0x96f3b83dU
#define TLV_MAGIC      0x6907U
#define TLV_MAGIC_PROT 0x6908U
#define TLV_SHA256     0x10U
#define HASH_SHOWN     8

static uint32_t rd32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

static uint16_t rd16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, 2);
	return v;
}

/* MCUboot layout: header (hdr_size) + image (img_size) + TLV areas, protected first. */
void fw_image_id(char *buf, size_t n)
{
	const uint8_t *img = (const uint8_t *)DT_FIXED_PARTITION_ADDR(DT_NODELABEL(slot0_partition));
	const uint8_t *tlv = img + rd16(img + 8) + rd32(img + 12);

	if (n == 0) {
		return;
	}
	strncpy(buf, "none", n);
	buf[n - 1] = '\0';
	if (rd32(img) != IMG_MAGIC) {
		return;
	}
	for (int area = 0; area < 2; area++) {
		uint16_t magic = rd16(tlv);
		uint16_t tot = rd16(tlv + 2);

		if (magic != TLV_MAGIC && magic != TLV_MAGIC_PROT) {
			return;
		}
		for (uint16_t off = 4; off + 4 <= tot;) {
			uint16_t len = rd16(tlv + off + 2);

			if (tlv[off] == TLV_SHA256 && len >= HASH_SHOWN && n > 2 * HASH_SHOWN) {
				static const char hex[] = "0123456789abcdef";

				for (int i = 0; i < HASH_SHOWN; i++) {
					buf[2 * i] = hex[tlv[off + 4 + i] >> 4];
					buf[2 * i + 1] = hex[tlv[off + 4 + i] & 15];
				}
				buf[2 * HASH_SHOWN] = '\0';
				return;
			}
			off += 4 + len;
		}
		tlv += tot;
	}
}

/* :SYSTem:BUILD? "<git describe>","<date>","<slot0 SHA-256 prefix>": identity of the running image */
scpi_result_t scpi_sys_build_q(scpi_t *ctx)
{
	char id[20];

	fw_image_id(id, sizeof(id));
	SCPI_ResultText(ctx, fw_ver_git);
	SCPI_ResultText(ctx, fw_ver_date);
	SCPI_ResultText(ctx, id);
	return SCPI_RES_OK;
}

static int cmd_fwver(const struct shell *sh, size_t argc, char **argv)
{
	char id[2 * HASH_SHOWN + 1 + 4];

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	fw_image_id(id, sizeof(id));
	shell_print(sh, "%s built %s image %s", fw_ver_idn, fw_ver_date, id);
	return 0;
}

SHELL_CMD_ARG_REGISTER(fwver, NULL, "fwver: build id and image hash", cmd_fwver, 1, 0);
