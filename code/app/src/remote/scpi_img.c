/* SCPI :FPGA:IMAGe: host upload of the Diag / CAN FPGA image (awto-2000#391, docs/hantek/scpi.md). */
#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE) || defined(CONFIG_AW2_FPGA_CFG_WRITE)
#include <errno.h>
#include "a2k_board/fpga_image.h"
#include "img_open.h"
#include "a2k_board/fpga_cfg_upload.h"
#include "remote/scpi_img.h"

static const scpi_choice_def_t s_kind[] = { { "DIAG", FPGA_IMG_DIAG }, { "CAN", FPGA_IMG_CAN }, { "CFG", FPGA_IMG_CFG }, SCPI_CHOICE_LIST_END };

#if !defined(CONFIG_AW2_DIAG_MODE) && !defined(CONFIG_AW2_CAN_MODE)
static int img_open_begin(uint8_t k, uint32_t l, uint32_t c) { return -ENOEXEC; }
static int img_open_put(const uint8_t *d, size_t n) { return -ENOEXEC; }
static int img_open_end(void) { return -ENOEXEC; }
#endif
#ifndef CONFIG_AW2_FPGA_CFG_WRITE
static int fpga_cfg_up_begin(uint32_t l, uint32_t c) { return -ENOEXEC; }
static int fpga_cfg_up_put(const uint8_t *d, size_t n) { return -ENOEXEC; }
static int fpga_cfg_up_end(void) { return -ENOEXEC; }
#endif

static bool s_cfg;   /* the open upload is a CFG write */

static scpi_result_t res(scpi_t *ctx, int rc)
{
	if (rc) {
		SCPI_ErrorPush(ctx, rc == -EINVAL || rc == -EFBIG || rc == -ENOSPC ? A2K_ERR_DATA_OUT_OF_RANGE :
				    rc == -EBADMSG || rc == -EMSGSIZE ? A2K_ERR_DATA_CORRUPT :
				    rc == -EPROTO || rc == -EBUSY ? A2K_ERR_SETTINGS_CONFLICT : A2K_ERR_HARDWARE_ERROR);
	}
	return rc ? SCPI_RES_ERR : SCPI_RES_OK;
}

/* :FPGA:IMAGe:BEGin DIAG|CAN,<length>,<crc32>: opens the mode and starts streaming the image into the FPGA. */
scpi_result_t scpi_img_begin(scpi_t *ctx)
{
	int32_t kind;
	uint32_t len, crc;

	if (!SCPI_ParamChoice(ctx, s_kind, &kind, TRUE) || !SCPI_ParamUInt32(ctx, &len, TRUE) ||
	    !SCPI_ParamUInt32(ctx, &crc, TRUE)) {
		return SCPI_RES_ERR;
	}
	s_cfg = kind == FPGA_IMG_CFG;
	return res(ctx, s_cfg ? fpga_cfg_up_begin(len, crc) : img_open_begin(kind, len, crc));
}

/* :FPGA:IMAGe:DATA #<block>: streams, at most the SCPI input line (about 1 KB) per call. */
scpi_result_t scpi_img_data(scpi_t *ctx)
{
	const char *blk;
	size_t len;

	if (!SCPI_ParamArbitraryBlock(ctx, &blk, &len, TRUE)) {
		return SCPI_RES_ERR;
	}
	return res(ctx, s_cfg ? fpga_cfg_up_put((const uint8_t *)blk, len) : img_open_put((const uint8_t *)blk, len));
}

/* :FPGA:IMAGe:END: length and CRC32 must match BEGin and the FPGA must report DONE, else an error and the scope image is back. */
scpi_result_t scpi_img_end(scpi_t *ctx)
{
	return res(ctx, s_cfg ? fpga_cfg_up_end() : img_open_end());
}

/* :FPGA:IMAGe? -> the streamed image of the open mode: "DIAG"|"CAN"|"NONE",<length>,<crc32> */
scpi_result_t scpi_img_q(scpi_t *ctx)
{
	uint32_t len = 0, crc = 0;

	for (unsigned int k = FPGA_IMG_DIAG; k <= FPGA_IMG_CAN; k++) {
		if (fpga_img_info(k, &len, &crc)) {
			SCPI_ResultMnemonic(ctx, k == FPGA_IMG_CAN ? "CAN" : "DIAG");
			SCPI_ResultUInt32(ctx, len);
			SCPI_ResultUInt32(ctx, crc);
			return SCPI_RES_OK;
		}
	}
	SCPI_ResultMnemonic(ctx, "NONE");
	SCPI_ResultUInt32(ctx, 0);
	SCPI_ResultUInt32(ctx, 0);
	return SCPI_RES_OK;
}
#endif
