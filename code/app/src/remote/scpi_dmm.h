#ifndef REMOTE_SCPI_DMM_H
#define REMOTE_SCPI_DMM_H

#include <scpi/scpi.h>
#include <zephyr/sys/util.h>

#ifndef SCPI_ERROR_DATA_CORRUPT
#define SCPI_ERROR_DATA_CORRUPT (-230)
#endif
#ifndef SCPI_ERROR_SETTINGS_CONFLICT
#define SCPI_ERROR_SETTINGS_CONFLICT (-221)
#endif
#ifndef SCPI_ERROR_HARDWARE_MISSING
#define SCPI_ERROR_HARDWARE_MISSING (-241)
#endif

scpi_result_t scpi_dmm_func(scpi_t *ctx);
scpi_result_t scpi_dmm_func_q(scpi_t *ctx);
scpi_result_t scpi_dmm_meas_q(scpi_t *ctx);
scpi_result_t scpi_dmm_hold(scpi_t *ctx);
scpi_result_t scpi_dmm_hold_q(scpi_t *ctx);
scpi_result_t scpi_opc_q(scpi_t *ctx);
scpi_result_t scpi_oper_cond_q(scpi_t *ctx);
#define SCPI_OPER_SETTLING BIT(1)   /* SCPI-99 STATus:OPERation bit 1 */

#endif
