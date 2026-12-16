#include "scope_store.h"

#include <errno.h>
#include <string.h>
#include <zephyr/sys/util.h>
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
#include "a2k_board/ufm.h"
#endif

/* UFM record id for the setups blob; ufm.h's enum has no name for it yet (ids < UFM_ID_COUNT work). */
#define SETUP_UFM_ID 5
#define SETUP_VER    1

struct setups_blob {
	uint8_t ver;
	uint8_t used;                                  /* bit n: slot n saved */
	struct scope_setup s[SCOPE_STORE_SETUPS];
};

static struct setups_blob s_setups;
static bool s_loaded;
static struct scope_frame s_wave[SCOPE_STORE_WAVES];
static bool s_wave_used[SCOPE_STORE_WAVES];

static void load_once(void)
{
	if (s_loaded) {
		return;
	}
	s_loaded = true;
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
	struct setups_blob b;
	size_t got = 0;

	if (ufm_store_load(SETUP_UFM_ID, (uint8_t *)&b, sizeof(b), &got) == 0 && got == sizeof(b) &&
	    b.ver == SETUP_VER) {
		s_setups = b;
	}
#endif
}

int scope_store_save_setup(unsigned int n, const struct scope_setup *s)
{
	if (n >= SCOPE_STORE_SETUPS) {
		return -EINVAL;
	}
	load_once();
	s_setups.ver = SETUP_VER;
	s_setups.s[n] = *s;
	s_setups.used |= BIT(n);
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
	return ufm_store_save(SETUP_UFM_ID, (const uint8_t *)&s_setups, sizeof(s_setups));
#else
	return 0;
#endif
}

int scope_store_load_setup(unsigned int n, struct scope_setup *s)
{
	if (n >= SCOPE_STORE_SETUPS) {
		return -EINVAL;
	}
	load_once();
	if (!(s_setups.used & BIT(n))) {
		return -ENOENT;
	}
	*s = s_setups.s[n];
	return 0;
}

int scope_store_save_wave(unsigned int slot, const struct scope_frame *f)
{
	if (slot >= SCOPE_STORE_WAVES) {
		return -EINVAL;
	}
	s_wave[slot] = *f;
	s_wave_used[slot] = true;
	return 0;
}

int scope_store_load_wave(unsigned int slot, struct scope_frame *f)
{
	if (slot >= SCOPE_STORE_WAVES) {
		return -EINVAL;
	}
	if (!s_wave_used[slot]) {
		return -ENOENT;
	}
	*f = s_wave[slot];
	return 0;
}

bool scope_store_wave_used(unsigned int slot)
{
	return slot < SCOPE_STORE_WAVES && s_wave_used[slot];
}
