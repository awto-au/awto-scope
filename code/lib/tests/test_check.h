/* Shared host-test helpers: failure counter and CHECK / NEAR. */
#ifndef A2K_TEST_CHECK_H
#define A2K_TEST_CHECK_H

#include <math.h>
#include <stdio.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)
#define NEAR(a, b, tol) (fabsf((float)(a) - (float)(b)) <= (tol))

#endif
