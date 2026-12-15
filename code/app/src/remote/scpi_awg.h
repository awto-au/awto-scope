#ifndef REMOTE_SCPI_AWG_H
#define REMOTE_SCPI_AWG_H

#include <scpi/scpi.h>

#ifndef SCPI_ERROR_DATA_OUT_OF_RANGE
#define SCPI_ERROR_DATA_OUT_OF_RANGE (-222)
#endif
#ifndef SCPI_ERROR_HARDWARE_ERROR
#define SCPI_ERROR_HARDWARE_ERROR (-240)
#endif

scpi_result_t scpi_awg_volt(scpi_t *ctx);
scpi_result_t scpi_awg_volt_q(scpi_t *ctx);
scpi_result_t scpi_awg_offs(scpi_t *ctx);
scpi_result_t scpi_awg_offs_q(scpi_t *ctx);
scpi_result_t scpi_awg_output(scpi_t *ctx);
scpi_result_t scpi_awg_output_q(scpi_t *ctx);

#endif
