#include "scope_arena.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(arena, LOG_LEVEL_INF);

/* A finished owner has only its last LOG_INF left to run. Expiry: the take fails busy and the next take joins again. */
#define JOIN_MS 5

static K_THREAD_STACK_DEFINE(s_arena, ARENA_SIZE);
static K_MUTEX_DEFINE(s_mtx);
static bool s_held;
static struct k_thread *s_owner;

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
	if (s_held && s_owner && k_thread_join(s_owner, K_MSEC(JOIN_MS)) == 0) {
		release_locked();
	}
	if (!s_held) {
		s_held = true;
		s_owner = owner;
		p = block();
	}
	k_mutex_unlock(&s_mtx);
	return p;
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

	k_mutex_lock(&s_mtx, K_FOREVER);
	if (s_owner && k_thread_join(s_owner, wait) != 0) {
		LOG_WRN("arena: owner thread still running");
		done = false;
	} else {
		release_locked();
	}
	k_mutex_unlock(&s_mtx);
	return done;
}
