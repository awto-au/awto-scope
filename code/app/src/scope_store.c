#include "scope_store.h"

#include <errno.h>
#include <string.h>
#include <zephyr/sys/util.h>
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
#include <zephyr/init.h>
#include "a2k_board/ufm.h"
#include "a2k_board/persist.h"
#endif

#define SETUP_UFM_ID UFM_ID_SETUPS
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

#if defined(CONFIG_AW2_SETTINGS_PERSIST)
BUILD_ASSERT(sizeof(struct setups_blob) <= UFM_MAX_BLOB);

/* persist_compact() rewrites this record; without it a compact drops the saved setups. */
static bool setups_blob(struct ufm_blob *out)
{
	load_once();
	if (!s_setups.used) {
		return false;
	}
	*out = (struct ufm_blob){ SETUP_UFM_ID, (const uint8_t *)&s_setups, sizeof(s_setups) };
	return true;
}

static int setups_register(void)
{
	persist_register_blob(setups_blob);
	return 0;
}
SYS_INIT(setups_register, APPLICATION, 90);
#endif

int scope_store_save_setup(unsigned int n, const struct scope_setup *s)
{
	if (n >= SCOPE_STORE_SETUPS) {
		return -EINVAL;
	}
	load_once();
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
	const struct setups_blob old = s_setups;   /* a failed save leaves the slot as it was */
#endif
	s_setups.ver = SETUP_VER;
	s_setups.s[n] = *s;
	s_setups.used |= BIT(n);
#if defined(CONFIG_AW2_SETTINGS_PERSIST)
	int rc = ufm_store_save(SETUP_UFM_ID, (const uint8_t *)&s_setups, sizeof(s_setups));

	rc = rc == -ENOSPC ? persist_compact() : rc;   /* log full: the compact rewrites s_setups with the rest */
	if (rc) {
		s_setups = old;
	}
	return rc;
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
