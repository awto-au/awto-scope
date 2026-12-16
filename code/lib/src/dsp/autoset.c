#include "a2k/dsp/autoset.h"

#include "a2k/dsp/scale.h"

/* Smallest step whose range holds a trace of pp codes at cur: mv * pp / 150 target. */
static int fit_step(const uint16_t *mv, int n, int cur, int pp)
{
	float want = (float)mv[cur] * (float)(pp > 0 ? pp : 1) / (float)A2K_AUTOSET_TARGET_PP;

	for (int i = 0; i < n; i++) {
		if (mv[i] >= want * (1.0f - 1e-6f)) {
			return i;
		}
	}
	return n - 1;
}

int a2k_autoset_vdiv(const uint16_t *mv, int n, int cur, int min, int max)
{
	int pp = max - min;
	int excursion = max - A2K_ZERO_CODE > A2K_ZERO_CODE - min ? max - A2K_ZERO_CODE : A2K_ZERO_CODE - min;
	bool clipped = min <= 0 || max >= 255;

	if (clipped || (unsigned)excursion > A2K_AUTOSET_TALL_CODES) {
		int next = fit_step(mv, n, cur, clipped ? 2 * (int)A2K_AUTOSET_TARGET_PP : 2 * excursion);

		return next > cur ? next : (cur + 1 < n ? cur + 1 : cur);
	}
	if ((unsigned)pp < A2K_AUTOSET_SMALL_PP && cur > 0) {
		int next = fit_step(mv, n, cur, pp);

		return next < cur ? next : cur;
	}
	return cur;
}

int a2k_autoset_tb(float period_ns)
{
	return a2k_tb_ceil(period_ns / 4.0f);
}
