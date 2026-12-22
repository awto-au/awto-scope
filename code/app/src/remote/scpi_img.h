#ifndef REMOTE_SCPI_IMG_H
#define REMOTE_SCPI_IMG_H

#include <scpi/scpi.h>

/* Host upload of the Diag / CAN FPGA image (awto-2000#391, a2k_board/fpga_image.h). */
scpi_result_t scpi_img_begin(scpi_t *ctx);
scpi_result_t scpi_img_data(scpi_t *ctx);
scpi_result_t scpi_img_end(scpi_t *ctx);
scpi_result_t scpi_img_q(scpi_t *ctx);

#if defined(CONFIG_AW2_DIAG_MODE) || defined(CONFIG_AW2_CAN_MODE) || defined(CONFIG_AW2_FPGA_CFG_WRITE)
#define SCPI_IMG_COMMANDS \
	{ .pattern = "FPGA:IMAGe:BEGin", .callback = scpi_img_begin }, \
	{ .pattern = "FPGA:IMAGe:DATA", .callback = scpi_img_data }, \
	{ .pattern = "FPGA:IMAGe:END", .callback = scpi_img_end }, \
	{ .pattern = "FPGA:IMAGe?", .callback = scpi_img_q },
#else
#define SCPI_IMG_COMMANDS
#endif

#endif
