#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "scope_arena.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(arena, LOG_LEVEL_INF);

/* Join of a finished owner (only its last LOG_INF left): 1.25 x worst, bench/results/waits_bench/20261223-022015.json.
 * Expiry: warning with limit and elapsed time, the take fails busy and the next take joins again. */
#define JOIN_US 239

static K_THREAD_STACK_DEFINE(s_arena, ARENA_SIZE);
static K_MUTEX_DEFINE(s_mtx);
static bool s_held;
static struct k_thread *s_owner;
static struct k_thread *s_last;   /* last thread owner: its stack stays readable until a data user takes the block */

/* Worst waits seen, for the bench (`arena stat`): join of an owner that had finished / arena_end waits. */
static struct { uint32_t join_n, join_max_us, join_exp, end_n, end_max_us, end_exp; } s_st;

static uint32_t us_since(uint32_t c0)
{
	return k_cyc_to_us_floor32(k_cycle_get_32() - c0);
}

static void *block(void)
{
	return K_THREAD_STACK_BUFFER(s_arena);
}

/* No MPU: a dead thread's stack check word is re-armed so the next thread stack in the block starts clean. */
static void release_locked(void)
{
#ifdef CONFIG_STACK_SENTINEL
	*(uint32_t *)block() = STACK_SENTINEL;
#endif
	s_owner = NULL;
	s_held = false;
}

void *arena_take(struct k_thread *owner)
{
	void *p = NULL;

	k_mutex_lock(&s_mtx, K_FOREVER);
	if (s_held && s_owner) {
		const uint32_t c0 = k_cycle_get_32();
		const int rc = k_thread_join(s_owner, K_USEC(JOIN_US));
		const uint32_t us = us_since(c0);

		if (rc == 0) {
			s_st.join_n++;
			s_st.join_max_us = MAX(s_st.join_max_us, us);
			release_locked();
		} else {
			s_st.join_exp++;
			LOG_WRN("arena: join of the owner expired: limit %d us, elapsed %u us", JOIN_US, us);
		}
	}
	if (!s_held) {
		s_held = true;
		s_owner = owner;
		s_last = owner;
		p = block();
	}
	k_mutex_unlock(&s_mtx);
	return p;
}

struct k_thread *arena_last_owner(void)
{
	return s_last;
}

void arena_give(void)
{
	k_mutex_lock(&s_mtx, K_FOREVER);
	release_locked();
	k_mutex_unlock(&s_mtx);
}

bool arena_end(k_timeout_t wait)
{
	bool done = true;

	const uint32_t c0 = k_cycle_get_32();

	k_mutex_lock(&s_mtx, K_FOREVER);
	if (s_owner && k_thread_join(s_owner, wait) != 0) {
		s_st.end_exp++;
		LOG_WRN("arena: end wait expired: limit %lld us, elapsed %u us", k_ticks_to_us_floor64(wait.ticks),
			us_since(c0));
		done = false;
	} else {
		s_st.end_n++;
		s_st.end_max_us = MAX(s_st.end_max_us, us_since(c0));
		release_locked();
	}
	k_mutex_unlock(&s_mtx);
	return done;
}

#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>

static struct k_thread s_probe;

static void probe_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	LOG_INF("arena probe: owner exits");   /* the last work of a real owner */
}

/* `arena probe [n]`: n owners created on the block and joined at once by the next take (bench). */
static int cmd_arena(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "probe")) {
		const unsigned int n = argc > 2 ? CLAMP(strtoul(argv[2], NULL, 0), 1, 100) : 1;

		for (unsigned int i = 0; i < n; i++) {
			void *stack = arena_take(&s_probe);

			if (!stack) {
				shell_error(sh, "arena probe: busy");
				return -EBUSY;
			}
			k_thread_create(&s_probe, (k_thread_stack_t *)stack, ARENA_SIZE, probe_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0,
					K_NO_WAIT);
		}
		(void)k_thread_join(&s_probe, K_MSEC(100));
		arena_give();
	}
	if (argc > 1 && !strcmp(argv[1], "clear")) {
		memset(&s_st, 0, sizeof(s_st));
	}
	shell_print(sh, "arena join n %u max %u us expired %u; end n %u max %u us expired %u", s_st.join_n, s_st.join_max_us,
		    s_st.join_exp, s_st.end_n, s_st.end_max_us, s_st.end_exp);
	return 0;
}
SHELL_CMD_ARG_REGISTER(arena, NULL, "arena [clear|probe n]: worst join / end waits of the shared block (bench)", cmd_arena, 1, 2);
#endif
