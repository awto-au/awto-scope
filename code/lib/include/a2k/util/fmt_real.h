/* Float to text without libc float printf: the output of printf("%.<digits>g"). */
#ifndef A2K_UTIL_FMT_REAL_H
#define A2K_UTIL_FMT_REAL_H

#include <stddef.h>

/* digits 1..9 significant. NaN -> "nan", +-Inf -> "inf"/"-inf". Always NUL-terminates when n > 0.
 * Returns the length written (without the NUL), truncated to n - 1. */
size_t a2k_fmt_g(char *buf, size_t n, float v, int digits);

#endif /* A2K_UTIL_FMT_REAL_H */
