#ifndef A2K_FPU_PRIV_H
#define A2K_FPU_PRIV_H

#include <stddef.h>
#include <stdint.h>

struct shell;

const char *fpu_rc_str(int rc);
/* Distance in ulps between two float bit patterns. */
uint32_t fpu_ulp_diff(uint32_t a, uint32_t b);
int fpu_cmd_bench(const struct shell *sh, size_t argc, char **argv);

#endif
